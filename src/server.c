/* server.c - the server: takes jobs from clients, gives them to workers.
 * Akmal + Sirojiddin. Messages: docs/protocol.md.
 *
 *   ./server <port>
 *
 * One thread per connection. The first line tells who called:
 *   HELLO K                 -> a worker, the connection stays open
 *   SUBMIT/STATUS/CANCEL/FETCH -> a client, one request, one answer, close
 *
 * Every change to a job goes through jobs.c with the table lock held
 * (jobs_lock). After anything that adds a job or frees a slot we call
 * dispatch(), which hands queued jobs to free workers.
 *
 * Lock order: table lock first, then a worker's write lock. Never the
 * other way round.
 */
#include "protocol.h"
#include "jobs.h"
#include "sched.h"
#include "dispatch.h"

#include <arpa/inet.h>
#include <pthread.h>
#include <stdlib.h>

/* one connected worker */
typedef struct {
    int             fd;
    char            name[64];    /* its address, for the log */
    pthread_mutex_t wlock;       /* only one thread writes to fd at a time */
    int             dead;        /* set when we gave up on it (table lock) */
} worker_t;

/* what a new thread gets */
typedef struct {
    int  fd;
    char name[64];
} conn_t;

static int listen_fd = -1;
static volatile sig_atomic_t got_term;

/* ------------------------------------------------------------------ */
/* the functions dispatch() calls (table lock is held)                 */
/* ------------------------------------------------------------------ */

static int send_run(void *worker, void *job)
{
    worker_t *w = worker;
    job_t *j = job;
    int rc;

    if (w->dead)
        return -1;
    pthread_mutex_lock(&w->wlock);
    rc = proto_send(w->fd, "RUN %s %d %s", j->id, j->timeout, j->cmd);
    pthread_mutex_unlock(&w->wlock);
    if (rc == 0)
        printf("server: sent %s to worker %s\n", j->id, w->name);
    return rc;
}

/* A send to this worker failed. Put its jobs back in the queue now, and
 * shut the socket so its own thread wakes up and cleans the rest. */
static void worker_lost(void *worker)
{
    worker_t *w = worker;
    int n;

    w->dead = 1;
    n = jobs_worker_lost(w);
    printf("server: worker %s not answering, %d job(s) back to QUEUED\n", w->name, n);
    shutdown(w->fd, SHUT_RDWR);
}

static const dispatch_ops_t ops = { jobs_mark_running, send_run, worker_lost };

/* ------------------------------------------------------------------ */
/* clients: one request, one answer                                    */
/* ------------------------------------------------------------------ */

static void do_submit(int fd, char *rest)
{
    char *t = proto_field(&rest), *p = proto_field(&rest);
    long timeout, prio;
    char id[JOBS_ID_LEN];
    job_t *j;
    int err = 0;

    /* rest is now the command, spaces kept */
    if (proto_parse_int(t, 1, PROTO_TIMEOUT_MAX, &timeout) != 0 ||
        proto_parse_int(p, 0, PROTO_PRIO_MAX, &prio) != 0 ||
        *rest == '\0' || strlen(rest) > PROTO_CMD_MAX) {
        proto_send(fd, "ERR bad request");
        return;
    }

    jobs_lock();
    j = jobs_submit((int)timeout, (int)prio, rest, &err);   /* journal first */
    if (j) {
        snprintf(id, sizeof id, "%s", j->id);
        printf("server: accepted %s (timeout %ld, prio %ld): %s\n", id, timeout, prio, rest);
        dispatch(&ops);
    }
    jobs_unlock();

    if (j)
        proto_send(fd, "OK %s", id);          /* only after the journal */
    else
        proto_send(fd, "ERR %s", err == JOBS_E_JOURNAL ? "journal" : "no memory");
}

static void do_status(int fd, const char *id)
{
    char st[64];
    job_t *j;

    jobs_lock();
    j = jobs_find(id);
    if (j)
        jobs_state_str(j, st, sizeof st);
    jobs_unlock();

    if (j)
        proto_send(fd, "STATE %s %s", id, st);
    else
        proto_send(fd, "UNKNOWN %s", id);
}

static void do_cancel(int fd, const char *id)
{
    void *wp = NULL;
    cancel_result_t r;

    jobs_lock();
    r = jobs_cancel(id, &wp);                 /* journal first */
    if (r == CANCEL_DONE_RUNNING && wp) {
        worker_t *w = wp;
        int rc = -1;

        if (!w->dead) {
            pthread_mutex_lock(&w->wlock);    /* table lock, then worker lock */
            rc = proto_send(w->fd, "CANCEL %s", id);
            pthread_mutex_unlock(&w->wlock);
        }
        if (rc != 0 && !w->dead) {
            /* could not tell it: same as a failed RUN */
            sched_worker_remove(w);
            worker_lost(w);
            dispatch(&ops);
        }
    }
    if (r == CANCEL_DONE_QUEUED || r == CANCEL_DONE_RUNNING)
        printf("server: cancelled %s\n", id);
    jobs_unlock();

    switch (r) {
    case CANCEL_DONE_QUEUED:
    case CANCEL_DONE_RUNNING: proto_send(fd, "CANCELLED %s", id); break;
    case CANCEL_FINISHED:     proto_send(fd, "FINISHED %s", id);  break;
    case CANCEL_UNKNOWN:      proto_send(fd, "UNKNOWN %s", id);   break;
    default:                  proto_send(fd, "ERR journal");      break;
    }
}

