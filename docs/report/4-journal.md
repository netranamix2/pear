# 4. Part 2: the journal

**Line format.** We use two kinds of line, as Details 2 suggests:

```
SUBMIT <id> <timeout> <priority> <cmd>      for example  SUBMIT T5-2 20 0 sleep 4
STATE <id> <state>                          for example  STATE T5-2 RUNNING
<state> is QUEUED, RUNNING, DONE <code>, KILLED TIMEOUT, KILLED SIGNAL <n> or CANCELLED
```

`job_set_state()` in `jobs.c` is the only function that changes a state. It calls `journal_append()` while holding the table mutex, and changes memory only if that call returns 0. Only after that does the server answer the client or send `RUN` to a worker. `journal_append()` calls `fsync`, so the line survives a power cut too, not only `kill -9`. For a finished job, the output is first written to `out/<id>.tmp`, synced with `fsync` and renamed to `out/<id>`, and only then is the final `STATE` line written.

**What the server does at restart, in order** (`jobs_init()`):

1. It creates `out/` if it is missing.
2. It reads `jobs.log` from the top and calls `apply()` on every line. `apply()` only changes the table and never writes to the journal. A line it does not understand is skipped, and `journal_next()` drops a torn last line.
3. It opens `jobs.log` for appending. `journal_open()` cuts off a torn last line, so the next line is not glued onto it.
4. Every job still `RUNNING` becomes `QUEUED` in memory, and every `QUEUED` job goes back into the scheduler, oldest first. New ids continue after the highest id in the log.
5. Only then does it listen on the port.

**Row 13, for real.** This is `jobs.log` at the moment of `kill -9`:

```
SUBMIT T5-1 10 0 echo a
STATE T5-1 RUNNING
STATE T5-1 DONE 0
SUBMIT T5-2 20 0 sleep 4
STATE T5-2 RUNNING
SUBMIT T5-3 10 0 echo c
```

And this is the server after it was started again:

```
server: recovered 3 jobs from jobs.log (2 queued, 1 were RUNNING)
server: listening on port 5000
server: worker 1 connected from 127.0.0.1, K=1
15:55:13 sched: pick T5-2 policy=priority prio=0 timeout=20 waited=1s eff=0 left=1
server: job T5-2 finished: DONE 0
15:55:17 sched: pick T5-3 policy=priority prio=0 timeout=10 waited=5s eff=1 left=0
server: job T5-3 finished: DONE 0
server: job T5-4 accepted (timeout 10, priority 0): echo d
```

T5-1 kept `DONE 0` and its output. T5-2, which was `RUNNING`, ran again from the start. T5-3 had waited in the queue. The next id is T5-4. After the restart the journal has a second `STATE T5-2 RUNNING` line, which is harmless because replay only keeps the last state.

**A command that must not run twice.** `echo x >> counter.txt`. If the server dies after `STATE T5-2 RUNNING` but before the `REPORT`, it cannot know whether the job ran, so the restart runs it again and `counter.txt` gets two lines. The same holds for anything that is not idempotent, such as a bank transfer or sending an email. We chose to re-run (at least once) rather than lose a job (at most once).
