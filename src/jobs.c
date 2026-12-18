/* jobs.c - the job table, the journal and recovery.
 * Owner: Humoyun. See jobs.h for the rules and for how the server uses it.
 *
 * Three ideas to keep in mind:
 *   1. Write first. job_set_state() journals the change, and only if that
 *      succeeded does it change memory. If the server dies after the journal
 *      line but before the answer, a restart finds the change in jobs.log.
 *      If it dies before the line, the change never happened. Never in between.
 *   2. The journal is the truth. At start-up apply() replays every line into
 *      an empty table; apply() never writes to the journal.
 *   3. A job that was RUNNING when the server died is put back to QUEUED: we
 *      cannot know if it finished. So a command can run TWICE (see the note
 *      at jobs_init). That is "at least once", not "exactly once".
 */
#include "jobs.h"
#include "journal.h"
#include "sched.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

static pthread_mutex_t table_mutex = PTHREAD_MUTEX_INITIALIZER;

static job_t **table;          /* every job, in submission order */
static int     tlen, tcap;
static int     journal_fd = -1;
static int     my_team;
static int     next_seq = 1;
static char    out_dir[256];

void jobs_lock(void)   { pthread_mutex_lock(&table_mutex); }
void jobs_unlock(void) { pthread_mutex_unlock(&table_mutex); }
int  jobs_journal_fd(void) { return journal_fd; }
int  jobs_count(void)      { return tlen; }

/* ---------------------------------------------------------------- ids */

/* "T5-7" -> team 5, n 7. Only digits, n >= 1, at most 31 bytes. */
static int parse_id(const char *id, int *team, int *n)
{
    const char *p = id;
    long t = 0, v = 0;

    if (strlen(id) >= JOBS_ID_LEN || *p++ != 'T' || *p < '0' || *p > '9')
        return -1;
    while (*p >= '0' && *p <= '9') {
        t = t * 10 + (*p++ - '0');
        if (t > 1000000)
            return -1;
    }
    if (*p++ != '-' || *p < '0' || *p > '9')
        return -1;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p++ - '0');
        if (v > 1000000000)
            return -1;
    }
    if (*p != '\0' || v < 1)
        return -1;
    *team = (int)t;
    *n = (int)v;
    return 0;
}

int jobs_valid_id(const char *id)
{
    int team, n;
    return id && parse_id(id, &team, &n) == 0 && team == my_team;
}

job_t *jobs_find(const char *id)
{
    if (!jobs_valid_id(id))
        return NULL;
    for (int i = 0; i < tlen; i++)
        if (strcmp(table[i]->id, id) == 0)
            return table[i];
    return NULL;
}

/* ------------------------------------------------------------- states */

static void state_text(jstate_t st, int code, char *buf, size_t size)
{
    switch (st) {
    case ST_QUEUED:         snprintf(buf, size, "QUEUED");               break;
    case ST_RUNNING:        snprintf(buf, size, "RUNNING");              break;
    case ST_DONE:           snprintf(buf, size, "DONE %d", code);        break;
    case ST_KILLED_TIMEOUT: snprintf(buf, size, "KILLED TIMEOUT");       break;
    case ST_KILLED_SIGNAL:  snprintf(buf, size, "KILLED SIGNAL %d", code); break;
    case ST_CANCELLED:      snprintf(buf, size, "CANCELLED");            break;
    }
}

void jobs_state_str(const job_t *j, char *buf, size_t size)
{
    state_text(j->state, j->code, buf, size);
}

int jobs_is_finished(const job_t *j)
{
    return j->state == ST_DONE || j->state == ST_KILLED_TIMEOUT ||
           j->state == ST_KILLED_SIGNAL || j->state == ST_CANCELLED;
}

/* The only two places that write job->state: this function, called by
 * job_set_state() (after the journal) and by apply() (replay). */
static void state_apply(job_t *j, jstate_t st, int code)
{
    j->state = st;
    j->code = (st == ST_DONE || st == ST_KILLED_SIGNAL) ? code : 0;
}

