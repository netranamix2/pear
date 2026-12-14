/* sched.h - the job queue, the scheduling policy and the worker slots.
 * Owner: Akmal (Scheduler and policy).
 *
 * The scheduler does not own jobs: the job table (jobs.c) does. The
 * scheduler only keeps a queue of pointers to QUEUED jobs, plus what the
 * policy needs (submission order, timeout, priority, time it was queued).
 *
 * Locking: not thread-safe on its own. Every call must be made while the
 * caller holds the job table mutex, so the queue and the table always agree.
 *
 * Use in the server:
 *     on submit / requeue:   sched_add(job, job->id, seq, timeout, prio);
 *     on cancel of QUEUED:   sched_remove(job);
 *     on worker HELLO K:     sched_worker_add(conn, K);
 *     on worker REPORT:      sched_worker_release(conn);   (only for a job
 *                            this worker was given: the server checks)
 *     on worker gone:        sched_worker_remove(conn);    BEFORE close()
 *     after any of these:    dispatch(&ops);   (see dispatch.h)
 *
 * Do not write your own pick loop: dispatch() already does it, in this
 * order, so that no job is ever lost from the queue:
 *     w = sched_worker_free(); job = sched_next();
 *     journal RUNNING fails  -> sched_unpick();   job back, nothing sent
 *     ok                     -> sched_worker_take(w); send RUN
 *     send fails             -> sched_worker_remove(w); worker_lost(w)
 *                               (requeues the job with sched_add)
 *
 * Worker identity: conn must stay unique while the worker is registered.
 * Pass the connection struct pointer, not the fd. If you pass the fd, call
 * sched_worker_remove() before close(), or a new connection that gets the
 * same fd number would inherit the old slot count.
 */
#ifndef SCHED_H
#define SCHED_H

#include <time.h>

typedef enum {
    POLICY_FIFO,      /* oldest submission first                          */
    POLICY_SJF,       /* smallest timeout first, with aging               */
    POLICY_PRIORITY   /* highest priority (9) first, with aging (default) */
} policy_t;

/* Pick the policy and the aging step (seconds of waiting per +1 priority,
 * or per -1 second of timeout for SJF). Pass -1 / 0 to read the environment
 * variables SCHED_POLICY=fifo|sjf|priority and SCHED_AGING=<seconds>.
 * Call once at server start. */
void sched_init(int policy, int aging_sec);
policy_t sched_policy(void);
const char *sched_policy_name(void);

/* ---- the queue ---- */

/* Add a QUEUED job. id is copied (for the trace). seq is the job's
 * submission number (the n of T12-n): it orders FIFO and breaks ties.
 * Returns 0, or -1 if out of memory. */
int sched_add(void *job, const char *id, int seq, int timeout, int priority);

/* Remove a job that is still queued (cancel). Returns 0, or -1 if not queued. */
int sched_remove(void *job);

/* Remove and return the job the policy picks next, or NULL if empty.
 * Prints one trace line to stderr for every pick. */
void *sched_next(void);

/* Put the job returned by the last sched_next() back, exactly as it was
 * (same seq, same waiting time). Used when the dispatch could not be
 * journalled. Returns 0, or -1 if there is nothing to put back. */
int sched_unpick(void);

int sched_len(void);

/* ---- worker slots ---- */

/* conn identifies the worker (its connection, its fd, ...). k = slots. */
int  sched_worker_add(void *conn, int k);
void sched_worker_remove(void *conn);
/* A worker with a free slot (the one with the most free slots), or NULL. */
void *sched_worker_free(void);
void sched_worker_take(void *conn);     /* a job was sent: one slot less */
void sched_worker_release(void *conn);  /* a job finished: one slot more */
int  sched_worker_slots(void *conn);    /* free slots, or -1 if unknown  */

/* For tests: replace time(NULL) with a fake clock. NULL restores it. */
void sched_set_clock(time_t (*now)(void));

#endif
