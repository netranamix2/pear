/* worker.c - runs jobs for the server and enforces their limits.
 * Owner: Kirill (Worker and limits). See worker.h for the design and
 *
 *   ./worker <host> <port> [K]
 *
 */
#include "worker.h"
#include "net.h"            /* client_connect(); also stdio, stdlib, string, unistd */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>

/* One running job. A slot is in use from RUN until its REPORT is sent. */
typedef struct {
    int       used;
    char      id[WORKER_ID_LEN];
    pid_t     pid;          /* the shell; also the job's process group id  */
    int       out;          /* read end of the job's pipe, -1 after EOF    */
    char      buf[WORKER_MAX_OUTPUT];
    size_t    len;          /* bytes kept in buf                           */
    size_t    dropped;      /* bytes thrown away after the 64 KiB limit    */
    int       timeout;      /* seconds, as the server sent it              */
    long long deadline;     /* monotonic ms when the timeout fires         */
    why_t     why;          /* why WE killed it, WHY_NONE if we did not    */
    int       reaped;       /* waitpid has returned this pid               */
    int       status;       /* status                  */
} job_t;

static job_t slots[WORKER_MAX_K];
static int   k_slots = 1;             /* the K we told the server        */
static int   sock_fd = -1;            /* connection to the server        */
static int   self_pipe[2] = {-1, -1}; /* signal handlers -> poll loop    */
static char  inbuf[WORKER_LINE];      /* bytes from the server, one line */
static int   inlen;                   /* at most, being assembled        */

static volatile sig_atomic_t got_term;   /* SIGTERM or SIGINT arrived */

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static long long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);    /* never jumps, unlike time() */
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void set_nonblock(int fd)
{
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

/* One write is not one read, and one write() may not send everything:
 * loop until every byte is out. Returns 0, or -1 if the connection broke
 * (SIGPIPE is ignored, so a closed socket gives EPIPE here). */
static int write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w == -1) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static job_t *find_id(const char *id)
{
    for (int i = 0; i < WORKER_MAX_K; i++)
        if (slots[i].used && strcmp(slots[i].id, id) == 0)
            return &slots[i];
    return NULL;
}

static job_t *find_pid(pid_t pid)
{
    for (int i = 0; i < WORKER_MAX_K; i++)
        if (slots[i].used && slots[i].pid == pid)
            return &slots[i];
    return NULL;
}

static int jobs_running(void)
{
    int n = 0;

    for (int i = 0; i < WORKER_MAX_K; i++)
        n += slots[i].used;
    return n;
}

/* ------------------------------------------------------------------ */
/* signals: the handlers only set a flag and write one byte            */
/* ------------------------------------------------------------------ */

/* The self-pipe trick: poll() cannot wait for a signal, but it can wait
 * for a descriptor. The handler writes one byte to self_pipe[1]; poll()
 * sees self_pipe[0] readable and wakes up. write() is async-signal-safe;
 * printf, malloc and waitpid-with-bookkeeping are not, so the real work
 * (reaping, killing) is done by the loop, not by the handler. */
static void on_signal(int sig)
{
    int saved = errno;          /* write() may change errno under the loop */

    if (sig == SIGTERM || sig == SIGINT)
        got_term = 1;
    if (write(self_pipe[1], "x", 1) == -1) {
        /* pipe full: the loop is already awake, nothing to do */
    }
    errno = saved;
}

static void install_signals(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;   /* only real exits wake us */
    sigaction(SIGCHLD, &sa, NULL);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGTERM, &sa, NULL);             /* handle it, do not die */
    sigaction(SIGINT, &sa, NULL);              /* Ctrl-C behaves the same */

    signal(SIGPIPE, SIG_IGN);   /* a dead server gives EPIPE, not death */
}

/* ------------------------------------------------------------------ */
/* starting and ending one job                                         */
/* ------------------------------------------------------------------ */

/* In the child, between fork and exec: close every descriptor the job
 * must not keep. If a job kept the server socket, the server would not
 * see EOF when this worker dies; if it kept another job's pipe, that job's
 * pipe would never reach EOF and its slot would never free. */
