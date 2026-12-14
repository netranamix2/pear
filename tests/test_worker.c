/* test_worker.c - checks the worker without a real server.
 * The test plays the server: it forks the worker on one end of a
 * socketpair and speaks the protocol (docs/protocol.md section 5) on the
 * other. Build and run from the repo root on Ubuntu:
 *     gcc -Wall -pthread -Isrc -DWORKER_NO_MAIN -o tests/test_worker \
 *         tests/test_worker.c src/worker.c
 *     ./tests/test_worker              (VERBOSE=1 shows the worker's log)
 * Covers rows 4 (timeout kills the group), 5 (cancel), 10 (no zombies)
 * and 12 (SIGTERM) from the worker's side. Takes about 5 seconds.
 */
#include "worker.h"

#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;

#define CHECK(cond, msg) do { \
    if (cond) printf("PASS  %s\n", msg); \
    else { printf("FAIL  %s\n", msg); fails++; } \
} while (0)

static pid_t wpid;          /* the worker under test     */
static int   srv = -1;      /* our end: "the server"     */
static char  rbuf[200000];  /* bytes read, not yet used  */
static int   rlen;

static long long ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void start_worker(int k)
{
    int sv[2];

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == -1) {
        perror("socketpair");
        exit(1);
    }
    fflush(stdout);
    wpid = fork();
    if (wpid == 0) {
        close(sv[0]);
        if (!getenv("VERBOSE") && !freopen("/dev/null", "w", stdout))
            _exit(1);
        setvbuf(stdout, NULL, _IOLBF, 0);
        _exit(worker_loop(sv[1], k));
    }
    close(sv[1]);
    srv = sv[0];
    rlen = 0;
}

static void say(const char *line)
{
    if (write(srv, line, strlen(line)) == -1)
        perror("write");
}

/* Make sure rbuf holds at least n bytes. 0, or -1 on EOF / timeout. */
static int need(int n, long long deadline)
{
    while (rlen < n) {
        struct pollfd p = { srv, POLLIN, 0 };
        long long left = deadline - ms();
        ssize_t got;

        if (left <= 0 || poll(&p, 1, (int)left) <= 0)
            return -1;
        got = read(srv, rbuf + rlen, sizeof rbuf - rlen);
        if (got <= 0)
            return -1;
        rlen += (int)got;
    }
    return 0;
}

static void consume(int n)
{
    memmove(rbuf, rbuf + n, rlen - n);
    rlen -= n;
}

/* One line, without '\n'. Returns 0, or -1 if none within wait_ms. */
static int get_line(char *line, int size, int wait_ms)
{
    long long deadline = ms() + wait_ms;
    char *nl;

    for (int want = 1;; want = rlen + 1) {
        if (need(want, deadline) == -1)
            return -1;
        nl = memchr(rbuf, '\n', rlen);
        if (nl) {
            int n = (int)(nl - rbuf);
            snprintf(line, size, "%.*s", n, rbuf);
            consume(n + 1);
            return 0;
        }
    }
}

/* REPORT <id> <res> <code> <len> + len bytes. Output goes to out[]. */
typedef struct { char id[32], res[16]; int code, len; char out[70000]; } report_t;

static int get_report(report_t *r, int wait_ms)
{
    char line[256];
    long long deadline = ms() + wait_ms;

    if (get_line(line, sizeof line, wait_ms) == -1 ||
        sscanf(line, "REPORT %31s %15s %d %d", r->id, r->res, &r->code, &r->len) != 4 ||
        need(r->len, deadline) == -1)
        return -1;
    memcpy(r->out, rbuf, r->len);
    r->out[r->len] = '\0';
    consume(r->len);
    return 0;
}

static int sleep100_alive(void)
{
    return system("pgrep -xf 'sleep 100' > /dev/null") == 0;
}

static int zombies_of(pid_t pid)
{
    char cmd[96], st[16];
    int z = 0;
    FILE *f;

    snprintf(cmd, sizeof cmd, "ps -o stat= --ppid %d", (int)pid);
    f = popen(cmd, "r");
    while (f && fscanf(f, "%15s", st) == 1)
        z += st[0] == 'Z';
    if (f)
        pclose(f);
    return z;
}

static int run1(const char *runline, report_t *r, int wait_ms)
{
    say(runline);
    return get_report(r, wait_ms);
}

