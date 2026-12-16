/* test_jobs.c - checks the job table, the journal and recovery (jobs.c).
 * Build and run from the repo root:
 *     gcc -Wall -pthread -Isrc -o tests/test_jobs tests/test_jobs.c src/jobs.c src/sched.c
 *     ./tests/test_jobs
 * It works in a temporary directory and removes it at the end.
 */
#include "jobs.h"
#include "journal.h"
#include "sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures, checks;

#define CHECK(cond, msg) do { checks++; if (!(cond)) { failures++; \
    printf("FAIL: %s (line %d)\n", msg, __LINE__); } } while (0)

static char dir[64], logp[96], outp[96];

static void start(void)            /* "start the server": fresh scheduler */
{
    while (sched_next() != NULL)
        ;
    sched_init(POLICY_FIFO, 5);
    CHECK(jobs_init(logp, outp, 5) == 0, "jobs_init");
}

static const char *state_of(const char *id)
{
    static char buf[48];
    job_t *j = jobs_find(id);
    if (!j)
        return "UNKNOWN";
    jobs_state_str(j, buf, sizeof buf);
    return buf;
}

static int log_has(const char *want)
{
    char line[JOURNAL_LINE];
    int r = journal_read_open(logp), found = 0;
    while (journal_next(r, line, sizeof line) == 1)
        if (strcmp(line, want) == 0)
            found = 1;
    journal_read_close(r);
    return found;
}

static void append_raw(const char *s)      /* write to the log behind jobs.c's back */
{
    FILE *f = fopen(logp, "a");
    fputs(s, f);
    fclose(f);
}

