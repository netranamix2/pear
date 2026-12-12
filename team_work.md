# Team work plan: job runner (SOC 3010 Term Project)

Source: `documents/` (Details 1 v1.0, Details 2 v1.0, `journal.h`).

**Hard deadline: Friday 18 December 2026, 23:59** (eClass upload: repo URL + ZIP of the same commit + report.pdf). There are no late uploads.
Fair: online, 21 to 25 December, 10-minute slot. **Every member must be in the call with their camera on. A member who is absent gets zero.**

---

## 1. What we are building (short version)

Three C programs, built by `make` in the repo root, run on Ubuntu:

| Program | Command | Job |
|---|---|---|
| `server` | `./server <port>` | Accepts clients and workers over TCP, keeps the job table and queue, picks the next job (policy), journals every change to `jobs.log` |
| `worker` | `./worker <host> <port> [K]` | Connects to the server and runs up to K jobs with `/bin/sh -c`, captures output, enforces the timeout, and reports the exit status |
| `client` | `./client <host> <port> <verb> ...` | Sends one request (`submit`, `status`, `cancel`, `fetch`), prints one answer, exits |

Job states: `QUEUED`, `RUNNING`, `DONE <code>`, `KILLED TIMEOUT`, `KILLED SIGNAL <n>`, `CANCELLED`.
Job ids: `T<team>-1`, `T<team>-2`, ...

**Rules that can zero the whole project or one person:**
- The demo must use **two machines** (2 laptops, or 2 VMs). Server and worker on the same machine means **0 for everyone**.
- If you can't explain or change your own component live, you get **0 for yourself**.
- Every member is in the call with their camera on.

---

## 2. Owners

The documents require six components (one per member) plus a team leader role. The leader still owns a component.

| Component | Owner | Why this person |
|---|---|---|
| **Protocol and client** (+ server networking skeleton) | **Sirojiddin** | Critical path: everyone depends on the protocol on day 1 |
| **Scheduler and policy** | **Akmal** (team leader) | The policy choice and its trace are the hardest questions at the fair |
| **Worker and limits** | **Kirill** | Hardest OS code: fork/exec, process groups, timeout kill, reaping, SIGTERM |
| **Durability and recovery** (job table, cancel, journal) | **Humoyun** | The Part 2 requirement and its row 13 live here |
| **Operations and report** | **Diyora** | Makefile, repo, README, report.pdf |
| **Testing and load** | **Fara** | Scripts for rows 1 to 13, zombie and fd checks, 8-client load |

> Team leader: **Akmal** (proposed). The leader coordinates, merges branches, and keeps the report moving. If the team picks someone else, change it here **and** in README.md.
> Diyora and Fara own the components with the least C-level OS code, but they **will still be questioned** on them. Section 5 says how they get ready.

---

## 3. Shared design decisions (agree on these first, before Dec 13 evening)

1. **Server model:** a threaded server (one thread per connection, client or worker) with **one mutex** around the job table. This covers "8 clients at once" and "a silent `nc` doesn't block others" (rows 7 and 8).
2. **One table, one state-change function** (Details 1 §7):
   `int job_set_state(job_t *j, state, int code);`. This is the **only** place that changes a state. It first does `journal_append`, then changes memory. Nobody writes `job->state = ...` anywhere else.
3. **Journal lines** (Details 2 suggestion):
   `SUBMIT T12-7 10 0 sort big.txt` (id, timeout, priority, cmd) and `STATE T12-7 DONE 0`.
4. **Job output** is stored on the server in `out/<id>`, written **before** the job is journalled as finished.
5. **Worker runs a job through one function** `run_job()`. The child calls `setpgid(0,0)` and then `execl("/bin/sh","sh","-c",cmd,NULL)`. Kills always use `kill(-pgid, sig)`.
6. **Policy:** start with FIFO, then switch to **priority with aging** (priority 0 to 9, default 0, and a job gains +1 per N seconds waited). Akmal makes the final call.
7. **File layout:**
   ```
   Makefile  README.md  team_work.md  report.pdf  .gitignore
   src/server.c src/worker.c src/client.c
   src/protocol.h  src/jobs.c/.h  src/sched.c/.h  src/net.h  src/journal.h (unchanged!)
   tests/
   ```
   Do **not** create folders named `server`, `worker` or `client`.