int job_set_state(job_t *j, jstate_t st, int code)
{
    char text[48], line[JOURNAL_LINE];

    state_text(st, code, text, sizeof text);
    snprintf(line, sizeof line, "STATE %s %s", j->id, text);
    if (journal_append(journal_fd, line) != 0) {      /* 1. write first   */
        fprintf(stderr, "jobs: journal write failed (%s): %s unchanged\n",
                strerror(errno), j->id);
        return -1;
    }
    state_apply(j, st, code);                         /* 2. then memory   */
    return 0;
}

/* ------------------------------------------------------------ the table */

static int table_reserve(void)
{
    if (tlen == tcap) {
        int ncap = tcap ? tcap * 2 : 64;
        job_t **nt = realloc(table, (size_t)ncap * sizeof *nt);
        if (!nt)
            return -1;
        table = nt;
        tcap = ncap;
    }
    return 0;
}

static job_t *job_new(int seq, int timeout, int priority, const char *cmd)
{
    job_t *j;

    if (strlen(cmd) > JOBS_CMD_MAX)
        return NULL;
    j = calloc(1, sizeof *j);
    if (!j)
        return NULL;
    snprintf(j->id, sizeof j->id, "T%d-%d", my_team, seq);
    j->seq = seq;
    j->timeout = timeout;
    j->priority = priority;
    strcpy(j->cmd, cmd);
    j->state = ST_QUEUED;
    return j;
}

job_t *jobs_submit(int timeout, int priority, const char *cmd, int *err)
{
    char line[JOURNAL_LINE];
    job_t *j;

    if (table_reserve() != 0 || !(j = job_new(next_seq, timeout, priority, cmd))) {
        *err = JOBS_E_NOMEM;
        return NULL;
    }
    /* Into the queue first (memory only), so that a failure leaves nothing
     * half done. If the journal then fails we take it out again. */
    if (sched_add(j, j->id, j->seq, timeout, priority) != 0) {
        free(j);
        *err = JOBS_E_NOMEM;
        return NULL;
    }
    snprintf(line, sizeof line, "SUBMIT %s %d %d %s", j->id, timeout, priority, cmd);
    if (journal_append(journal_fd, line) != 0) {      /* write first */
        fprintf(stderr, "jobs: journal write failed (%s): %s not accepted\n",
                strerror(errno), j->id);
        sched_remove(j);
        free(j);
        *err = JOBS_E_JOURNAL;
        return NULL;
    }
    table[tlen++] = j;                                /* then memory */
    next_seq++;
    return j;
}

int jobs_mark_running(void *job, void *worker)
{
    job_t *j = job;

    if (job_set_state(j, ST_RUNNING, 0) != 0)
        return -1;
    j->worker = worker;
    return 0;
}

cancel_result_t jobs_cancel(const char *id, void **worker)
{
    job_t *j = jobs_find(id);

    if (!j)
        return CANCEL_UNKNOWN;
    if (j->state == ST_QUEUED) {
        if (job_set_state(j, ST_CANCELLED, 0) != 0)
            return CANCEL_ERR_JOURNAL;
        sched_remove(j);
        return CANCEL_DONE_QUEUED;
    }
    if (j->state == ST_RUNNING) {
        /* Row 5 wants CANCELLED at once, so the state changes now and does
         * not wait for the worker. j->worker stays set: that worker still
         * holds a slot until its REPORT arrives. */
        if (job_set_state(j, ST_CANCELLED, 0) != 0)
            return CANCEL_ERR_JOURNAL;
        *worker = j->worker;
        return CANCEL_DONE_RUNNING;
    }
    return CANCEL_FINISHED;
}

/* --------------------------------------------------------------- output */

static void out_path(const char *id, char *buf, size_t size, const char *suffix)
{
    snprintf(buf, size, "%s/%s%s", out_dir, id, suffix);
}

static int write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* Save the output so that out/<id> is either the whole thing or not there:
 * write out/<id>.tmp, fsync it, rename it, fsync the directory. */