int main(void)
{
    static report_t r, r2;
    char line[256];
    long long t0;
    int st;

    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);

    /* ---------- one slot ---------- */
    start_worker(1);
    CHECK(get_line(line, sizeof line, 1000) == 0 && strcmp(line, "HELLO 1") == 0,
          "first message is HELLO 1");

    CHECK(run1("RUN T0-1 10 echo hello\n", &r, 2000) == 0 &&
          strcmp(r.id, "T0-1") == 0 && strcmp(r.res, "DONE") == 0 &&
          r.code == 0 && r.len == 6 && strcmp(r.out, "hello\n") == 0,
          "echo hello -> REPORT T0-1 DONE 0 6 + hello");

    CHECK(run1("RUN T0-2 10 exit 3\n", &r, 2000) == 0 &&
          strcmp(r.res, "DONE") == 0 && r.code == 3 && r.len == 0,
          "exit 3 -> DONE 3 (honest exit status through sh -c)");

    CHECK(run1("RUN T0-3 10 echo out; echo err >&2\n", &r, 2000) == 0 &&
          strcmp(r.out, "out\nerr\n") == 0,
          "stdout and stderr both land in the output");

    CHECK(run1("RUN T0-4 10 kill -9 $$\n", &r, 2000) == 0 &&
          strcmp(r.res, "SIGNAL") == 0 && r.code == 9,
          "killed by someone else -> SIGNAL 9");

    t0 = ms();
    CHECK(run1("RUN T0-5 1 sleep 100\n", &r, 3000) == 0 &&
          strcmp(r.res, "TIMEOUT") == 0 && r.code == 0 && ms() - t0 >= 900 &&
          ms() - t0 < 2000,
          "timeout 1 on sleep 100 -> TIMEOUT 0 after about 1 s");
    CHECK(!sleep100_alive(), "row 4: pgrep -xf 'sleep 100' finds nothing after the timeout");

    say("RUN T0-6 100 sleep 100\n");
    usleep(200000);
    say("CANCEL T0-6\n");
    CHECK(get_report(&r, 2000) == 0 && strcmp(r.id, "T0-6") == 0 &&
          strcmp(r.res, "CANCELLED") == 0 && !sleep100_alive(),
          "row 5: CANCEL a running job -> CANCELLED, whole group gone");

    say("CANCEL T0-99\n");      /* not ours: must be ignored */
    CHECK(run1("RUN T0-7 10 head -c 100000 /dev/zero\n", &r, 3000) == 0 &&
          strcmp(r.res, "DONE") == 0 && r.len == 65536,
          "100000 bytes printed -> 65536 kept, job not blocked");

    t0 = ms();
    CHECK(run1("RUN T0-8 10 sleep 100 & echo bg\n", &r, 3000) == 0 &&
          strcmp(r.res, "DONE") == 0 && strcmp(r.out, "bg\n") == 0 &&
          ms() - t0 < 1500 && !sleep100_alive(),
          "background child left by the job is killed, slot frees at once");

    CHECK(zombies_of(wpid) == 0, "row 10: no zombie children of the worker");

    say("RUN T0-9 100 sleep 100\n");
    usleep(200000);
    close(srv);                         /* "the server" goes away */
    t0 = ms();
    waitpid(wpid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 1 && ms() - t0 < 1000 &&
          !sleep100_alive(),
          "server closes -> worker kills its job, reaps it and exits 1");

    /* ---------- two slots ---------- */
    start_worker(2);
    CHECK(get_line(line, sizeof line, 1000) == 0 && strcmp(line, "HELLO 2") == 0,
          "first message is HELLO 2");
    t0 = ms();
    say("RUN T0-10 10 sleep 1; echo a\n");
    say("RUN T0-11 10 sleep 1; echo b\n");
    CHECK(get_report(&r, 3000) == 0 && get_report(&r2, 3000) == 0 &&
          ms() - t0 < 1800, "K=2: two 1-second jobs finish together");

    say("RUN T0-12 100 echo started; sleep 100\n");
    say("RUN T0-13 100 sleep 100\n");
    usleep(300000);
    kill(wpid, SIGTERM);
    t0 = ms();
    {
        int ok = get_report(&r, 2000) == 0 && get_report(&r2, 2000) == 0 &&
                 strcmp(r.res, "SIGNAL") == 0 && r.code == 9 &&
                 strcmp(r2.res, "SIGNAL") == 0 && r2.code == 9 &&
                 get_line(line, sizeof line, 2000) == 0 && strcmp(line, "BYE") == 0;
        report_t *a = strcmp(r.id, "T0-12") == 0 ? &r : &r2;

        waitpid(wpid, &st, 0);
        CHECK(ok && WIFEXITED(st) && WEXITSTATUS(st) == 0 && ms() - t0 < 2000,
              "row 12: SIGTERM -> REPORT SIGNAL 9 for each job, BYE, exit 0 within 2 s");
        CHECK(ok && strcmp(a->out, "started\n") == 0,
              "SIGTERM report keeps what the job printed before it died");
    }
    CHECK(!sleep100_alive(), "no sleep 100 left after SIGTERM");
    close(srv);

    {
        int code;
        CHECK(strcmp(job_result(9, WHY_TIMEOUT, &code), "TIMEOUT") == 0 &&
              strcmp(job_result(9, WHY_NONE, &code), "SIGNAL") == 0 && code == 9 &&
              strcmp(job_result(9, WHY_CANCEL, &code), "CANCELLED") == 0,
              "job_result: same waitpid status, three reasons, three results");
    }

    printf("%s (%d failed)\n", fails ? "FAILED" : "ALL PASSED", fails);
    return fails ? 1 : 0;
}
