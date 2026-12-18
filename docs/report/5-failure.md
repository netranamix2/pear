# 5. One real failure

**What went wrong.** The server's event lines did not match what was really happening. Every worker produced two lines: a `client connected` line, and then the real `worker 1 connected` line. A connection that sent nothing (row 8) was also logged as a client. This is the server log from a run with one worker, one `submit`, and one silent connection, on commit `74fb687`:

```
server: listening on port 5096
server: client connected from 127.0.0.1          <- this is the worker, not a client
server: worker 1 connected from 127.0.0.1, K=2
server: client connected from 127.0.0.1
server: job T5-1 accepted (timeout 10, priority 0): echo hello
17:15:15 sched: pick T5-1 policy=priority prio=0 timeout=10 waited=0s eff=0 left=0
server: job T5-1 sent to worker 1
server: job T5-1 finished: DONE 0
server: client connected from 127.0.0.1          <- the silent connection
server: worker 1 says BYE
```

**How we found the cause.** While reading the server log of an end-to-end run, we counted the `client connected` lines against the clients we had actually run, and there was always one too many per worker. The line is printed in `main()` right after `accept()`. At that moment the server has not read anything yet, so it cannot know who is calling. Only the first line decides that: `HELLO` means a worker, and anything else is a client (protocol.md section 1). The log was guessing before it knew.

**What we changed.** The `printf` moved from `main()` into `serve()`, after the first line has been read (commit `932806e`). A worker now prints only `worker N connected`, and a client prints `client connected` before its request is handled. The same run after the change:

```
server: listening on port 5096
server: worker 1 connected from 127.0.0.1, K=2
server: client connected from 127.0.0.1
server: job T5-1 accepted (timeout 10, priority 0): echo hello
17:15:17 sched: pick T5-1 policy=priority prio=0 timeout=10 waited=0s eff=0 left=0
server: job T5-1 sent to worker 1
server: job T5-1 finished: DONE 0
server: worker 1 says BYE
```

**What it cost.** A connection that never sends a whole line is not logged at all now. That is a choice: it never became a client or a worker, and nothing changed in the job table because of it.

**What we learned.** A log line describes the program's state at the moment it is printed. We print an event only after the code has the fact it describes.