static void close_inherited(void)
{
    if (sock_fd >= 0)
        close(sock_fd);
    if (self_pipe[0] >= 0)
        close(self_pipe[0]);
    if (self_pipe[1] >= 0)
        close(self_pipe[1]);
    for (int i = 0; i < WORKER_MAX_K; i++)
        if (slots[i].used && slots[i].out >= 0)
            close(slots[i].out);
}

pid_t run_job(const char *cmd, int *out_fd)
{
    int p[2];
    pid_t pid;

    if (pipe(p) == -1)
        return -1;
    pid = fork();
    if (pid == -1) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {                         /* ---- child ---- */
        int devnull;

        setpgid(0, 0);                      /* own group: pgid = my pid   */
        signal(SIGPIPE, SIG_DFL);           /* SIG_IGN would survive exec */
        close(p[0]);                        /* the child only writes      */
        close_inherited();
        dup2(p[1], STDOUT_FILENO);          /* stdout -> pipe             */
        dup2(p[1], STDERR_FILENO);          /* stderr -> the same pipe    */
        if (p[1] > STDERR_FILENO)
            close(p[1]);                    /* 1 and 2 are enough         */
        devnull = open("/dev/null", O_RDONLY);
        if (devnull > STDIN_FILENO) {       /* no reading the terminal    */
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);                         /* exec failed: like sh does  */
    }
    /* ---- parent ---- */
    setpgid(pid, pid);  /* also here: the group exists before we could
                           ever kill(-pid), whichever process runs first */
    close(p[1]);        /* the parent only reads; without this close the
                           pipe never reaches EOF */
    set_nonblock(p[0]);
    *out_fd = p[0];
    return pid;
}

/* THE line that turns a timeout kill into KILLED TIMEOUT and not DONE 0
 * or SIGNAL 9 is the "why == WHY_TIMEOUT" test below: waitpid only says
 * "signal 9", so the reason comes from what this worker remembered. */
const char *job_result(int status, why_t why, int *code)
{
    *code = 0;
    if (why == WHY_CANCEL)
        return "CANCELLED";
    if (why == WHY_SHUTDOWN) {
        *code = SIGKILL;
        return "SIGNAL";
    }
    if (WIFEXITED(status)) {                /* ended by itself: honest code */
        *code = WEXITSTATUS(status);
        return "DONE";
    }
    if (WIFSIGNALED(status)) {
        if (why == WHY_TIMEOUT)
            return "TIMEOUT";
        *code = WTERMSIG(status);           /* somebody else killed it */
        return "SIGNAL";
    }
    return "DONE";                          /* not reached without WUNTRACED */
}

/* Kill the job's whole process group: the shell and everything it
 * started. The first reason wins (a cancelled job stays CANCELLED even if
 * SIGTERM arrives before it is reaped). */
static void kill_job(job_t *j, why_t why)
{
    if (j->reaped)
        return;
    if (j->why == WHY_NONE)
        j->why = why;
    kill(-j->pid, SIGKILL);
}

/* Send the REPORT line, then exactly len raw bytes. Frees the slot.
 * Returns -1 if the server connection broke. */
static int send_report(job_t *j)
{
    char head[128];
    int code, rc;
    const char *res = job_result(j->status, j->why, &code);

    snprintf(head, sizeof head, "REPORT %s %s %d %zu\n", j->id, res, code, j->len);
    rc = write_all(sock_fd, head, strlen(head));
    if (rc == 0)
        rc = write_all(sock_fd, j->buf, j->len);
    printf("worker: %s %s %d, %zu bytes%s%s\n", j->id, res, code, j->len,
           j->dropped ? " (output cut at 64 KiB)" : "",
           rc ? " [report not sent]" : "");
    j->used = 0;
    return rc;
}

/* Read what the job printed. Keeps the first 64 KiB and throws the rest
 * away, but keeps reading, so the job never blocks on a full pipe. */
static void read_output(job_t *j)
{
    char tmp[4096];
    ssize_t n = read(j->out, tmp, sizeof tmp);

    if (n > 0) {
        size_t room = WORKER_MAX_OUTPUT - j->len;
        size_t take = (size_t)n < room ? (size_t)n : room;

        memcpy(j->buf + j->len, tmp, take);
        j->len += take;
        j->dropped += (size_t)n - take;
        return;
    }
    if (n == -1 && (errno == EINTR || errno == EAGAIN))
        return;
    close(j->out);      /* EOF: every process holding the write end is gone */
    j->out = -1;
}

