# 3. The policy and a trace that proves it

**Policy: priority with aging.** A job runs before every job with a lower effective priority, where effective priority = priority + 1 for every 5 seconds the job has waited, capped at 9, and a tie goes to the older job (smaller id number). So a priority-0 job that waits 45 seconds reaches 9 and then beats every newer job, which means no job waits forever.

The scheduler is `src/sched.c`, and `src/dispatch.c` hands the picked job to a worker with a free slot. FIFO and shortest job first (by timeout, with the same 45 s limit) are also there and can be switched on with `SCHED_POLICY=fifo|sjf` when the server starts. FIFO and SJF ignore the priority.

Every pick prints one line: the time, the job, its own priority, how long it waited, and the effective priority (`eff`) it won with.

## Trace 1: higher priority first

One worker with K=1. `sleep 3` takes the slot, then A (priority 0), B (9) and C (5) are submitted while it runs.

```
server: job T5-1 accepted (timeout 10, priority 0): sleep 3
server: job T5-2 accepted (timeout 10, priority 0): echo A
server: job T5-3 accepted (timeout 10, priority 9): echo B
server: job T5-4 accepted (timeout 10, priority 5): echo C
08:42:31 sched: pick T5-1 policy=priority prio=0 timeout=10 waited=0s eff=0 left=0
08:42:34 sched: pick T5-3 policy=priority prio=9 timeout=10 waited=3s eff=9 left=2
08:42:34 sched: pick T5-4 policy=priority prio=5 timeout=10 waited=3s eff=5 left=1
08:42:34 sched: pick T5-2 policy=priority prio=0 timeout=10 waited=3s eff=0 left=0
```

When the slot frees at 08:42:34, B (9) goes first, then C (5), then A (0), even though A was submitted first.

## Trace 2: aging stops starvation

Same setup, default aging of 5 s. `sleep 46` holds the only slot. A priority-0 job (T5-2) and a priority-9 job (T5-3) wait the whole time, and 30 s later another priority-9 job (T5-4) arrives.

```
server: job T5-1 accepted (timeout 60, priority 0): sleep 46
server: job T5-2 accepted (timeout 10, priority 0): echo old-low
server: job T5-3 accepted (timeout 10, priority 9): echo early-high
server: job T5-4 accepted (timeout 10, priority 9): echo new-high
08:42:44 sched: pick T5-1 policy=priority prio=0 timeout=60 waited=0s eff=0 left=0
08:43:30 sched: pick T5-2 policy=priority prio=0 timeout=10 waited=46s eff=9 left=2
08:43:30 sched: pick T5-3 policy=priority prio=9 timeout=10 waited=46s eff=9 left=1
08:43:30 sched: pick T5-4 policy=priority prio=9 timeout=10 waited=16s eff=9 left=0
```

After 46 s of waiting the priority-0 job has `eff=9`. It ties with both priority-9 jobs and wins because it is older, so it runs before the newer priority-9 job T5-4. Without aging it would have waited behind every priority-9 job that kept arriving.

**What starves without aging:** low-priority jobs, as long as higher ones keep coming. **What stops it:** the +1 per 5 s, which gives every job priority 9 after at most 45 s of waiting. One limit we know about: a job that goes back to the queue (its worker died, or the server restarted) starts aging from zero again. It keeps its old id number, so it still wins ties against newer jobs.
