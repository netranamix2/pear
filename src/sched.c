/* sched.c - the job queue, the scheduling policy and the worker slots.
 * Owner: Akmal. See sched.h for how the server uses it.
 *
 * Policy (default: priority with aging):
 *   Every queued job has an effective priority
 *       eff = priority + waited_seconds / aging_sec      (capped at 9)
 *   The job with the highest eff runs first; on a tie, the oldest
 *   submission (smallest seq) wins. A priority-0 job that waits long
 *   enough reaches 9, and then beats every newer 9 on the tie rule, so
 *   no job waits forever: that is what stops starvation.
 *
 *   SJF: smallest effective timeout first, eff = timeout - waited/aging_sec
 *   (floor 0), ties by seq. A job that has waited 9 * aging_sec (45 s by
 *   default) gets eff 0 and goes first, so SJF has the same bound on waiting
 *   as priority, even for a job with a timeout of one day.
 *   FIFO: smallest seq first.
 *
 *   Every pick prints a trace line with the wall-clock time (HH:MM:SS).
 */
#include "sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCHED_ID_LEN        32
#define SCHED_MAX_PRIO      9
#define SCHED_DEFAULT_AGING 5

typedef struct {
    void  *job;
    char   id[SCHED_ID_LEN];
    int    seq;
    int    timeout;
    int    priority;
    time_t enqueued;
} qitem_t;

typedef struct {
    void *conn;
    int   k;      /* total slots */
    int   used;   /* slots running a job */
} wslot_t;

static qitem_t  *queue;
static int       qlen, qcap;
static wslot_t  *workers;
static int       wlen, wcap;
static policy_t  policy = POLICY_PRIORITY;
static int       aging = SCHED_DEFAULT_AGING;
static time_t  (*clock_fn)(void);
static qitem_t   last_pick;     /* for sched_unpick() */
static int       have_last;

static time_t now(void)
{
    return clock_fn ? clock_fn() : time(NULL);
}

void sched_set_clock(time_t (*fn)(void))
{
    clock_fn = fn;
}

void sched_init(int p, int aging_sec)
{
    const char *env;

    if (p < 0) {
        p = POLICY_PRIORITY;
        env = getenv("SCHED_POLICY");
        if (env && strcmp(env, "fifo") == 0)
            p = POLICY_FIFO;
        else if (env && strcmp(env, "sjf") == 0)
            p = POLICY_SJF;
    }
    if (aging_sec <= 0) {
        env = getenv("SCHED_AGING");
        aging_sec = env ? atoi(env) : 0;
        if (aging_sec <= 0)
            aging_sec = SCHED_DEFAULT_AGING;
    }
    policy = (policy_t)p;
    aging = aging_sec;
    fprintf(stderr, "sched: policy %s, aging %d s\n", sched_policy_name(), aging);
}

policy_t sched_policy(void)
{
    return policy;
}

const char *sched_policy_name(void)
{
    switch (policy) {
    case POLICY_FIFO: return "fifo";
    case POLICY_SJF:  return "sjf";
    default:          return "priority";
    }
}

/* ---------------- the queue ---------------- */

int sched_add(void *job, const char *id, int seq, int timeout, int priority)
{
    qitem_t *it;

    if (qlen == qcap) {
        int ncap = qcap ? qcap * 2 : 16;
        qitem_t *n = realloc(queue, ncap * sizeof *n);
        if (!n)
            return -1;
        queue = n;
        qcap = ncap;
    }
    if (priority < 0)
        priority = 0;
    if (priority > SCHED_MAX_PRIO)
        priority = SCHED_MAX_PRIO;

    it = &queue[qlen++];
    it->job = job;
    snprintf(it->id, sizeof it->id, "%s", id ? id : "?");
    it->seq = seq;
    it->timeout = timeout;
    it->priority = priority;
    it->enqueued = now();
    return 0;
}

static void remove_at(int i)
{
    /* keep the order, so the queue reads oldest-first */
    memmove(&queue[i], &queue[i + 1], (qlen - i - 1) * sizeof *queue);
    qlen--;
}

int sched_remove(void *job)
{
    for (int i = 0; i < qlen; i++)
        if (queue[i].job == job) {
            remove_at(i);
            return 0;
        }
    return -1;
}