int main(void)
{
    int err = 0, w1, w2;
    void *wk = NULL;
    job_t *a, *b, *c;
    size_t len;
    char *out;

    snprintf(dir, sizeof dir, "/tmp/test_jobs_%d", (int)getpid());
    snprintf(logp, sizeof logp, "%s/jobs.log", dir);
    snprintf(outp, sizeof outp, "%s/out", dir);
    mkdir(dir, 0755);

    /* ---- ids and submit ---- */
    start();
    a = jobs_submit(10, 0, "echo hello", &err);
    b = jobs_submit(5, 3, "sleep 100", &err);
    CHECK(a && b, "submit works");
    CHECK(strcmp(a->id, "T5-1") == 0 && strcmp(b->id, "T5-2") == 0, "ids are T5-1, T5-2");
    CHECK(strcmp(state_of("T5-1"), "QUEUED") == 0, "new job is QUEUED");
    CHECK(sched_len() == 2, "both jobs are in the scheduler");
    CHECK(log_has("SUBMIT T5-1 10 0 echo hello"), "SUBMIT journalled with its cmd");
    CHECK(log_has("SUBMIT T5-2 5 3 sleep 100"), "second SUBMIT journalled");
    CHECK(jobs_valid_id("T5-9") && !jobs_valid_id("T6-1") && !jobs_valid_id("T5-0") &&
          !jobs_valid_id("T5-1 x") && !jobs_valid_id("T5-") && !jobs_valid_id("x"),
          "id validation");
    CHECK(jobs_find("T5-99") == NULL, "unknown id");

    /* ---- running, report ---- */
    sched_next(); sched_next();            /* like dispatch(): the scheduler hands them out */
    w1 = 1; w2 = 2;
    CHECK(jobs_mark_running(a, &w1) == 0, "mark_running");
    CHECK(strcmp(state_of("T5-1"), "RUNNING") == 0, "state RUNNING");
    CHECK(log_has("STATE T5-1 RUNNING"), "RUNNING journalled");
    CHECK(jobs_report("T5-1", &w2, "DONE", 0, "x", 1) == 0, "REPORT from another worker is ignored");
    CHECK(jobs_report("T5-99", &w1, "DONE", 0, "x", 1) == 0, "REPORT for unknown id is ignored");
    CHECK(jobs_report("T5-1", &w1, "BOGUS", 0, "x", 1) == -2, "bad result word");
    CHECK(jobs_report("T5-1", &w1, "DONE", 0, "hello\n", 6) == 1, "REPORT applied");
    CHECK(strcmp(state_of("T5-1"), "DONE 0") == 0, "state DONE 0");
    CHECK(log_has("STATE T5-1 DONE 0"), "DONE journalled");
    out = jobs_read_output(a, &len);
    CHECK(out && len == 6 && memcmp(out, "hello\n", 6) == 0, "output saved and read back");
    free(out);
    CHECK(jobs_report("T5-1", &w1, "DONE", 0, "x", 1) == 0, "second REPORT is ignored");
    CHECK(jobs_cancel("T5-1", &wk) == CANCEL_FINISHED, "cancel of a DONE job: FINISHED");
    CHECK(jobs_cancel("T5-77", &wk) == CANCEL_UNKNOWN, "cancel of unknown id");

    /* ---- cancel a QUEUED job ---- */
    c = jobs_submit(10, 0, "echo c", &err);
    CHECK(sched_len() == 1, "T5-3 is queued");
    CHECK(jobs_cancel("T5-3", &wk) == CANCEL_DONE_QUEUED, "cancel QUEUED");
    CHECK(strcmp(state_of("T5-3"), "CANCELLED") == 0, "state CANCELLED");
    CHECK(sched_len() == 0, "cancelled job left the queue");
    out = jobs_read_output(c, &len);
    CHECK(out && len == 0, "cancelled QUEUED job has empty output");
    free(out);

    /* ---- cancel a RUNNING job; its REPORT then keeps CANCELLED ---- */
    CHECK(jobs_mark_running(b, &w1) == 0, "T5-2 running on w1");
    CHECK(jobs_cancel("T5-2", &wk) == CANCEL_DONE_RUNNING && wk == &w1, "cancel RUNNING gives the worker");
    CHECK(strcmp(state_of("T5-2"), "CANCELLED") == 0, "CANCELLED at once");
    CHECK(jobs_report("T5-2", &w1, "CANCELLED", 0, "partial", 7) == 1, "REPORT frees the slot");
    CHECK(strcmp(state_of("T5-2"), "CANCELLED") == 0, "state stays CANCELLED");
    out = jobs_read_output(b, &len);
    CHECK(out && len == 7 && memcmp(out, "partial", 7) == 0, "output of a cancelled RUNNING job is kept");
    free(out);
    CHECK(jobs_report("T5-2", &w1, "KILLED", 0, "", 0) == -2, "KILLED is not a result word");

    /* ---- a late REPORT for a job cancelled while RUNNING, worker killed ---- */
    {
        job_t *d = jobs_submit(10, 0, "sleep 50", &err);
        CHECK(sched_len() == 1, "T5-4 queued");
        sched_next();                                   /* scheduler hands it out */
        CHECK(jobs_mark_running(d, &w2) == 0, "T5-4 running on w2");
        CHECK(jobs_cancel("T5-4", &wk) == CANCEL_DONE_RUNNING, "cancelled while running");
        CHECK(jobs_worker_lost(&w2) == 0, "worker lost: cancelled job is not requeued");
        CHECK(sched_len() == 0, "queue stays empty");
        CHECK(jobs_report("T5-4", &w2, "CANCELLED", 0, "", 0) == 0, "late REPORT is ignored");
    }

    /* ---- worker lost: RUNNING jobs go back to QUEUED ---- */
    {
        job_t *e = jobs_submit(10, 0, "job e", &err);     /* T5-5 */
        job_t *f = jobs_submit(10, 0, "job f", &err);     /* T5-6 */
        sched_next(); sched_next();
        jobs_mark_running(e, &w1);
        jobs_mark_running(f, &w1);
        CHECK(jobs_worker_lost(&w1) == 2, "two jobs requeued");
        CHECK(strcmp(state_of("T5-5"), "QUEUED") == 0 && strcmp(state_of("T5-6"), "QUEUED") == 0,
              "back to QUEUED");
        CHECK(sched_len() == 2, "both are in the scheduler again");
        CHECK(log_has("STATE T5-5 QUEUED"), "requeue journalled");
        CHECK(e->worker == NULL, "worker forgotten");
    }

    /* ---- journal failure: nothing changes ---- */
    {
        int fd = jobs_journal_fd(), before = jobs_count(), q = sched_len();
        job_t *g;
        close(fd);                                         /* break the journal */
        g = jobs_submit(10, 0, "never", &err);
        CHECK(g == NULL && err == JOBS_E_JOURNAL, "submit fails with ERR journal");
        CHECK(jobs_count() == before && sched_len() == q, "table and queue unchanged");
        CHECK(jobs_cancel("T5-5", &wk) == CANCEL_ERR_JOURNAL, "cancel fails with ERR journal");
        CHECK(strcmp(state_of("T5-5"), "QUEUED") == 0, "job keeps its old state");
        CHECK(jobs_mark_running(jobs_find("T5-5"), &w1) == -1, "mark_running fails");
    }
    jobs_shutdown();

    /* ---- recovery: "kill -9" = start again from the log ---- */
    /* log now: T5-1 DONE, T5-2 CANCELLED, T5-3 CANCELLED, T5-4 CANCELLED, T5-5 and T5-6 QUEUED.
     * Make T5-6 RUNNING as if the server died mid-job, add junk and a torn line. */
    append_raw("STATE T5-6 RUNNING\n");
    append_raw("HELLO nonsense\n");
    append_raw("STATE T5-99 DONE 0\n");        /* unknown id */
    append_raw("STATE T5-5 KILLED SIGNAL\n");  /* damaged */
    append_raw("STATE T5-4");                  /* torn: no newline */
    start();
    CHECK(jobs_count() == 6, "recovery: 6 jobs");
    CHECK(strcmp(state_of("T5-1"), "DONE 0") == 0, "recovery: DONE 0 kept");
    CHECK(strcmp(state_of("T5-2"), "CANCELLED") == 0, "recovery: CANCELLED kept");
    CHECK(strcmp(state_of("T5-4"), "CANCELLED") == 0, "recovery: torn line ignored");
    CHECK(strcmp(state_of("T5-5"), "QUEUED") == 0, "recovery: damaged line skipped");
    CHECK(strcmp(state_of("T5-6"), "QUEUED") == 0, "recovery: RUNNING became QUEUED");
    CHECK(sched_len() == 2, "recovery: the two QUEUED jobs are in the scheduler, oldest first");
    CHECK(strcmp(jobs_find("T5-1")->cmd, "echo hello") == 0, "recovery: cmd with spaces");
    out = jobs_read_output(jobs_find("T5-1"), &len);
    CHECK(out && len == 6 && memcmp(out, "hello\n", 6) == 0, "recovery: output still in out/");
    free(out);
    {
        job_t *n = jobs_submit(10, 0, "after restart", &err);
        CHECK(n && strcmp(n->id, "T5-7") == 0, "ids continue after the highest old id");
    }
    jobs_shutdown();

    /* ---- replaying twice gives the same table, and apply never writes ---- */
    {
        struct stat s1, s2;
        stat(logp, &s1);
        start();
        jobs_shutdown();
        start();
        stat(logp, &s2);
        CHECK(s1.st_size == s2.st_size, "replay does not write to the journal");
        CHECK(jobs_count() == 7, "second replay: same 7 jobs");
    }
    jobs_shutdown();

    /* ---- first start: no journal yet ---- */
    unlink(logp);
    start();
    CHECK(jobs_count() == 0, "no journal: empty table");
    {
        job_t *f = jobs_submit(1, 0, "x", &err);
        CHECK(f && strcmp(f->id, "T5-1") == 0, "first start: ids begin at T5-1");
    }
    jobs_shutdown();

    {   char cmd[160];
        snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
        if (system(cmd) != 0)
            printf("note: could not remove %s\n", dir);
    }
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
