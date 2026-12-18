/* server.c - accepts clients and workers, keeps the jobs, hands them out.
 * Owner: Sirojiddin (Protocol and client, server networking).
 * Wire format: docs/protocol.md.
 *
 *   ./server <port>
 *
 * One thread per connection, so a client that says nothing blocks only its
 * own thread (row 8). The first line tells who is calling: HELLO means a
 * worker, which stays connected; anything else is one client request.
 * Every job change goes through jobs.c with the table mutex held, and
 * dispatch() decides which job goes to which worker (see jobs.h, sched.h).
 */
#include "protocol.h"       /* reader, proto_send(), proto_listen() */
#include "jobs.h"           /* the job table and the journal */
#include "sched.h"          /* the queue and the worker slots */
#include "dispatch.h"       /* dispatch(): queued jobs -> free slots */

#include <arpa/inet.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/select.h>

/* One connection: a client for one request, or a worker until it leaves. */
typedef struct {
    int             fd;         /* the socket */
    char            from[64];   /* the caller's address, for the event lines */
    int             wid;        /* worker number in the log, 0 for a client */
    pthread_mutex_t wlock;      /* one writer at a time on a worker socket */
} conn_t;

static volatile sig_atomic_t stop;      /* SIGTERM or SIGINT arrived */
static int next_wid = 1;                /* changed only under the table mutex */

/* ------------------------------------------------------------------ */
/* what dispatch() calls (dispatch.h); the table mutex is held          */
/* ------------------------------------------------------------------ */

/* send RUN and print the "job sent" event */
static int send_run(void *worker, void *job)
{
    conn_t *w = worker;
    job_t *j = job;
    int rc;

    pthread_mutex_lock(&w->wlock);      /* lock order: table first, then this */
    rc = proto_send(w->fd, "RUN %s %d %s", j->id, j->timeout, j->cmd);
    pthread_mutex_unlock(&w->wlock);
    if (rc == 0)
        printf("server: job %s sent to worker %d\n", j->id, w->wid);
    return rc;
}

/* Sending RUN failed: the worker's jobs go back to the queue. shutdown()
 * wakes the worker's own thread, and only that thread closes and frees the
 * connection, so it is never closed twice or used after free(). */
static void worker_lost(void *worker)
{
    conn_t *w = worker;
    int n = jobs_worker_lost(w);        /* journals QUEUED for each job */

    printf("server: worker %d lost, %d job(s) back to the queue\n", w->wid, n);
    shutdown(w->fd, SHUT_RDWR);         /* its read() now returns 0 */
}

static const dispatch_ops_t ops = {
    .mark_running = jobs_mark_running,  /* journal RUNNING first (jobs.c) */
    .send_run     = send_run,
    .worker_lost  = worker_lost,
};

/* ------------------------------------------------------------------ */
/* clients: one request, one answer                                    */
/* ------------------------------------------------------------------ */

/* SUBMIT <timeout> <priority> <cmd> */
static void on_submit(conn_t *c, char *rest)
{
    char *t = proto_field(&rest);
    char *p = proto_field(&rest);       /* rest is now the command */
    char id[JOBS_ID_LEN];
    long timeout, prio;
    job_t *j;
    int err;

    if (proto_parse_int(t, 1, PROTO_TIMEOUT_MAX, &timeout) != 0 ||
        proto_parse_int(p, 0, PROTO_PRIO_MAX, &prio) != 0 ||
        *rest == '\0' || strlen(rest) > PROTO_CMD_MAX) {
        proto_send(c->fd, "ERR bad request");
        return;
    }

    jobs_lock();
    j = jobs_submit((int)timeout, (int)prio, rest, &err);  /* journals SUBMIT first */
    if (j != NULL) {
        snprintf(id, sizeof id, "%s", j->id);
        printf("server: job %s accepted (timeout %ld, priority %ld): %s\n",
               id, timeout, prio, rest);
        dispatch(&ops);                 /* a worker may be free */
    }
    jobs_unlock();

    if (j == NULL)
        proto_send(c->fd, "ERR %s", err == JOBS_E_JOURNAL ? "journal" : "no memory");
    else
        proto_send(c->fd, "OK %s", id); /* only now: SUBMIT is in jobs.log */
}

