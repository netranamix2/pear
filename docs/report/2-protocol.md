# 2. The protocol

TCP, one text line per message ending in `\n`, at most 4096 bytes, fields separated by one space. The command is always the last field and runs to the end of the line. The first line on a connection tells the server who is calling: `HELLO` means a worker, anything else is a client.

| Message | From → to | Answer |
|---|---|---|
| `SUBMIT <timeout> <priority> <cmd>` | client → server | `OK <id>` (only after the job is in `jobs.log`) or `ERR <reason>` |
| `STATUS <id>` | client → server | `STATE <id> <state>` or `UNKNOWN <id>` |
| `CANCEL <id>` | client → server | `CANCELLED <id>`, `FINISHED <id>`, `UNKNOWN <id>` or `ERR <reason>` |
| `FETCH <id>` | client → server | `OUTPUT <len>` + `len` raw bytes, `NOTFINISHED <id>` or `UNKNOWN <id>` |
| `HELLO <K>` | worker → server | none; the server records K free slots |
| `RUN <id> <timeout> <cmd>` | server → worker | a `REPORT` when the job ends |
| `CANCEL <id>` | server → worker | none; the job's `REPORT` then says `CANCELLED` |
| `REPORT <id> <result> <code> <len>` + `len` bytes | worker → server | none; result is `DONE`, `TIMEOUT`, `SIGNAL` or `CANCELLED` |
| `BYE` | worker → server | none; the worker's `RUNNING` jobs go back to `QUEUED` |

**How the answer to `fetch` ends.** It ends with a length prefix, not an end marker: the server sends `OUTPUT <len>\n`, then exactly `len` bytes, then closes the connection. The client reads the line, then reads until it has `len` bytes, and writes them to stdout unchanged. Output can contain any bytes and need not end in `\n`, so an end marker could not be told apart from the output itself. A worker's `REPORT` carries the output the same way. The output limit is 64 KiB per job: the worker keeps reading the pipe past that, so the job never blocks, but throws the extra bytes away.

**Our choices beyond the contract.** One connection carries one request and one answer. An id the server never issued always gets `UNKNOWN`, whatever it looks like (row 9). A client that dies in the middle of a `SUBMIT` line never creates a job: `proto_read_line()` drops a line that has no `\n` yet. A worker socket has a 1 s send timeout, so a worker that stops reading cannot freeze the server while it holds the table mutex. A job cancelled while `RUNNING` is `CANCELLED` at once. A `fetch` before the worker's `REPORT` arrives returns `OUTPUT 0`, and a later one returns what the job printed before it was killed.