/* The reaper. Called by the loop after every wake-up (a SIGCHLD byte, or
 * anything else). WNOHANG: collect every child that has ended, never wait
 * for one that has not. Several SIGCHLDs can merge into one, which is why
 * this is a while loop and not one waitpid per signal. */
static void reap_children(void)
{
    pid_t pid;
    int st;

    while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
        job_t *j = find_pid(pid);

        if (j == NULL)
            continue;
        j->reaped = 1;
        j->status = st;
        /* The shell is gone. Anything it left in the background
         * (sh -c "sleep 100 & echo hi") is still in its group and still
         * holds the pipe: kill it too, or this slot would never free. */
        kill(-pid, SIGKILL);
    }
}

static void check_timeouts(void)
{
    long long now = now_ms();

    for (int i = 0; i < WORKER_MAX_K; i++) {
        job_t *j = &slots[i];

        if (j->used && !j->reaped && j->why == WHY_NONE && now >= j->deadline) {
            printf("worker: %s timeout after %d s, killing group %d\n",
                   j->id, j->timeout, (int)j->pid);
            kill_job(j, WHY_TIMEOUT);
        }
    }
}

/* poll() timeout: milliseconds until the nearest job deadline, or -1
 * (wait forever) when no running job has a timer left. */
static int next_wakeup(void)
{
    long long now = now_ms(), best = -1;

    for (int i = 0; i < WORKER_MAX_K; i++) {
        job_t *j = &slots[i];

        if (j->used && !j->reaped && j->why == WHY_NONE) {
            long long left = j->deadline - now;
            if (left < 0)
                left = 0;
            if (best < 0 || left < best)
                best = left;
        }
    }
    return best > 86400000LL ? 86400000 : (int)best;
}

/* A job is finished when its shell is reaped AND its pipe is at EOF:
 * only then is all of its output in buf. */
static int finish_jobs(void)
{
    for (int i = 0; i < WORKER_MAX_K; i++) {
        job_t *j = &slots[i];

        if (j->used && j->reaped && j->out < 0 && send_report(j) == -1)
            return -1;
    }
    return 0;
}

/* Kill every job, then reap each one. SIGKILL cannot be caught, so the
 * blocking waitpid returns almost at once. */
static void kill_and_reap_all(why_t why)
{
    for (int i = 0; i < WORKER_MAX_K; i++)
        if (slots[i].used)
            kill_job(&slots[i], why);
    for (int i = 0; i < WORKER_MAX_K; i++) {
        job_t *j = &slots[i];

        while (j->used && !j->reaped) {
            if (waitpid(j->pid, &j->status, 0) == j->pid)
                j->reaped = 1;
            else if (errno != EINTR)
                j->reaped = 1;          /* already gone: nothing to wait for */
        }
    }
}

/* ------------------------------------------------------------------ */
/* messages from the server                                            */
/* ------------------------------------------------------------------ */

