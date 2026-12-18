# 1. Design in one diagram

![Design: PC 1 runs the server, PC 2 runs the worker](design.svg)

- **Three programs, all in C.** `server` runs on PC 1. One or more `worker`s run on PC 2 and connect *to* the server, so the server needs no list of workers. `client` runs anywhere, opens one connection per command and exits.
- **Where the state lives.** The job table, the queue and the free-slot count of each worker are in the server's memory, behind one mutex. Every change is first written to `jobs.log`, in the directory the server was started from. Job output is stored on the server in `out/<id>`, written before the job is journalled as finished. The worker keeps nothing after it sends its `REPORT`.
- **Concurrency.** The server uses one thread per connection, so a client that says nothing blocks only its own thread. The worker is one process with one `poll()` loop: it watches the server socket (a `CANCEL` can arrive at any time), the output pipe of each running job, and a self-pipe that the signal handlers write to. The loop wakes up on its own when the nearest timeout is due.
- **Two machines, for real.** PC 1 (the server) is a laptop at `10.32.74.75`. PC 2 (the worker) is an Ubuntu VM, `u2410077-VirtualBox`, on a second laptop. The VM uses NAT, not bridged networking, and that is enough: PC 2 only connects out, so the server sees the second laptop's address, not the VM's `10.0.2.15`. `hostname` printed PC 2's name, so the job ran on PC 2:

```
PC 2$ ./worker 10.32.74.75 5000 2
worker: connected to 10.32.74.75:5000, K=2
worker: run T5-2 pid 4281, timeout 10 s: hostname; echo hello
worker: T5-2 DONE 0, 26 bytes
PC 1$ tail -3 jobs.log; cat out/T5-2
SUBMIT T5-2 10 0 hostname; echo hello
STATE T5-2 RUNNING
STATE T5-2 DONE 0
u2410077-VirtualBox
hello
```
