# Protocol

The wire format between `client`, `server` and `worker`. Owner: Sirojiddin.
Version 1, 13 December 2026. A change to a message needs the agreement of the owners whose code sends or reads it.

## 1. Basics

- TCP. The client connects to the server. The worker also connects to the server. The server never connects out.
- A message is one text line ending in `\n`. Fields are separated by one space. There is no `\r`.
- A line is at most **4096 bytes**, including the `\n`.
- Two messages carry raw bytes after the line: `OUTPUT` and `REPORT`. The line gives the length, then exactly that many bytes follow. There is no end marker and no extra `\n`.
- `<cmd>` is always the **last** field and runs to the end of the line. Spaces and quotes are kept as they are. It may not contain `\n` and is at most **4000 bytes**.
- The first line on a connection says who is calling: `HELLO` means a worker; `SUBMIT`, `STATUS`, `CANCEL` or `FETCH` means a client.

| Field | Meaning |
|---|---|
| `<id>` | `T<team>-<n>`, for example `T5-7` (our team is 5). At most 31 bytes. `n` starts at 1 and is never reused, even after a restart. |
| `<timeout>` | Whole seconds, 1 to 86400 (one day) |
| `<priority>` | 0 to 9. 9 is the highest. The default is 0. |
| `<K>` | Jobs a worker can run at once, 1 to 64 |
| `<len>` | Number of raw bytes that follow, 0 to 65536 (see the output limit in section 5) |
| `<code>` | Exit code 0 to 255, signal number, or 0 when unused |
| `<state>` | `QUEUED`, `RUNNING`, `DONE <code>`, `KILLED TIMEOUT`, `KILLED SIGNAL <n>` or `CANCELLED` |

## 2. All messages

| Message | From → to | Answer |
|---|---|---|
| `SUBMIT <timeout> <priority> <cmd>` | client → server | `OK <id>` or `ERR <reason>` |
| `STATUS <id>` | client → server | `STATE <id> <state>` or `UNKNOWN <id>` |
| `CANCEL <id>` | client → server | `CANCELLED <id>`, `FINISHED <id>`, `UNKNOWN <id>` or `ERR <reason>` |
| `FETCH <id>` | client → server | `OUTPUT <len>` + bytes, `NOTFINISHED <id>` or `UNKNOWN <id>` |
| `HELLO <K>` | worker → server | none |
| `RUN <id> <timeout> <cmd>` | server → worker | a `REPORT`, when the job ends |
| `CANCEL <id>` | server → worker | none; the job's `REPORT` then has result `CANCELLED` |
| `REPORT <id> <result> <code> <len>` + bytes | worker → server | none |
| `BYE` | worker → server | none |

Any message may also be answered with `ERR <reason>` and a closed connection (section 6).

## 3. Write first, then answer

Every change to a job is written to `jobs.log` **before** anything else happens. The server holds the job table mutex, calls `journal_append`, and only when it returns 0 does it change the table, then answer the client or send to the worker. Holding the mutex keeps the order of lines in the file the same as the order of the changes. This is the line the owner of durability and recovery shows at the fair.

| Change | Written to the journal first | Then |
|---|---|---|
| Submit | `SUBMIT <id> <timeout> <priority> <cmd>` | add to the table and the queue, send `OK <id>` |
| Dispatch | `STATE <id> RUNNING` | send `RUN` to the worker |
| Cancel | `STATE <id> CANCELLED` | send `CANCELLED <id>` to the client, and `CANCEL <id>` to the worker if the job was running |
| `REPORT` received | first the output to `out/<id>`, then `STATE <id> <final state>` | free the worker's slot |
| Back to the queue | `STATE <id> QUEUED` | add to the queue again |

If `journal_append` fails, nothing changes: the job keeps its old state, and a client gets `ERR journal`. The exact line format belongs to the job table (`jobs.c`); the lines above are the format suggested in Details 2.

## 4. Client and server

One connection carries **one request and one answer**. The server then closes it.

### What the client prints