/* STATUS <id> */
static void on_status(conn_t *c, const char *id)
{
    char state[64];
    job_t *j;

    jobs_lock();
    j = jobs_find(id);                  /* NULL for any id never issued (row 9) */
    if (j != NULL)
        jobs_state_str(j, state, sizeof state);
    jobs_unlock();

    if (j != NULL)
        proto_send(c->fd, "STATE %s %s", id, state);
    else
        proto_send(c->fd, "UNKNOWN %s", id);
}

/* CANCEL <id>. A RUNNING job is CANCELLED at once (row 5); its worker
 * gets "CANCEL <id>" and kills it, and its REPORT comes later. */
static void on_cancel(conn_t *c, const char *id)
{
    void *worker = NULL;
    cancel_result_t r;

    jobs_lock();
    r = jobs_cancel(id, &worker);       /* journals CANCELLED first */
    if (r == CANCEL_DONE_RUNNING) {
        conn_t *w = worker;

        pthread_mutex_lock(&w->wlock);  /* table, then worker: the lock order */
        if (proto_send(w->fd, "CANCEL %s", id) != 0)
            shutdown(w->fd, SHUT_RDWR); /* worker gone: its thread cleans up */
        pthread_mutex_unlock(&w->wlock);
    }
    if (r == CANCEL_DONE_QUEUED || r == CANCEL_DONE_RUNNING)
        printf("server: job %s cancelled\n", id);
    jobs_unlock();

    switch (r) {
    case CANCEL_DONE_QUEUED:
    case CANCEL_DONE_RUNNING: proto_send(c->fd, "CANCELLED %s", id);   break;
    case CANCEL_FINISHED:     proto_send(c->fd, "FINISHED %s", id);    break;
    case CANCEL_UNKNOWN:      proto_send(c->fd, "UNKNOWN %s", id);     break;
    default:                  proto_send(c->fd, "ERR journal");        break;
    }
}

/* FETCH <id>: "OUTPUT <len>", then exactly len bytes, then we close. */
static void on_fetch(conn_t *c, const char *id)
{
    char *out = NULL;
    size_t len = 0;
    int known, done = 0;

    jobs_lock();
    job_t *j = jobs_find(id);
    known = j != NULL;
    if (known && (done = jobs_is_finished(j)))
        out = jobs_read_output(j, &len);    /* a malloc'ed copy of out/<id> */
    jobs_unlock();

    if (!known)
        proto_send(c->fd, "UNKNOWN %s", id);
    else if (!done)
        proto_send(c->fd, "NOTFINISHED %s", id);
    else if (out == NULL)
        proto_send(c->fd, "ERR no memory");
    else if (proto_send(c->fd, "OUTPUT %zu", len) == 0)
        proto_write_all(c->fd, out, len);   /* the raw bytes, no '\n' added */
    free(out);
}

/* the first line was not HELLO: one of the four client requests */
static void serve_client(conn_t *c, char *line)
{
    char *rest = line;
    char *verb = proto_field(&rest);
    char *id;

    if (verb != NULL && strcmp(verb, "SUBMIT") == 0) {
        on_submit(c, rest);
        return;
    }
    id = proto_field(&rest);            /* the other three are "<verb> <id>" */
    if (verb == NULL || id == NULL || *rest != '\0')
        proto_send(c->fd, "ERR bad request");   /* missing or extra field */
    else if (strcmp(verb, "STATUS") == 0)
        on_status(c, id);
    else if (strcmp(verb, "CANCEL") == 0)
        on_cancel(c, id);
    else if (strcmp(verb, "FETCH") == 0)
        on_fetch(c, id);
    else
        proto_send(c->fd, "ERR bad request");
}

/* ------------------------------------------------------------------ */
/* workers: HELLO, then REPORTs until it leaves                        */
/* ------------------------------------------------------------------ */

/* answer a broken message; the caller then drops the worker */
static int bad(conn_t *w, const char *reason)
{
    pthread_mutex_lock(&w->wlock);
    proto_send(w->fd, "ERR %s", reason);
    pthread_mutex_unlock(&w->wlock);
    return -1;
}