/* RUN <id> <timeout> <cmd>   - cmd is the rest of the line */
static int on_run(char *line)
{
    char *id = line + 4, *sp, *end;
    long timeout;
    job_t *j = NULL;
    int out;
    pid_t pid;

    sp = strchr(id, ' ');
    if (sp == NULL || sp == id || sp - id >= WORKER_ID_LEN) {
        printf("worker: bad RUN line ignored\n");
        return 0;
    }
    *sp = '\0';
    timeout = strtol(sp + 1, &end, 10);
    if (end == sp + 1 || *end != ' ' || end[1] == '\0' ||
        timeout < 1 || timeout > 86400) {
        printf("worker: bad RUN line for %s ignored\n", id);
        return 0;
    }
    if (find_id(id)) {
        printf("worker: %s is already running here, RUN ignored\n", id);
        return 0;
    }
    if (jobs_running() >= k_slots)
        printf("worker: server sent %s with no free slot (K=%d)\n", id, k_slots);
    for (int i = 0; i < WORKER_MAX_K && j == NULL; i++)
        if (!slots[i].used)
            j = &slots[i];

    if (j == NULL || (pid = run_job(end + 1, &out)) == -1) {
        /* cannot start it: report at once so the server frees the slot */
        char msg[96];
        printf("worker: cannot start %s: %s\n", id, j ? strerror(errno) : "64 jobs");
        snprintf(msg, sizeof msg, "REPORT %s DONE 127 0\n", id);
        return write_all(sock_fd, msg, strlen(msg));
    }

    j->used = 1;
    j->len = j->dropped = 0;
    j->reaped = 0;
    j->status = 0;
    snprintf(j->id, sizeof j->id, "%s", id);
    j->pid = pid;
    j->out = out;
    j->timeout = (int)timeout;
    j->deadline = now_ms() + timeout * 1000LL;   /* the job's timer */
    j->why = WHY_NONE;
    printf("worker: run %s pid %d, timeout %ld s: %s\n", id, (int)pid, timeout, end + 1);
    return 0;
}

/* CANCEL <id> */
static void on_cancel(const char *id)
{
    job_t *j = find_id(id);

    if (j == NULL || j->reaped) {
        printf("worker: CANCEL %s: not running here, ignored\n", id);
        return;
    }
    printf("worker: cancel %s, killing group %d\n", id, (int)j->pid);
    kill_job(j, WHY_CANCEL);
}

static int on_line(char *line)
{
    if (strncmp(line, "RUN ", 4) == 0)
        return on_run(line);
    if (strncmp(line, "CANCEL ", 7) == 0)
        on_cancel(line + 7);
    else
        printf("worker: unknown message ignored: %.60s\n", line);
    return 0;
}

/* The server socket is readable. Like server_loop.c's note: keep the bytes
 * of an unfinished line until its '\n' arrives (one write is not one read).
 * Returns -1 when the server is gone or broke the protocol. */