| Verb | Server answer | Client prints | Stream | Exit |
|---|---|---|---|---|
| submit | `OK T5-7` | `T5-7` | stdout | 0 |
| status | `STATE T5-7 DONE 0` | `T5-7 DONE 0` | stdout | 0 |
| cancel | `CANCELLED T5-7` | `T5-7 CANCELLED` | stdout | 0 |
| cancel | `FINISHED T5-7` | `T5-7 ALREADY FINISHED` | stdout | 1 |
| fetch | `OUTPUT 6` + bytes | the bytes only, nothing added | stdout | 0 |
| fetch | `NOTFINISHED T5-7` | `T5-7 NOT FINISHED` | stderr | 1 |
| status, cancel, fetch | `UNKNOWN T5-99` | `T5-99 UNKNOWN` | stdout | 2 |
| any | cannot connect | `client: cannot connect to <host>:<port>` | stderr | 3 |
| any | connection lost before the full answer | `client: connection lost` | stderr | 4 |
| any | `ERR <reason>` | `client: <reason>` | stderr | 4 |
| any | wrong arguments (nothing is sent) | a usage line | stderr | 4 |

Every row down to "cannot connect" is fixed by Details 1 §5.3; the grading script compares the first line of stdout and the exit code. The last three rows are our own choice. They use exit 4 so that 3 always means "cannot connect".

### Command line to message

| Command | Sends |
|---|---|
| `submit "<command>" <timeout> [priority]` | `SUBMIT <timeout> <priority or 0> <command>` |
| `status <id>` | `STATUS <id>` |
| `cancel <id>` | `CANCEL <id>` |
| `fetch <id>` | `FETCH <id>` |

The client checks the timeout, the priority and the command length before sending. An `<id>` containing a space or newline, or longer than 31 bytes, is not sent: the client prints `<id> UNKNOWN` and exits 2.

### Server rules

- `OK <id>` is sent only **after** the `SUBMIT` line is in `jobs.log` (section 3).
- `CANCEL` on a `QUEUED` job: it becomes `CANCELLED` and leaves the queue.
- `CANCEL` on a `RUNNING` job: the server marks it `CANCELLED`, sends `CANCEL <id>` to its worker and answers the client at once, without waiting for the worker.
- `CANCEL` on a `DONE`, `KILLED` or `CANCELLED` job: `FINISHED <id>`.
- `FETCH` works for `DONE`, `KILLED` and `CANCELLED` jobs. For `QUEUED` and `RUNNING` it answers `NOTFINISHED`.
- **How the answer to `FETCH` ends:** after exactly `<len>` bytes. The server then closes the connection. The client reads the `OUTPUT <len>` line, then reads until it has `<len>` bytes, and writes them to stdout unchanged.
- A job cancelled while `QUEUED` never ran: `FETCH` gets `OUTPUT 0`. A job cancelled while `RUNNING` gets its output from the worker's `REPORT`. A `FETCH` between the cancel and that `REPORT` gets `OUTPUT 0`, and a later `FETCH` gets what the job printed before it was killed. So one cancelled job can give two different answers. **This is deliberate:** row 5 expects `CANCELLED` straight after the cancel, so the state cannot wait for the worker. If the server restarts before the `REPORT` arrives, the output stays empty. The report states this in section 2.
- The server checks every field: a missing or extra field, or a timeout, priority or `K` out of range, gets `ERR bad request`.
- **An id is never an error.** Any id the server did not issue gets `UNKNOWN <id>`, whatever it looks like, including another team's number. Row 9 runs `status T12-99999` and expects `T12-99999 UNKNOWN` with exit 2.

## 5. Worker and server

One connection stays open for as long as the worker runs.

1. The worker connects and sends `HELLO <K>`. The server records `K` free slots.
2. While a slot is free and a job is queued, the server journals `STATE <id> RUNNING`, marks the job `RUNNING`, and then sends `RUN`. Each `RUN` uses one slot. If sending `RUN` fails, the job goes back to `QUEUED` (journaled), and the worker is treated as gone: the server closes its connection, removes its slots, and puts every other job still `RUNNING` on it back to `QUEUED`.
3. The worker runs the command with `/bin/sh -c`, with stdout and stderr in the same pipe.
4. When the job ends, the worker sends `REPORT`. The slot becomes free.

### REPORT results

| `<result>` | `<code>` | Job state on the server |
|---|---|---|
| `DONE` | exit code | `DONE <code>` |
| `TIMEOUT` | 0 | `KILLED TIMEOUT` |
| `SIGNAL` | signal number | `KILLED SIGNAL <code>` |
| `CANCELLED` | 0 | `CANCELLED` |

### Rules