---

## 4. Tasks per person

### Sirojiddin: Protocol and client
- [ ] **Day 1:** write `docs/protocol.md`, one page listing every message: name, fields, who sends it, and the reply. Include the client↔server messages (`SUBMIT`, `STATUS`, `CANCEL`, `FETCH`) and the worker↔server messages (`HELLO K`, `RUN id timeout cmd`, `CANCEL id`, `REPORT id state code len` + output, `BYE`). One line per message, ending in `\n`. `fetch` and the worker's output need a **length prefix**.
- [ ] `src/protocol.h`: message helpers and `read_line()` in a loop (one write is not one read).
- [ ] `src/client.c`: the exact output and exit codes from Details 1 §5.3:
  - `submit` prints the id (exit 0); `status` prints the state line (exit 0); `cancel` exits 0 or 1; `fetch` prints raw bytes (exit 0), or `NOT FINISHED` on stderr (exit 1); an unknown id prints `T12-99 UNKNOWN` (exit 2)
  - If the client can't connect, print `client: cannot connect to <host>:<port>` to stderr and exit **3**
- [ ] Server skeleton: `listen` on all interfaces, print `server: listening on port <port>`, a thread per connection, and one line per event.
- [ ] Handle the server side of a client that disconnects in the middle of a request (fair question: "where does your read loop handle that?").

### Akmal: Scheduler and policy (+ team leader)
- [ ] Job queue and `sched_next()`: returns the next QUEUED job when a worker has a free slot.
- [ ] Track free slots per worker (from its `HELLO K`) and dispatch whenever a slot is free or a job arrives.
- [ ] FIFO first, then **priority with aging**. Document the aging rule and what stops starvation.
- [ ] Add a **trace** (log lines with timestamps showing the pick order) from a real run for report section 3.
- [ ] Be ready for the fair question "switch to priority now, what starves, and what stops it?" (a compile-time or command-line switch helps).
- [ ] Leader: hold a short daily sync, review and merge PRs into `main`, and make sure the README owners match the report.

### Kirill: Worker and limits
- [ ] `src/worker.c`: connect, print `worker: connected to <host>:<port>, K=<K>`, then send `HELLO K`.
- [ ] `run_job()`: `fork`, `setpgid`, stdout+stderr go to a pipe, and `exec /bin/sh -c`. Close unused pipe ends.
- [ ] Timeout: when it fires, call `kill(-pgid, SIGKILL)` and record the reason as TIMEOUT. Row 4: `pgrep -xf "sleep 100"` must find nothing.
- [ ] Record **why** each job was killed: timeout gives `KILLED TIMEOUT`, cancel gives `CANCELLED`, anything else gives `KILLED SIGNAL n`.
- [ ] Honest exit status: `WIFEXITED`/`WEXITSTATUS` for `DONE n`, and `WIFSIGNALED` for the signal case.
- [ ] Run K jobs at once. Use a SIGCHLD reaper or `waitpid(-1,…,WNOHANG)` so there are **no zombies** (row 10).
- [ ] SIGTERM: kill all running jobs, reap them, report them as `KILLED SIGNAL 9` (best effort), and exit within 2 s even if the server is gone (row 12).

### Humoyun: Durability and recovery
- [ ] `src/jobs.c`: the job table, id generator (`T<team>-n`), and **`job_set_state()`**, the only function that changes state.
- [ ] Cancel: a QUEUED job becomes CANCELLED right away. For a RUNNING job, tell its worker, which kills the process group (row 5). A finished job gives `ALREADY FINISHED` (exit 1).
- [ ] Handle a worker that says goodbye or disconnects: its RUNNING jobs go back to QUEUED.
- [ ] **Part 2 journal:** copy `journal.h` unchanged and call `journal_append` **before** answering or changing anything, while holding the table mutex.
- [ ] `apply(line)`: replays one line into the table and **never** writes to the journal. It skips unknown lines.
- [ ] On startup: replay `jobs.log`. RUNNING jobs become QUEUED. New ids continue after the highest old id. Output stays in `out/<id>`.
- [ ] Pass row 13 (`kill -9` the server mid-job, restart it, lose nothing).
- [ ] Be ready to explain `fsync`, a `kill -9` versus a power cut, and one command that must not run twice (for example `echo x >> file` or a bank transfer).

