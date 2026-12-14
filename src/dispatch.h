/* dispatch.h - give queued jobs to workers with free slots.
 * Owner: Akmal (Scheduler and policy).
 *
 * dispatch() is the one place that sends jobs to workers. The server calls
 * it, with the job table mutex held, after every event that can free a slot
 * or add a job:
 *     a SUBMIT was accepted, a worker sent HELLO, a worker sent REPORT,
 *     a job went back to QUEUED, a worker disappeared (its jobs requeued).
 *
 * dispatch() knows nothing about the job table or the sockets: the server
 * gives it three functions that do those parts (dispatch_ops_t). This keeps
 * the order of protocol.md section 3 in one place:
 *     pick job -> journal RUNNING -> take a slot -> send RUN
 *     send fails -> worker treated as gone, its jobs (this one too) requeued
 */
#ifndef DISPATCH_H
#define DISPATCH_H

typedef struct {
    /* Journal "STATE <id> RUNNING", then mark the job RUNNING on this
     * worker in the table. Returns 0, or -1 if the journal failed (then
     * nothing may have changed). Owner: job table (jobs.c). */
    int (*mark_running)(void *job, void *worker);

    /* Send "RUN <id> <timeout> <cmd>" to the worker and print the server's
     * "job sent" event line. Returns 0, or -1 if the send failed.
     * Owner: protocol / server. */
    int (*send_run)(void *worker, void *job);

    /* The worker is gone: close its connection, and for every job still
     * RUNNING on it: journal "STATE <id> QUEUED", mark it QUEUED and call
     * sched_add(). dispatch() has already called sched_worker_remove().
     * The same function serves a worker that disconnects or says BYE.
     * Owner: server + jobs.c. */
    void (*worker_lost)(void *worker);
} dispatch_ops_t;

/* Send as many queued jobs as there are free slots, in the order the
 * policy picks them. Caller holds the job table mutex.
 * Returns the number of jobs sent, or -1 if the journal failed (the picked
 * job is back in the queue unchanged; the caller may retry later). */
int dispatch(const dispatch_ops_t *ops);

#endif