int sched_len(void)
{
    return qlen;
}

/* The value the policy compares: bigger is better. */
static long score(const qitem_t *it, time_t t)
{
    long waited = (long)(t - it->enqueued);
    long bonus = waited > 0 ? waited / aging : 0;

    switch (policy) {
    case POLICY_FIFO:
        return 0;                               /* only seq decides */
    case POLICY_SJF: {
        long eff = it->timeout - bonus;         /* shorter is better */
        if (waited >= (long)SCHED_MAX_PRIO * aging)
            eff = 0;                            /* waited long enough */
        return -(eff < 0 ? 0 : eff);
    }
    default: {
        long eff = it->priority + bonus;
        return eff > SCHED_MAX_PRIO ? SCHED_MAX_PRIO : eff;
    }
    }
}

void *sched_next(void)
{
    time_t t = now();
    int best = -1;
    long best_score = 0;
    void *job;

    for (int i = 0; i < qlen; i++) {
        long s = score(&queue[i], t);
        if (best < 0 || s > best_score ||
            (s == best_score && queue[i].seq < queue[best].seq)) {
            best = i;
            best_score = s;
        }
    }
    if (best < 0)
        return NULL;

    /* the trace line quoted in the report, section 3 */
    struct tm tm;
    char hms[16] = "??:??:??";
    if (localtime_r(&t, &tm))
        strftime(hms, sizeof hms, "%H:%M:%S", &tm);
    fprintf(stderr,
            "%s sched: pick %s policy=%s prio=%d timeout=%d waited=%lds eff=%ld left=%d\n",
            hms, queue[best].id, sched_policy_name(), queue[best].priority,
            queue[best].timeout, (long)(t - queue[best].enqueued),
            policy == POLICY_SJF ? -best_score : best_score, qlen - 1);

    job = queue[best].job;
    last_pick = queue[best];
    have_last = 1;
    remove_at(best);
    return job;
}

int sched_unpick(void)
{
    if (!have_last)
        return -1;
    if (qlen == qcap) {
        int ncap = qcap ? qcap * 2 : 16;
        qitem_t *n = realloc(queue, ncap * sizeof *n);
        if (!n)
            return -1;
        queue = n;
        qcap = ncap;
    }
    queue[qlen++] = last_pick;   /* order in the array does not matter */
    have_last = 0;
    fprintf(stderr, "sched: unpick %s (back in the queue)\n", last_pick.id);
    return 0;
}

/* ---------------- worker slots ---------------- */

static wslot_t *find_worker(void *conn)
{
    for (int i = 0; i < wlen; i++)
        if (workers[i].conn == conn)
            return &workers[i];
    return NULL;
}

int sched_worker_add(void *conn, int k)
{
    if (k < 1)
        k = 1;
    if (wlen == wcap) {
        int ncap = wcap ? wcap * 2 : 8;
        wslot_t *n = realloc(workers, ncap * sizeof *n);
        if (!n)
            return -1;
        workers = n;
        wcap = ncap;
    }
    workers[wlen].conn = conn;
    workers[wlen].k = k;
    workers[wlen].used = 0;
    wlen++;
    return 0;
}

void sched_worker_remove(void *conn)
{
    for (int i = 0; i < wlen; i++)
        if (workers[i].conn == conn) {
            workers[i] = workers[--wlen];
            return;
        }
}

void *sched_worker_free(void)
{
    wslot_t *best = NULL;

    for (int i = 0; i < wlen; i++) {
        int free_slots = workers[i].k - workers[i].used;
        if (free_slots > 0 && (!best || free_slots > best->k - best->used))
            best = &workers[i];
    }
    return best ? best->conn : NULL;
}

void sched_worker_take(void *conn)
{
    wslot_t *w = find_worker(conn);
    if (w && w->used < w->k)
        w->used++;
}

void sched_worker_release(void *conn)
{
    wslot_t *w = find_worker(conn);
    if (w && w->used > 0)
        w->used--;
}

int sched_worker_slots(void *conn)
{
    wslot_t *w = find_worker(conn);
    return w ? w->k - w->used : -1;
}