/* REPORT <id> <result> <code> <len>, then len raw bytes.
 * Returns 0, or -1 if the worker must be treated as gone. */
static int on_report(conn_t *w, proto_reader_t *r, char *rest)
{
    char *id = proto_field(&rest);
    char *result = proto_field(&rest);
    char *code_text = proto_field(&rest);
    char *len_text = proto_field(&rest);
    long code, len;
    char *out;
    int rc;

    /* without a good <len> the next message cannot be found: drop it */
    if (id == NULL || result == NULL || *rest != '\0' ||
        proto_parse_int(code_text, 0, 255, &code) != 0 ||
        proto_parse_int(len_text, 0, OUTPUT_LIMIT, &len) != 0)
        return bad(w, "bad request");

    out = malloc(len > 0 ? (size_t)len : 1);
    if (out == NULL)
        return -1;
    if (proto_read_n(r, out, (size_t)len) != 0) {  /* no lock held: may be slow */
        free(out);
        return -1;                      /* cut short: drop the partial output */
    }

    jobs_lock();
    rc = jobs_report(id, w, result, (int)code, out, (size_t)len);  /* out/<id>, then journal */
    if (rc == 1) {
        char state[64];

        jobs_state_str(jobs_find(id), state, sizeof state);
        printf("server: job %s finished: %s\n", id, state);
        sched_worker_release(w);        /* the slot is free again */
        dispatch(&ops);
    } else if (rc == -1) {
        printf("server: job %s: cannot save the report\n", id);
    }
    jobs_unlock();
    free(out);

    if (rc == -2)
        return bad(w, "bad request");   /* unknown result word */
    return rc == -1 ? -1 : 0;           /* 0: not its job, ignored */
}

/* HELLO <K> arrived: serve this worker until it says BYE or disconnects */
static void serve_worker(conn_t *w, proto_reader_t *r, char *rest)
{
    char line[PROTO_LINE_MAX];
    char *k_text = proto_field(&rest);
    long k;
    int n;

    if (proto_parse_int(k_text, 1, PROTO_K_MAX, &k) != 0 || *rest != '\0') {
        bad(w, "bad request");
        return;
    }
    proto_set_send_timeout(w->fd, 1);   /* a stuck worker cannot freeze dispatch() */

    jobs_lock();
    if (sched_worker_add(w, (int)k) != 0) {
        jobs_unlock();
        bad(w, "no memory");
        return;
    }
    w->wid = next_wid++;
    printf("server: worker %d connected from %s, K=%ld\n", w->wid, w->from, k);
    dispatch(&ops);                     /* queued jobs can go now */
    jobs_unlock();

    /* One reader per worker, so its REPORTs are handled in the order sent:
     * on SIGTERM they all arrive before BYE and the close (row 12). */
    for (;;) {
        int rc = proto_read_line(r, line, sizeof line);
        char *word;

        if (rc == PROTO_TOOLONG) {
            bad(w, "line too long");
            break;
        }
        if (rc != PROTO_LINE)
            break;                      /* closed, with or without BYE */
        rest = line;
        word = proto_field(&rest);
        if (word != NULL && strcmp(word, "REPORT") == 0) {
            if (on_report(w, r, rest) != 0)
                break;
        } else if (word != NULL && strcmp(word, "BYE") == 0 && *rest == '\0') {
            printf("server: worker %d says BYE\n", w->wid);
            break;
        } else {
            bad(w, "bad request");
            break;
        }
    }

    /* The worker is gone: every job still RUNNING on it goes back to QUEUED. */
    jobs_lock();
    sched_worker_remove(w);             /* before close(): see sched.h */
    n = jobs_worker_lost(w);
    printf("server: worker %d gone, %d job(s) back to the queue\n", w->wid, n);
    dispatch(&ops);                     /* other workers may take them */
    jobs_unlock();
}

/* ------------------------------------------------------------------ */
/* one thread per connection                                           */
/* ------------------------------------------------------------------ */