static int read_server(void)
{
    ssize_t n = read(sock_fd, inbuf + inlen, sizeof inbuf - inlen);
    char *nl;

    if (n == 0)
        return -1;                          /* the server closed */
    if (n == -1)
        return (errno == EINTR || errno == EAGAIN) ? 0 : -1;
    inlen += (int)n;
    while ((nl = memchr(inbuf, '\n', inlen)) != NULL) {
        int used = (int)(nl - inbuf) + 1;

        *nl = '\0';
        if (on_line(inbuf) == -1)
            return -1;
        memmove(inbuf, inbuf + used, inlen - used);
        inlen -= used;
    }
    if (inlen == (int)sizeof inbuf) {
        printf("worker: line from server over %d bytes\n", WORKER_LINE);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* the two endings                                                     */
/* ------------------------------------------------------------------ */

static void close_all(void)
{
    for (int i = 0; i < WORKER_MAX_K; i++) {
        if (slots[i].out >= 0 && slots[i].used)
            close(slots[i].out);
        slots[i].out = -1;
        slots[i].used = 0;
    }
    if (sock_fd >= 0)
        close(sock_fd);
    close(self_pipe[0]);
    close(self_pipe[1]);
    sock_fd = self_pipe[0] = self_pipe[1] = -1;
}

/* The server closed the connection: kill, reap, exit. No reconnect. */
static int server_gone(void)
{
    printf("worker: server connection lost, killing %d job(s)\n", jobs_running());
    kill_and_reap_all(WHY_SHUTDOWN);
    close_all();
    return 1;
}

/* SIGTERM: kill, reap, report each job as SIGNAL 9 (best effort), BYE,
 * exit, all within 2 s even if the server is unreachable. */
static int shutdown_on_term(void)
{
    long long start = now_ms();
    struct timeval tv = {0, 300000};    /* a send may block 0.3 s at most */
    int ok = 1;

    printf("worker: SIGTERM, killing %d job(s)\n", jobs_running());
    kill_and_reap_all(WHY_SHUTDOWN);

    /* Collect what the jobs printed before they died (up to 0.5 s). */
    for (;;) {
        struct pollfd pfd[WORKER_MAX_K];
        job_t *who[WORKER_MAX_K];
        int n = 0;
        long long left = start + 500 - now_ms();

        for (int i = 0; i < WORKER_MAX_K; i++)
            if (slots[i].used && slots[i].out >= 0) {
                who[n] = &slots[i];
                pfd[n].fd = slots[i].out;
                pfd[n].events = POLLIN;
                n++;
            }
        if (n == 0 || left <= 0 || poll(pfd, n, (int)left) <= 0)
            break;
        for (int i = 0; i < n; i++)
            if (pfd[i].revents)
                read_output(who[i]);
    }

    setsockopt(sock_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    for (int i = 0; i < WORKER_MAX_K; i++) {
        job_t *j = &slots[i];

        if (!j->used)
            continue;
        if (j->out >= 0) {
            close(j->out);
            j->out = -1;
        }
        if (ok && now_ms() - start < 1500)
            ok = send_report(j) == 0;   /* after one failure, stop trying */
        j->used = 0;
    }
    if (ok)
        write_all(sock_fd, "BYE\n", 4);
    close_all();
    printf("worker: exit after %lld ms\n", now_ms() - start);
    return 0;
}

/* ------------------------------------------------------------------ */
/* the loop                                                            */
/* ------------------------------------------------------------------ */

int worker_loop(int sock, int k)
{
    struct pollfd pfd[2 + WORKER_MAX_K];
    job_t *who[2 + WORKER_MAX_K];
    char hello[32];

    sock_fd = sock;
    k_slots = k;
    inlen = 0;
    got_term = 0;
    for (int i = 0; i < WORKER_MAX_K; i++) {
        slots[i].used = 0;
        slots[i].out = -1;
    }
    if (pipe(self_pipe) == -1) {
        perror("worker: pipe");
        return 1;
    }
    set_nonblock(self_pipe[0]);
    set_nonblock(self_pipe[1]);     /* the handler must never block */
    install_signals();

    snprintf(hello, sizeof hello, "HELLO %d\n", k);
    if (write_all(sock_fd, hello, strlen(hello)) == -1)
        return server_gone();

    for (;;) {
        int n = 0;

        if (got_term)
            return shutdown_on_term();

        pfd[n].fd = self_pipe[0];  pfd[n].events = POLLIN; n++;
        pfd[n].fd = sock_fd;       pfd[n].events = POLLIN; n++;
        for (int i = 0; i < WORKER_MAX_K; i++)
            if (slots[i].used && slots[i].out >= 0) {
                who[n] = &slots[i];
                pfd[n].fd = slots[i].out;
                pfd[n].events = POLLIN;
                n++;
            }

        if (poll(pfd, n, next_wakeup()) == -1) {
            if (errno == EINTR)
                continue;
            perror("worker: poll");
            return server_gone();
        }

        if (pfd[0].revents) {               /* a signal arrived: empty the pipe */
            char tmp[64];
            while (read(self_pipe[0], tmp, sizeof tmp) > 0)
                ;
        }
        if (pfd[1].revents && read_server() == -1)
            return server_gone();
        for (int i = 2; i < n; i++)
            if (pfd[i].revents && who[i]->out >= 0)
                read_output(who[i]);

        reap_children();
        check_timeouts();
        if (finish_jobs() == -1)
            return server_gone();
    }
}

#ifndef WORKER_NO_MAIN
static void usage(void)
{
    fprintf(stderr, "usage: ./worker <host> <port> [K]   (K = 1 to %d, default 1)\n",
            WORKER_MAX_K);
    exit(4);
}

int main(int argc, char *argv[])
{
    int port, k = 1, sock;

    setvbuf(stdout, NULL, _IOLBF, 0);   /* one log line at a time, even to a file */
    if (argc < 3 || argc > 4)
        usage();
    port = atoi(argv[2]);
    if (port < 1 || port > 65535)
        usage();
    if (argc == 4) {
        k = atoi(argv[3]);
        if (k < 1 || k > WORKER_MAX_K)
            usage();
    }
    sock = client_connect(argv[1], port);   /* net.h: exits if it cannot connect */
    printf("worker: connected to %s:%d, K=%d\n", argv[1], port, k);
    return worker_loop(sock, k);
}
#endif