static void do_fetch(int fd, const char *id)
{
    char *out = NULL;
    size_t len = 0;
    job_t *j;
    int finished = 0;

    jobs_lock();
    j = jobs_find(id);
    if (j && (finished = jobs_is_finished(j)))
        out = jobs_read_output(j, &len);
    jobs_unlock();

    if (!j)
        proto_send(fd, "UNKNOWN %s", id);
    else if (!finished)
        proto_send(fd, "NOTFINISHED %s", id);
    else if (!out)
        proto_send(fd, "ERR no memory");
    else if (proto_send(fd, "OUTPUT %zu", len) == 0)
        proto_write_all(fd, out, len);        /* exactly len bytes, then close */
    free(out);
}

/* STATUS / CANCEL / FETCH take exactly one field: the id */
static void do_client(int fd, char *verb, char *rest)
{
    char *id;

    if (strcmp(verb, "SUBMIT") == 0) {
        do_submit(fd, rest);
        return;
    }
    id = proto_field(&rest);
    if (id == NULL || *rest != '\0') {
        proto_send(fd, "ERR bad request");
        return;
    }
    if (strcmp(verb, "STATUS") == 0)
        do_status(fd, id);
    else if (strcmp(verb, "CANCEL") == 0)
        do_cancel(fd, id);
    else
        do_fetch(fd, id);
}

/* ------------------------------------------------------------------ */
/* workers: HELLO, then REPORTs until it leaves                        */
/* ------------------------------------------------------------------ */

/* REPORT <id> <result> <code> <len> + len bytes. Returns 0, or -1 if the
 * worker broke the protocol or we could not save it (worker is gone). */
static int on_report(worker_t *w, proto_reader_t *r, char *rest)
{
    char *id = proto_field(&rest), *res = proto_field(&rest);
    char *c = proto_field(&rest), *l = proto_field(&rest);
    long code, len;
    char *out;
    int rc;

    if (!id || !res || *rest != '\0' ||
        proto_parse_int(c, 0, 255, &code) != 0 ||
        proto_parse_int(l, 0, OUTPUT_LIMIT, &len) != 0)
        return -1;
    out = malloc(len ? (size_t)len : 1);
    if (!out)
        return -1;
    if (proto_read_n(r, out, (size_t)len) != 0) {   /* cut short: drop it */
        free(out);
        return -1;
    }

    jobs_lock();
    rc = jobs_report(id, w, res, (int)code, out, (size_t)len);  /* output, then journal */
    if (rc == 1) {
        char st[64];
        job_t *j = jobs_find(id);

        sched_worker_release(w);
        if (j) {
            jobs_state_str(j, st, sizeof st);
            printf("server: %s finished on %s: %s (%ld bytes)\n", id, w->name, st, len);
        }
        dispatch(&ops);
    }
    jobs_unlock();
    free(out);
    return rc < 0 ? -1 : 0;
}

static void serve_worker(int fd, const char *name, char *rest)
{
    char line[PROTO_LINE_MAX];
    proto_reader_t *r;
    worker_t *w;
    long k;
    int n;

    if (proto_parse_int(proto_field(&rest), 1, PROTO_K_MAX, &k) != 0 || *rest != '\0') {
        proto_send(fd, "ERR bad request");
        return;
    }
    w = calloc(1, sizeof *w);
    r = malloc(sizeof *r);
    if (!w || !r) {
        free(w);
        free(r);
        proto_send(fd, "ERR no memory");
        return;
    }
    w->fd = fd;
    snprintf(w->name, sizeof w->name, "%s", name);
    pthread_mutex_init(&w->wlock, NULL);
    proto_set_send_timeout(fd, 1);     /* a stuck worker can't freeze us */
    proto_reader_init(r, fd);

    jobs_lock();
    sched_worker_add(w, (int)k);
    printf("server: worker %s connected, K=%ld\n", name, k);
    dispatch(&ops);
    jobs_unlock();

    /* REPORTs are handled in the order they come, so on SIGTERM the
     * worker's REPORT ... SIGNAL 9 is applied before we see it close. */
    for (;;) {
        int got = proto_read_line(r, line, sizeof line);
        char *rest2 = line, *verb;

        if (got != PROTO_LINE)
            break;                         /* closed, cut, or too long */
        verb = proto_field(&rest2);
        if (verb && strcmp(verb, "REPORT") == 0) {
            if (on_report(w, r, rest2) != 0)
                break;
        } else if (verb && strcmp(verb, "BYE") == 0) {
            break;
        } else {
            pthread_mutex_lock(&w->wlock);
            proto_send(fd, "ERR bad request");
            pthread_mutex_unlock(&w->wlock);
            break;
        }
    }

    /* the worker is gone: its RUNNING jobs go back to the queue */
    jobs_lock();
    w->dead = 1;
    sched_worker_remove(w);                /* before close(), see sched.h */
    n = jobs_worker_lost(w);
    printf("server: worker %s gone, %d job(s) back to QUEUED\n", w->name, n);
    dispatch(&ops);
    jobs_unlock();

    pthread_mutex_destroy(&w->wlock);
    free(w);
    free(r);
}

