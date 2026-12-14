/* test_sched.c - checks the scheduler without a server, using a fake clock.
 * Build and run from the repo root:
 *     gcc -Wall -Isrc -o tests/test_sched tests/test_sched.c src/sched.c
 *     ./tests/test_sched
 * The "sched: pick ..." lines on stderr are the policy trace.
 */
#include "sched.h"

#include <stdio.h>
#include <string.h>

static time_t fake_now;
static time_t fake_clock(void) { return fake_now; }

static int fails;

#define CHECK(cond, msg) do { \
    if (cond) printf("PASS  %s\n", msg); \
    else { printf("FAIL  %s\n", msg); fails++; } \
} while (0)

/* jobs are just their id strings here */
static char ids[16][16];
static void *job(int n) { return ids[n]; }

static void reset(int policy, int aging)
{
    while (sched_next())
        ;
    fake_now = 1000;
    sched_init(policy, aging);
}

static void add(int n, int timeout, int prio)
{
    sched_add(job(n), ids[n], n, timeout, prio);
}

int main(void)
{
    for (int i = 0; i < 16; i++)
        snprintf(ids[i], sizeof ids[i], "T0-%d", i);
    sched_set_clock(fake_clock);

    /* FIFO: submission order, priority ignored */
    reset(POLICY_FIFO, 5);
    add(1, 10, 0); add(2, 10, 9); add(3, 10, 5);
    CHECK(sched_next() == job(1) && sched_next() == job(2) &&
          sched_next() == job(3), "fifo: oldest first, priority ignored");

    /* priority: highest first, ties by submission */
    reset(POLICY_PRIORITY, 5);
    add(1, 10, 0); add(2, 10, 9); add(3, 10, 5); add(4, 10, 9);
    CHECK(sched_next() == job(2) && sched_next() == job(4) &&
          sched_next() == job(3) && sched_next() == job(1),
          "priority: 9 before 5 before 0, ties by age");

    /* aging: a priority-0 job waits 45 s (aging 5 s -> +9) and then
     * beats a brand-new priority-9 job */
    reset(POLICY_PRIORITY, 5);
    add(1, 10, 0);
    fake_now += 45;
    add(2, 10, 9);
    CHECK(sched_next() == job(1), "priority: aged 0 beats new 9 (no starvation)");
    sched_next();

    /* starvation without enough waiting: new 9 still wins */
    reset(POLICY_PRIORITY, 5);
    add(1, 10, 0);
    fake_now += 10;                       /* only +2 */
    add(2, 10, 9);
    CHECK(sched_next() == job(2), "priority: young 0 still waits behind 9");
    sched_next();

    /* SJF: smallest timeout first, aging lets a long job through */
    reset(POLICY_SJF, 5);
    add(1, 60, 0); add(2, 2, 0); add(3, 10, 0);
    CHECK(sched_next() == job(2) && sched_next() == job(3) &&
          sched_next() == job(1), "sjf: shortest timeout first");
    reset(POLICY_SJF, 1);
    add(1, 60, 0);
    fake_now += 60;
    add(2, 2, 0);
    CHECK(sched_next() == job(1), "sjf: aged long job beats new short job");
    sched_next();

    /* SJF limit: a one-day job that has waited 45 s (9 x aging 5) beats a
     * brand-new timeout-1 job; at 40 s it still waits */
    reset(POLICY_SJF, 5);
    add(1, 86400, 0);
    fake_now += 40;
    add(2, 1, 0);
    CHECK(sched_next() == job(2), "sjf limit: at 40 s the long job still waits");
    fake_now += 5;
    add(3, 1, 0);
    CHECK(sched_next() == job(1), "sjf limit: after 45 s it beats a new timeout 1 job");
    sched_next();

    /* cancel a queued job */
    reset(POLICY_FIFO, 5);
    add(1, 10, 0); add(2, 10, 0);
    CHECK(sched_remove(job(1)) == 0 && sched_remove(job(1)) == -1 &&
          sched_len() == 1 && sched_next() == job(2) && sched_next() == NULL,
          "remove: cancelled job never runs");

    /* worker slots */
    int wa, wb;
    sched_worker_add(&wa, 1);
    sched_worker_add(&wb, 2);
    CHECK(sched_worker_free() == &wb, "slots: worker with most free slots first");
    sched_worker_take(&wb);
    sched_worker_take(&wb);
    CHECK(sched_worker_free() == &wa, "slots: full worker skipped");
    sched_worker_take(&wa);
    CHECK(sched_worker_free() == NULL, "slots: no free slot -> NULL");
    sched_worker_release(&wb);
    CHECK(sched_worker_free() == &wb && sched_worker_slots(&wb) == 1,
          "slots: release frees a slot");
    sched_worker_remove(&wb);
    CHECK(sched_worker_free() == NULL && sched_worker_slots(&wb) == -1,
          "slots: removed worker is gone");

    printf("%s\n", fails ? "SOME TESTS FAILED" : "ALL PASSED");
    return fails ? 1 : 0;
}