static int save_output(const job_t *j, const char *data, size_t len)
{
    char tmp[300], dst[300];
    int fd, dfd;

    out_path(j->id, tmp, sizeof tmp, ".tmp");
    out_path(j->id, dst, sizeof dst, "");
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    if (write_all(fd, data, len) != 0 || fsync(fd) != 0) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    close(fd);
    if (rename(tmp, dst) != 0) {
        unlink(tmp);
        return -1;
    }
    dfd = open(out_dir, O_RDONLY);
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
    return 0;
}

char *jobs_read_output(const job_t *j, size_t *len)
{
    char path[300], *buf;
    struct stat st;
    size_t got = 0;
    int fd;

    out_path(j->id, path, sizeof path, "");
    *len = 0;
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return calloc(1, 1);                    /* never saved: empty */
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return calloc(1, 1);
    }
    buf = malloc((size_t)st.st_size + 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    while (got < (size_t)st.st_size) {
        ssize_t r = read(fd, buf + got, (size_t)st.st_size - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    close(fd);
    buf[got] = '\0';
    *len = got;
    return buf;
}

int jobs_report(const char *id, void *worker, const char *result, int code,
                const char *out, size_t len)
{
    job_t *j = jobs_find(id);
    jstate_t st;

    if (strcmp(result, "DONE") == 0)           st = ST_DONE;
    else if (strcmp(result, "TIMEOUT") == 0)   st = ST_KILLED_TIMEOUT;
    else if (strcmp(result, "SIGNAL") == 0)    st = ST_KILLED_SIGNAL;
    else if (strcmp(result, "CANCELLED") == 0) st = ST_CANCELLED;
    else
        return -2;

    /* Only the worker that was given the job may report it. */
    if (!j || !worker || j->worker != worker ||
        (j->state != ST_RUNNING && j->state != ST_CANCELLED))
        return 0;

    if (save_output(j, out, len) != 0) {                  /* output first   */
        fprintf(stderr, "jobs: cannot save output of %s: %s\n",
                j->id, strerror(errno));
        return -1;
    }
    if (j->state == ST_RUNNING &&                          /* then the state */
        job_set_state(j, st, code) != 0)
        return -1;
    /* An already CANCELLED job keeps its state: only its output is new. */
    j->worker = NULL;
    return 1;
}

int jobs_worker_lost(void *worker)
{
    int n = 0;

    for (int i = 0; i < tlen; i++) {
        job_t *j = table[i];

        if (j->worker != worker || !worker)
            continue;
        if (j->state == ST_RUNNING) {
            if (job_set_state(j, ST_QUEUED, 0) != 0) {
                /* The journal is broken, but we cannot leave the job
                 * RUNNING on a worker that is gone. This is safe: the log
                 * says RUNNING, and a restart turns RUNNING into QUEUED. */
                state_apply(j, ST_QUEUED, 0);
            }
            j->worker = NULL;
            if (sched_add(j, j->id, j->seq, j->timeout, j->priority) != 0)
                fprintf(stderr, "jobs: out of memory, %s not requeued\n", j->id);
            n++;
        } else {
            j->worker = NULL;       /* CANCELLED: its REPORT will not come */
        }
    }
    return n;
}

/* --------------------------------------------------------------- replay */

/* Next space-separated field of *p (it is cut at the space), or NULL. */
static char *next_field(char **p)
{
    char *s = *p, *sp;

    if (!s || !*s)
        return NULL;
    sp = strchr(s, ' ');
    if (sp) {
        *sp = '\0';
        *p = sp + 1;
    } else {
        *p = s + strlen(s);
    }
    return s;
}

static int to_int(const char *s, int lo, int hi, int *out)
{
    char *end;
    long v;

    if (!s || !*s)
        return -1;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno || *end != '\0' || v < lo || v > hi)
        return -1;
    *out = (int)v;
    return 0;
}

static job_t *find_for_replay(const char *id, int *seq)
{
    int team;

    if (parse_id(id, &team, seq) != 0 || team != my_team)
        return NULL;
    return jobs_find(id);
}

/* Replay ONE journal line into the table. It never writes to the journal.
 * A line that is unknown or damaged is skipped, not fatal. */
static void apply(const char *text)
{
    char line[JOURNAL_LINE], *p = line, *verb, *id;
    int team, seq;

    snprintf(line, sizeof line, "%s", text);
    verb = next_field(&p);
    id = next_field(&p);
    if (!verb || !id || parse_id(id, &team, &seq) != 0 || team != my_team)
        return;

    if (strcmp(verb, "SUBMIT") == 0) {
        char *ts = next_field(&p), *ps = next_field(&p);
        int timeout, prio;
        job_t *j;

        if (to_int(ts, 1, 86400, &timeout) != 0 || to_int(ps, 0, 9, &prio) != 0 ||
            !p || !*p || jobs_find(id) != NULL || table_reserve() != 0)
            return;
        j = job_new(seq, timeout, prio, p);      /* p = the rest = the cmd */
        if (!j)
            return;
        table[tlen++] = j;
        if (seq >= next_seq)
            next_seq = seq + 1;
    } else if (strcmp(verb, "STATE") == 0) {
        job_t *j = find_for_replay(id, &seq);
        char *w = next_field(&p), *a;
        int code = 0;

        if (!j || !w)
            return;
        if (strcmp(w, "QUEUED") == 0)
            state_apply(j, ST_QUEUED, 0);
        else if (strcmp(w, "RUNNING") == 0)
            state_apply(j, ST_RUNNING, 0);
        else if (strcmp(w, "CANCELLED") == 0)
            state_apply(j, ST_CANCELLED, 0);
        else if (strcmp(w, "DONE") == 0 && to_int(next_field(&p), 0, 255, &code) == 0)
            state_apply(j, ST_DONE, code);
        else if (strcmp(w, "KILLED") == 0 && (a = next_field(&p)) != NULL) {
            if (strcmp(a, "TIMEOUT") == 0)
                state_apply(j, ST_KILLED_TIMEOUT, 0);
            else if (strcmp(a, "SIGNAL") == 0 && to_int(next_field(&p), 1, 255, &code) == 0)
                state_apply(j, ST_KILLED_SIGNAL, code);
        }
    }
    /* any other verb: skipped */
}

/* ----------------------------------------------------------- start / stop */

int jobs_init(const char *journal_path, const char *outdir, int team)
{
    char line[JOURNAL_LINE];
    int r, requeued = 0, queued = 0;

    jobs_shutdown();
    my_team = team;
    next_seq = 1;
    snprintf(out_dir, sizeof out_dir, "%s", outdir);
    if (mkdir(out_dir, 0755) != 0 && errno != EEXIST) {
        perror("jobs: mkdir out");
        return -1;
    }

    /* 1. replay. No journal yet = first start: nothing to do. A torn last
     *    line is dropped by journal_next(). */
    r = journal_read_open(journal_path);
    while (journal_next(r, line, sizeof line) == 1)
        apply(line);
    journal_read_close(r);

    /* 2. open for writing (this also cuts off a torn last line). */
    journal_fd = journal_open(journal_path);
    if (journal_fd < 0) {
        perror("jobs: cannot open journal");
        return -1;
    }

    /* 3. A job that was RUNNING may or may not have finished: we cannot
     *    know, so it runs again. Its command may therefore run TWICE
     *    ("echo x >> file" would write x twice). Nothing is journalled here:
     *    the log still says RUNNING, and the next restart does the same.
     *    Then queue every QUEUED job, oldest first. */
    for (int i = 0; i < tlen; i++) {
        job_t *j = table[i];

        if (j->state == ST_RUNNING) {
            state_apply(j, ST_QUEUED, 0);
            requeued++;
        }
        if (j->state == ST_QUEUED) {
            if (sched_add(j, j->id, j->seq, j->timeout, j->priority) != 0)
                fprintf(stderr, "jobs: out of memory, %s not queued\n", j->id);
            queued++;
        }
    }
    fprintf(stderr, "server: recovered %d jobs from %s (%d queued, %d were RUNNING)\n",
            tlen, journal_path, queued, requeued);
    return 0;
}

void jobs_shutdown(void)
{
    for (int i = 0; i < tlen; i++)
        free(table[i]);
    free(table);
    table = NULL;
    tlen = tcap = 0;
    if (journal_fd >= 0)
        close(journal_fd);
    journal_fd = -1;
}
