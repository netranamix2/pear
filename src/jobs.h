/* jobs.h - the job table, the journal and recovery.
 * Owner: Humoyun (Durability and recovery). Wire format: docs/protocol.md.
 *
 * The job table is the one place that knows the state of every job.
 *
 * Rules (protocol.md section 3, "write first, then answer"):
 *   - job_set_state() is the ONLY function that changes a job's state while
 *     the server runs. It calls journal_append() first; only when that
 *     returns 0 does it change memory. Nobody writes job->state anywhere else.
 *   - apply() (jobs.c) replays a journal line at start-up. It changes the
 *     table but NEVER writes to the journal.
 *
 * Locking: the table has ONE mutex. The server takes it with jobs_lock()
 * before it calls anything below (except jobs_init / jobs_shutdown) and
 * releases it with jobs_unlock() after it has answered. Holding it keeps the
 * order of the lines in jobs.log the same as the order of the changes.
 *
 * Journal lines (suggested by Details 2):
 *     SUBMIT T5-7 10 0 sort big.txt        id timeout priority cmd
 *     STATE T5-7 RUNNING
 *     STATE T5-7 DONE 0 | KILLED TIMEOUT | KILLED SIGNAL 9 | CANCELLED | QUEUED
 *
 * How the server uses this file (pseudo code):
 *     main:        jobs_init("jobs.log", "out", 5);       // replays the log
 *     SUBMIT:      j = jobs_submit(t, p, cmd, &err);      // err: JOBS_E_*
 *     STATUS:      j = jobs_find(id);  jobs_state_str(j, buf, sizeof buf);
 *     CANCEL:      r = jobs_cancel(id, &w);               // see jobs_cancel
 *     FETCH:       jobs_read_output(j, &len);
 *     REPORT:      r = jobs_report(id, worker, result, code, out, len);
 *                  if (r == 1) sched_worker_release(worker);
 *     worker gone: sched_worker_remove(w); jobs_worker_lost(w); close(fd);
 *     dispatch():  dispatch_ops_t.mark_running = jobs_mark_running;
 *                  dispatch_ops_t.worker_lost  = (server function that calls
 *                                                 jobs_worker_lost + close)
 *     after each:  dispatch(&ops);
 */
#ifndef JOBS_H
#define JOBS_H

#include <stddef.h>

#define JOBS_ID_LEN   32      /* protocol: an id is at most 31 bytes        */
#define JOBS_CMD_MAX  4000    /* protocol: a command is at most 4000 bytes  */

typedef enum {
    ST_QUEUED,
    ST_RUNNING,
    ST_DONE,              /* code = exit code                               */
    ST_KILLED_TIMEOUT,
    ST_KILLED_SIGNAL,     /* code = signal number                           */
    ST_CANCELLED
} jstate_t;

typedef struct job {
    char     id[JOBS_ID_LEN];          /* "T5-7"                            */
    int      seq;                      /* the 7 of T5-7                     */
    int      timeout;                  /* seconds, 1 to 86400               */
    int      priority;                 /* 0 to 9                            */
    char     cmd[JOBS_CMD_MAX + 1];
    jstate_t state;
    int      code;
    void    *worker;   /* the worker that has it: set while RUNNING, and
                        * after a cancel of a RUNNING job until that worker's
                        * REPORT arrives (it still holds a slot). Else NULL. */
} job_t;

/* errors of jobs_submit() */
#define JOBS_E_JOURNAL  1     /* answer "ERR journal"   */
#define JOBS_E_NOMEM    2     /* answer "ERR no memory" */

/* results of jobs_cancel() */
typedef enum {
    CANCEL_DONE_QUEUED,   /* was QUEUED: now CANCELLED, left the queue      */
    CANCEL_DONE_RUNNING,  /* was RUNNING: now CANCELLED; *worker must get
                           * "CANCEL <id>"; answer the client at once       */
    CANCEL_FINISHED,      /* already DONE / KILLED / CANCELLED -> FINISHED  */
    CANCEL_UNKNOWN,       /* no such id                                     */
    CANCEL_ERR_JOURNAL    /* journal failed, nothing changed -> ERR journal */
} cancel_result_t;