static void *serve(void *arg)
{
    conn_t *c = arg;
    proto_reader_t r;
    char line[PROTO_LINE_MAX];
    int rc;

    proto_reader_init(&r, c->fd);
    rc = proto_read_line(&r, line, sizeof line);
    if (rc == PROTO_TOOLONG)
        proto_send(c->fd, "ERR line too long");
    else if (rc == PROTO_LINE && strncmp(line, "HELLO ", 6) == 0)
        serve_worker(c, &r, line + 6);  /* prints "worker N connected" */
    else if (rc == PROTO_LINE) {
        /* only now do we know it is a client, not a worker */
        printf("server: client connected from %s\n", c->from);
        serve_client(c, line);
    }
    /* PROTO_EOF or PROTO_ERROR: the caller left before a whole line, so a
     * half SUBMIT never becomes a job. Nothing to answer. */

    close(c->fd);                       /* every connection is closed here */
    pthread_mutex_destroy(&c->wlock);
    free(c);
    return NULL;
}

/* only sets the flag: printf and close are not safe in a handler */
static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

int main(int argc, char *argv[])
{
    struct sigaction sa;
    sigset_t block, wait_mask;
    long port;
    int lfd;

    setvbuf(stdout, NULL, _IOLBF, 0);   /* one event line at a time, even to a file */
    if (argc != 2 || proto_parse_int(argv[1], 1, 65535, &port) != 0) {
        fprintf(stderr, "usage: ./server <port>   (1 to 65535)\n");
        return 4;
    }
    proto_ignore_sigpipe();             /* a dead peer gives EPIPE, not death */

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;                    /* no SA_RESTART: pselect() must return */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);       /* Ctrl-C behaves the same */

    /* Block the signals before any thread exists: every thread inherits
     * the block, so only main gets them, and only inside pselect(). */
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    pthread_sigmask(SIG_BLOCK, &block, &wait_mask);
    sigdelset(&wait_mask, SIGTERM);
    sigdelset(&wait_mask, SIGINT);

    sched_init(-1, 0);                  /* policy from SCHED_POLICY / SCHED_AGING */
    if (jobs_init("jobs.log", "out", TEAM_NUMBER) != 0) {   /* replays the journal */
        perror("server: jobs.log");
        return 1;
    }
    lfd = proto_listen((int)port);
    if (lfd == -1) {
        fprintf(stderr, "server: cannot listen on port %ld: %s\n", port, strerror(errno));
        return 1;
    }
    fcntl(lfd, F_SETFL, fcntl(lfd, F_GETFL) | O_NONBLOCK);  /* accept() never blocks */
    printf("server: listening on port %ld\n", port);

    while (!stop) {
        struct sockaddr_in addr;
        socklen_t alen = sizeof addr;
        fd_set rd;
        pthread_t t;
        conn_t *c;
        int fd;

        FD_ZERO(&rd);
        FD_SET(lfd, &rd);
        /* wait for a caller with the signals unblocked, atomically */
        if (pselect(lfd + 1, &rd, NULL, NULL, NULL, &wait_mask) == -1)
            continue;                   /* EINTR: the loop checks stop */
        fd = accept(lfd, (struct sockaddr *)&addr, &alen);  /* a new socket per caller */
        if (fd == -1)
            continue;                   /* the caller already gave up */

        c = calloc(1, sizeof *c);
        if (c == NULL) {
            close(fd);
            continue;
        }
        c->fd = fd;
        inet_ntop(AF_INET, &addr.sin_addr, c->from, sizeof c->from);
        pthread_mutex_init(&c->wlock, NULL);
        /* no event line yet: serve() prints it once the first line says
         * whether this is a client or a worker */
        if (pthread_create(&t, NULL, serve, c) != 0) {
            close(fd);
            pthread_mutex_destroy(&c->wlock);
            free(c);
            continue;
        }
        pthread_detach(t);              /* nobody joins it: it frees itself */
    }

    /* Every change is in jobs.log before it happens, so stopping here is
     * as safe as kill -9: RUNNING jobs become QUEUED at the next start. */
    printf("server: SIGTERM, closing port %ld and exiting\n", port);
    close(lfd);                         /* a new server can take the port at once */
    _exit(0);                           /* the other threads stop with us */
}