/* ------------------------------------------------------------------ */
/* one thread per connection                                           */
/* ------------------------------------------------------------------ */

static void *conn_thread(void *arg)
{
    conn_t *c = arg;
    char line[PROTO_LINE_MAX];
    proto_reader_t *r = malloc(sizeof *r);   /* 4 KB, keep it off the stack */
    char *rest = line, *verb;
    int got;

    if (!r)
        goto out;
    proto_reader_init(r, c->fd);
    got = proto_read_line(r, line, sizeof line);
    if (got == PROTO_TOOLONG) {
        proto_send(c->fd, "ERR line too long");
        goto out;
    }
    if (got != PROTO_LINE)
        goto out;                  /* left before a full line: nothing happens */

    verb = proto_field(&rest);
    if (verb == NULL)
        proto_send(c->fd, "ERR bad request");
    else if (strcmp(verb, "HELLO") == 0)
        serve_worker(c->fd, c->name, rest);
    else if (!strcmp(verb, "SUBMIT") || !strcmp(verb, "STATUS") ||
             !strcmp(verb, "CANCEL") || !strcmp(verb, "FETCH"))
        do_client(c->fd, verb, rest);
    else
        proto_send(c->fd, "ERR bad request");
out:
    free(r);
    close(c->fd);
    free(c);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

/* Only async-signal-safe things here. shutdown() makes the blocked
 * accept() in main return, even if the signal came just before it. */
static void on_term(int sig)
{
    (void)sig;
    got_term = 1;
    if (listen_fd >= 0)
        shutdown(listen_fd, SHUT_RDWR);
}

int main(int argc, char *argv[])
{
    struct sigaction sa;
    sigset_t term;
    long port;

    setvbuf(stdout, NULL, _IOLBF, 0);      /* one log line at a time */
    if (argc != 2 || proto_parse_int(argv[1], 1, 65535, &port) != 0) {
        fprintf(stderr, "usage: ./server <port>\n");
        return 4;
    }

    /* Block SIGTERM before any thread exists. New threads inherit the
     * mask, so only main (which unblocks it below) ever gets it. */
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    sigaddset(&term, SIGINT);
    pthread_sigmask(SIG_BLOCK, &term, NULL);
    proto_ignore_sigpipe();

    sched_init(-1, 0);                     /* SCHED_POLICY / SCHED_AGING */
    if (jobs_init("jobs.log", "out", TEAM_NUMBER) != 0) {
        fprintf(stderr, "server: cannot open jobs.log\n");
        return 1;
    }

    listen_fd = proto_listen((int)port);
    if (listen_fd == -1) {
        fprintf(stderr, "server: cannot listen on port %ld: %s\n", port, strerror(errno));
        return 1;
    }
    printf("server: listening on port %ld\n", port);

    /* no SA_RESTART: accept() must stop when SIGTERM comes */
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    pthread_sigmask(SIG_UNBLOCK, &term, NULL);

    while (!got_term) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof peer;
        pthread_attr_t attr;
        pthread_t tid;
        conn_t *c;
        int fd = accept(listen_fd, (struct sockaddr *)&peer, &plen);

        if (fd == -1) {
            if (got_term)
                break;
            if (errno == EINTR || errno == ECONNABORTED || errno == EMFILE ||
                errno == ENFILE || errno == ENOBUFS || errno == ENOMEM)
                continue;                  /* try again, don't die */
            perror("server: accept");
            break;
        }
        c = malloc(sizeof *c);
        if (!c) {
            close(fd);
            continue;
        }
        c->fd = fd;
        snprintf(c->name, sizeof c->name, "%s:%d",
                 inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));
        printf("server: connection from %s\n", c->name);

        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);  /* no join needed */
        if (pthread_create(&tid, &attr, conn_thread, c) != 0) {
            close(fd);
            free(c);
        }
        pthread_attr_destroy(&attr);
    }

    /* SIGTERM: everything is already in jobs.log, so just leave. Taking
     * the lock first means no thread is in the middle of a change. */
    printf("server: SIGTERM, shutting down\n");
    close(listen_fd);
    jobs_lock();
    exit(0);
}
