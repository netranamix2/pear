/* dispatch.c - give queued jobs to workers with free slots.
 * Owner: Akmal. See dispatch.h for when the server calls it.
 */
#include "dispatch.h"
#include "sched.h"

#include <stdio.h>

int dispatch(const dispatch_ops_t *ops)
{
    int sent = 0;
    void *worker, *job;

    while ((worker = sched_worker_free()) != NULL &&
           (job = sched_next()) != NULL) {

        /* 1. write first: if the journal fails, nothing changes */
        if (ops->mark_running(job, worker) != 0) {
            sched_unpick();
            fprintf(stderr, "dispatch: journal failed, job stays QUEUED\n");
            return -1;
        }

        /* 2. the job is RUNNING on this worker: it uses one slot */
        sched_worker_take(worker);

        /* 3. send RUN. If it fails, the worker is treated as gone
         *    (protocol.md section 5, step 2). The job is already RUNNING on
         *    it, so worker_lost() puts it back in the queue with the
         *    worker's other jobs. */
        if (ops->send_run(worker, job) != 0) {
            fprintf(stderr, "dispatch: RUN send failed, worker gone\n");
            sched_worker_remove(worker);
            ops->worker_lost(worker);
            continue;       /* try the next free worker */
        }
        sent++;
    }
    return sent;
}