### Diyora: Operations and report
- [ ] **Today:** README.md has the team number, leader and owners (this commit). Fill in the team number.
- [ ] `Makefile`: `all`/`server`/`worker`/`client`/`clean`, using `-Wall -pthread`, **no `-std=c99`**. It must build from a fresh clone on Ubuntu 22.04/24.04.
- [ ] `.gitignore`: `jobs.log`, `out/`, and the binaries.
- [ ] Set up the **two-machine environment** (2 VMs with bridged networking, or 2 laptops) and write the steps in `docs/setup.md`. Show that `ip a` works and that the worker is started with the server's IP.
- [ ] `report.pdf`, **4 pages max**, with exactly these 6 headings: 1 Design in one diagram, 2 The protocol, 3 The policy and a trace, 4 Part 2: the journal, 5 One real failure (with real log lines), 6 Who owns what (must match README). Collect each section from its owner by Dec 17.
- [ ] Final upload: tag the commit, make a ZIP of the same commit, upload with report.pdf, and check `git log -1`.

### Fara: Testing and load
- [ ] `tests/check.sh`: runs **rows 1 to 13** unattended on 127.0.0.1 port 5000 and prints PASS or FAIL per row. Use the commands exactly as written in the documents.
- [ ] `tests/load.sh`: starts 8 clients in the same second (row 7), and runs the silent `nc` test (row 8).
- [ ] Zombie check: `ps -o pid,ppid,stat,comm --ppid <worker pid>` must show no `Z` (row 10).
- [ ] FD leak check: `ls /proc/<pid>/fd | wc -l` before and after 100 `echo hi` jobs, for the server and the worker (row 11).
- [ ] Run `check.sh` on every merge to `main` and post results in the group chat. Report failures to the component owner.
- [ ] Be ready for the fair question "run the test that proves no descriptor leaks. Which check would have caught last week's bug?" Keep a short log of the bugs the tests found (this also feeds report section 5).

---

## 5. How Diyora and Fara get ready for the fair

Owners are questioned on their own component. Pair up with someone who knows the class well:
- **Diyora ↔ Humoyun:** walk through the whole server flow and the journal together, since the report diagram needs it.
- **Fara ↔ Kirill:** walk through the worker together. Fara's zombie and fd tests target Kirill's code.

Each of you should be able to change one line of your own file live (for example, add a Makefile target, or add a test row).

---

## 6. Timeline (6 days)

| Date | Goal |
|---|---|
| **Sat Dec 12** | This plan and README pushed. Sirojiddin drafts the protocol and everyone reviews it tonight. Diyora sets up the Makefile and VMs. |
| **Sun Dec 13** | Protocol frozen. Server skeleton accepts `submit` and returns an id. Worker connects and runs one job. jobs.c exists. Fara has the row 1 to 3 scripts. |
| **Mon Dec 14** | Vertical slice: submit → run on the worker → status → fetch (rows 1 to 3). **Book the fair slot (14 to 18 Dec).** |
| **Tue Dec 15** | Timeout, cancel, K slots, the policy, 8 clients, the reaper and SIGTERM (rows 4 to 12). |
| **Wed Dec 16** | Journal and recovery (row 13). First run on **two machines**. All 13 rows pass. |
| **Thu Dec 17** | Bug fixing only. Policy trace and failure logs collected. Report draft done. |
| **Fri Dec 18** | Final check from a fresh clone. Report finalized. **Upload before 23:59.** |

## 7. Git workflow
- `main` must always build. Each person works on a branch (`proto`, `sched`, `worker`, `jobs`, `ops`, `tests`) and opens a PR. Akmal merges.
- Commit small and often. The git history is evidence of who did what and when.
- Never commit `jobs.log`, `out/`, or the binaries.
