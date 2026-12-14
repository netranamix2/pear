/* test_dispatch.c - checks dispatch() with a fake job table and fake sockets.
 * Build and run from the repo root:
 *     gcc -Wall -Isrc -o tests/test_dispatch tests/test_dispatch.c src/dispatch.c src/sched.c
 *     ./tests/test_dispatch
 */
#include "dispatch.h"
#include "sched.h"

#include <stdio.h>
#include <string.h>

/* ---- a tiny fake job table ---- */
typedef struct {
    char  id[16];
    int   seq;
    int   running;      /* 1 = RUNNING */
    void *worker;       /* where it runs */
} fjob_t;

static fjob_t jobs[8];
static int journal_ok = 1;      /* make the journal fail on purpose */
static void *broken_worker;     /* send_run to it fails */
static int lost_calls;
static char sent_log[256];      /* "T0-1>A T0-2>B ..." */

static int w_a, w_b;            /* the two fake workers */
static const char *wname(void *w) { return w == &w_a ? "A" : "B"; }

static int fake_mark_running(void *job, void *worker)
{
    fjob_t *j = job;
    if (!journal_ok)
        return -1;
    j->running = 1;
    j->worker = worker;
    return 0;
}

static int fake_send_run(void *worker, void *job)
{
    char buf[32];
    if (worker == broken_worker)
        return -1;
    snprintf(buf, sizeof buf, "%s>%s ", ((fjob_t *)job)->id, wname(worker));
    strcat(sent_log, buf);
    return 0;
}

static void fake_worker_lost(void *worker)
{
    lost_calls++;
    for (int i = 0; i < 8; i++)
        if (jobs[i].running && jobs[i].worker == worker) {
            jobs[i].running = 0;
            jobs[i].worker = NULL;
            sched_add(&jobs[i], jobs[i].id, jobs[i].seq, 10, 0);
        }
}

static const dispatch_ops_t ops = {
    fake_mark_running, fake_send_run, fake_worker_lost
};

/* ---- checks ---- */
static int fails;
#define CHECK(cond, msg) do { \
    if (cond) printf("PASS  %s\n", msg); \
    else { printf("FAIL  %s\n", msg); fails++; } \
} while (0)

static void submit(int n)
{
    snprintf(jobs[n].id, sizeof jobs[n].id, "T0-%d", n);
    jobs[n].seq = n;
    sched_add(&jobs[n], jobs[n].id, n, 10, 0);
}

int main(void)
{
    int r;

    sched_init(POLICY_FIFO, 5);

    /* no workers: nothing is sent, jobs stay queued */
    submit(1); submit(2); submit(3);
    CHECK(dispatch(&ops) == 0 && sched_len() == 3, "no worker: nothing sent");

    /* worker A with K=1, worker B with K=1: two jobs go out, one waits */
    sched_worker_add(&w_a, 1);
    sched_worker_add(&w_b, 1);
    r = dispatch(&ops);
    CHECK(r == 2 && sched_len() == 1, "two free slots: two jobs sent");
    CHECK(strcmp(sent_log, "T0-1>A T0-2>B ") == 0, "fifo order across workers");

    /* no free slot: the third job waits */
    CHECK(dispatch(&ops) == 0 && sched_len() == 1, "all slots busy: job waits");

    /* A reports: slot freed, T0-3 goes to A */
    jobs[1].running = 0;
    sched_worker_release(&w_a);
    sent_log[0] = '\0';
    CHECK(dispatch(&ops) == 1 && strcmp(sent_log, "T0-3>A ") == 0,
          "report frees slot: waiting job sent");

    /* journal fails: the job stays QUEUED, nothing sent, no slot used */
    submit(4);
    sched_worker_release(&w_b);
    jobs[2].running = 0;
    journal_ok = 0;
    CHECK(dispatch(&ops) == -1 && sched_len() == 1 && !jobs[4].running &&
          sched_worker_slots(&w_b) == 1, "journal fails: job stays queued");
    journal_ok = 1;

    /* send to B fails: B is removed, T0-4 is requeued; A is full */
    broken_worker = &w_b;
    sent_log[0] = '\0';
    r = dispatch(&ops);
    CHECK(r == 0 && lost_calls == 1 && sched_worker_slots(&w_b) == -1 &&
          !jobs[4].running && sched_len() == 1,
          "send fails: worker gone, job back in the queue");

    /* A frees its slot: T0-4 finally runs on A */
    jobs[3].running = 0;
    sched_worker_release(&w_a);
    sent_log[0] = '\0';
    CHECK(dispatch(&ops) == 1 && strcmp(sent_log, "T0-4>A ") == 0,
          "requeued job runs on the next free worker");

    printf("%s\n", fails ? "SOME TESTS FAILED" : "ALL PASSED");
    return fails ? 1 : 0;
}