/* ---- start and stop ---- */

/* Create outdir, open the journal, replay it, put every RUNNING job back to
 * QUEUED, add all QUEUED jobs to the scheduler (oldest first), and make new
 * ids continue after the highest old one. team = the number in T<team>-n.
 * Call after sched_init(). Returns 0, or -1 (cannot open the journal). */
int  jobs_init(const char *journal_path, const char *outdir, int team);
void jobs_shutdown(void);          /* free the table, close the journal     */

void jobs_lock(void);
void jobs_unlock(void);

/* ---- the table (caller holds the lock) ---- */

int     jobs_valid_id(const char *id);    /* "T<team>-<n>", n >= 1, 1 = ok  */
job_t  *jobs_find(const char *id);        /* NULL if unknown or invalid     */

/* Journal SUBMIT, then add the job to the table and the scheduler.
 * Returns the job, or NULL with *err = JOBS_E_*. The caller has already
 * checked timeout (1..86400), priority (0..9) and the command. */
job_t  *jobs_submit(int timeout, int priority, const char *cmd, int *err);

/* THE state-change function. Journals "STATE <id> ..." first; if that fails
 * it returns -1 and the job is unchanged. Else it changes memory, returns 0.
 * code: exit code or signal number, 0 when unused. */
int     job_set_state(job_t *j, jstate_t st, int code);

/* "QUEUED", "RUNNING", "DONE 0", "KILLED TIMEOUT", "KILLED SIGNAL 9",
 * "CANCELLED": the text after the id in "STATE <id> <state>". */
void    jobs_state_str(const job_t *j, char *buf, size_t size);

/* Is the job finished (DONE, KILLED or CANCELLED)? FETCH needs this. */
int     jobs_is_finished(const job_t *j);

/* dispatch_ops_t.mark_running: journal "STATE <id> RUNNING", then mark the
 * job RUNNING on this worker. 0, or -1 if the journal failed (no change). */
int     jobs_mark_running(void *job, void *worker);

/* Cancel one job. See cancel_result_t. *worker is set only for
 * CANCEL_DONE_RUNNING. */
cancel_result_t jobs_cancel(const char *id, void **worker);

/* A REPORT arrived from `worker`: result is "DONE", "TIMEOUT", "SIGNAL" or
 * "CANCELLED", code as in the message, out/len the raw output bytes.
 * Writes the output to out/<id> FIRST, then journals the final state.
 * Returns  1: the job was given to this worker: output saved, the state is
 *             final (a job that was already CANCELLED keeps that state), so
 *             the server must call sched_worker_release(worker);
 *          0: not this worker's job (unknown id, or someone else's, or
 *             already finished): ignore it, free no slot;
 *         -1: the output or the journal could not be written: the job keeps
 *             its old state; the server should treat the worker as gone;
 *         -2: bad result word: bad request. */
int     jobs_report(const char *id, void *worker, const char *result,
                    int code, const char *out, size_t len);

/* The worker is gone (BYE, closed, or a failed send): every job RUNNING on
 * it goes back to QUEUED (journalled) and into the scheduler; a job that was
 * cancelled while RUNNING there stays CANCELLED and forgets the worker.
 * The server calls sched_worker_remove() before this, and close() after.
 * Returns how many jobs were requeued. */
int     jobs_worker_lost(void *worker);

/* ---- job output ---- */

/* Returns a malloc'ed copy of out/<id> (free() it), *len = its size. An
 * output that was never saved gives an empty buffer and *len = 0.
 * NULL only if out of memory. */
char   *jobs_read_output(const job_t *j, size_t *len);

/* For tests: the journal's file descriptor, and the table size. */
int     jobs_journal_fd(void);
int     jobs_count(void);

#endif
