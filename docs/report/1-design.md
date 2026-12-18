# 1. Design in one diagram

![Design: PC 1 runs the server, PC 2 runs the worker](design.svg)

- **Three programs, all in C.** `server` runs on PC 1. One or more `worker`s run on PC 2 and connect *to* the server, so the server needs no list of workers. `client` runs anywhere, opens one connection per command and exits.
- **Where the state lives.** The job table, the queue and the free-slot count of each worker are in the server's memory, behind one mutex. Every change is first written to `jobs.log`, in the directory the server was started from. Job output is stored on the server in `out/<id>`, written before the job is journalled as finished. The worker keeps nothing after it sends its `REPORT`.
- **Concurrency.** The server uses one thread per connection, so a client that says nothing blocks only its own thread. The worker is one process with one `poll()` loop: it watches the server socket (a `CANCEL` can arrive at any time), the output pipe of each running job, and a self-pipe that the signal handlers write to. The loop wakes up on its own when the nearest timeout is due.