- The server writes the output to `out/<id>` **first**, then journals the final state.
- A `REPORT` for a job that is already `CANCELLED` keeps the state. The server saves the output and frees the slot.
- A `REPORT` for a job that this worker was not given is read in full and ignored. It frees no slot.
- A worker that receives `CANCEL` for a job it no longer has ignores it.
- **Output limit: 65536 bytes (64 KiB).** Anything a job prints after that is cut off. Details 1 §4 allows this: `fetch` must return at least the first 64 KiB, and a team's own limit must be stated in the report. `fetch` returns the output byte for byte up to the limit. The worker keeps reading the pipe and throws the rest away, so the job does not block on a full pipe. The limit is one constant in `protocol.h`, so it can be raised (for example to 1 MiB) without changing any message.
- The worker must watch the socket while jobs run, so that `CANCEL` is handled at once.

### Endings

| Event | What happens |
|---|---|
| Worker gets SIGTERM | Kills its jobs, reaps them, sends `REPORT <id> SIGNAL 9 <len>` for each, sends `BYE`, exits within 2 s. Sending is best effort. |
| Server gets `BYE` | Removes the worker. |
| Worker connection closes (with or without `BYE`) | Every job still `RUNNING` on it goes back to `QUEUED`. The worker's slots are removed. |
| Server connection closes (worker side) | The worker kills its jobs, reaps them and exits. It does not reconnect. |
| Server gets SIGTERM | Closes its listening socket and exits within 2 s. Jobs still `RUNNING` become `QUEUED` at the next start. |

## 6. Errors and broken connections

| Case | Server does |
|---|---|
| Client closes before sending `\n` | Drops the partial line. No job is created. |
| Client closes after a full `SUBMIT` but before reading `OK` | The job stays accepted and runs. |
| Client connects and sends nothing | Only that connection's thread waits. Others are served. |
| Line over 4096 bytes | Sends `ERR line too long` and closes. |
| Unknown or malformed message | Sends `ERR bad request` and closes. For a worker, this means its `RUNNING` jobs go back to `QUEUED`. |
| `jobs.log` cannot be written | Sends `ERR journal` and changes nothing. |
| Sending `RUN` to a worker fails | The job goes back to `QUEUED`, and the worker is treated as gone (section 5). |
| Connection closes in the middle of `REPORT` bytes | Drops the partial output and treats the worker as gone. |
| `REPORT` with `<len>` over 65536 | Treats it as malformed: closes the connection, and the worker is gone. |

`ERR` reasons are: `bad request`, `line too long`, `journal`, `no memory`.

## 7. Reading and writing safely

These rules apply to all three programs.

- One `write` is not one `read`. Read in a loop until `\n`, or until `<len>` bytes have arrived.
- Use one buffered reader per connection. Bytes read past the `\n` are the start of the payload or of the next message.
- Write in a loop until every byte is sent.
- Ignore `SIGPIPE`, so writing to a closed connection returns an error and does not kill the program.
- Each worker connection has its own write mutex, because a client thread (a cancel) and `dispatch()` (a `RUN`) can both write to it. **Lock order:** always take the job table mutex first, then the worker's write mutex, never the other way round. Two threads taking them in opposite orders can deadlock.
- The server sets `SO_SNDTIMEO` to 1 second on every worker socket. A send to a worker that has stopped reading then fails, instead of blocking forever while the job table mutex is held. A failed send means the worker is gone (section 5).
- The server sets `SO_REUSEADDR`, so it can restart on the same port at once.
- The course `net.h` is not used for reading or connecting. Its `read_line` returns half a line when the peer closes, which would create a job from a client that died mid-`SUBMIT`. It also cuts long lines silently, so `ERR line too long` could never be sent, and its connect exits with code 1 instead of 3. `protocol.h` has its own line reader, exact-length reader, write-all loop and connect.

## 8. Examples

`>` is sent to the server, `<` is sent by the server.

Submit, then fetch (two connections):

```
> SUBMIT 10 0 echo hello
< OK T5-1

> FETCH T5-1
< OUTPUT 6
< hello              (6 raw bytes: "hello\n", then the server closes)
```

A worker with one slot:

```
> HELLO 1
< RUN T5-1 10 echo hello
> REPORT T5-1 DONE 0 6
> hello              (6 raw bytes: "hello\n")
```

Cancel a running job (client connection, then what the worker sees):

```
client:  > CANCEL T5-2
         < CANCELLED T5-2
worker:  < CANCEL T5-2
         > REPORT T5-2 CANCELLED 0 0
```
