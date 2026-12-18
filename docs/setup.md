# Running on two machines

Owner: Diyora (Operations and report).

The server and the worker must run on two different machines. The same machine scores zero for everyone (Details 2 section 6).

| | PC 1: the server | PC 2: the worker |
|---|---|---|
| Runs | `./server 5000` | `./worker <PC 1 address> 5000 [K]` |
| Keeps | `jobs.log` and `out/` (in the folder the server was started from) | nothing |
| Client | `./client 127.0.0.1 5000 ...` works here | `./client <PC 1 address> 5000 ...` also works |
| Its address | needed: PC 2 connects to it | not needed: PC 2 connects out, PC 1 never connects to it |

Only PC 1 needs an open port (5000). PC 2 only makes an outgoing connection.

We use one of two options:

- **Option 1:** two laptops on the same Wi-Fi. Laptop A is PC 1, laptop B is PC 2.
- **Option 2:** one laptop with two Ubuntu virtual machines. VM 1 is PC 1, VM 2 is PC 2. Both VMs need **bridged** networking, so that each one gets its own address on the network.

**What we actually use (18 Dec test run):** option 1 with a VM. PC 1 is a laptop at `10.32.74.75` (`wlp4s0`). PC 2 is the VM `u2410077-VirtualBox` on a second laptop, with the default **NAT** networking. NAT is fine here, because PC 2 only connects out and PC 1 is a different laptop. The VM shows `10.0.2.15`, and PC 1's `worker 1 connected from ...` line shows the second laptop's address. Bridged networking is only needed when both PCs are VMs on the same laptop (option 2).

## 1. Both machines: get the code and build it

```
sudo apt install build-essential git
git clone https://github.com/netranamix2/pear.git
cd pear
make
ls server worker client
```

Check out and build the same commit on both machines (`git log -1` must show the same commit).

If `make` is missing (`make: command not found`), install `build-essential`. If you can't do that, build with gcc and the Makefile's flags:

```
gcc -Wall -pthread -o worker src/worker.c
gcc -Wall -pthread -o client src/client.c
gcc -Wall -pthread -o server src/server.c src/jobs.c src/sched.c src/dispatch.c
```

## 2. Option 2 only: bridged networking (VirtualBox)

For each of the two VMs, while it is powered off:

1. Settings → Network → Adapter 1.
2. Attached to: **Bridged Adapter**.
3. Name: the laptop's Wi-Fi card (on Linux usually `wlan0` or `wlp...`, on Windows "Wi-Fi").
4. Advanced → MAC Address: press the refresh button on **VM 2**, so that the two VMs never share a MAC address (this happens with cloned VMs).
5. Start the VM.

With NAT (the default), both VMs get the same address `10.0.2.15` and cannot reach each other. With bridged networking, each one gets its own address from the Wi-Fi router, for example `192.168.1.23` and `192.168.1.24`.

Some Wi-Fi networks (the university one, for example) block bridged devices. Use a phone hotspot instead.

## 3. PC 1: find its address and start the server

```
ip a
```

Ignore `lo` (that is `127.0.0.1`). Under the other interface (`enp0s3`, `wlp2s0`, ...) find the line

```
inet 192.168.1.23/24 ...
```

The address is `192.168.1.23` (without `/24`). This is **PC 1's address**: write it down. Then:

```
./server 5000
```

It prints `server: listening on port 5000`.

If PC 1 has a firewall on (`sudo ufw status` says active), open the port: `sudo ufw allow 5000/tcp`.

## 4. PC 2: check that it sees PC 1, start the worker

Run `ip a` here as well, to show at the fair that PC 2 has a **different** address (for example `192.168.1.24`). Then:

```
ping -c 2 192.168.1.23            # PC 1's address
./worker 192.168.1.23 5000 2      # PC 1's address, never 127.0.0.1
```

The worker prints `worker: connected to 192.168.1.23:5000, K=2`, and PC 1 prints `server: worker 1 connected from 192.168.1.24, K=2`. That line on PC 1, with PC 2's address in it, proves that there are two machines.

## 5. The demo (one to two minutes)

On PC 1:

```
C="./client 127.0.0.1 5000"
$C submit "hostname; echo hello" 10        # -> T5-1
$C status T5-1                             # -> T5-1 DONE 0
$C fetch T5-1                              # PC 2's hostname, then hello
```

`hostname` prints the name of the machine that ran the job: PC 2's name, not PC 1's.

Then kill the server in the middle of a job, and nothing is lost:

```
$C submit "sleep 10; echo survived" 30     # -> T5-2
kill -9 <server pid>                       # on PC 1, while T5-2 is RUNNING
```

PC 2's worker sees the server go away, kills its job and exits (Details 2 section 2: the worker does not have to reconnect). If PC 2 runs the worker in a shell loop (`while true; do ./worker ...; sleep 2; done`), it prints `Connection refused` until the server is back, then connects again by itself. Without a loop, start both again, **PC 1 first**:

```
./server 5000                              # PC 1: "recovered ... 1 were RUNNING"
./worker 192.168.1.23 5000 2               # PC 2
```

About 10 s later on PC 1: `$C status T5-2` gives `T5-2 DONE 0`, and `$C fetch T5-2` gives `survived`.

## 6. If something does not work

| Problem | Cause | Fix |
|---|---|---|
| both machines show `10.0.2.15` | NAT, not bridged | step 2 |
| `ping` works, worker prints `connect: Connection refused` | server not running, or wrong port | start `./server 5000` on PC 1 first |
| `ping` works, worker hangs, then `Connection timed out` | firewall on PC 1 | `sudo ufw allow 5000/tcp` |
| `ping` does not work | different networks, or Wi-Fi isolates devices | same Wi-Fi for both, or a phone hotspot |
| server prints `cannot listen on port 5000: Address already in use` | an old server is still running | `pkill -x server`, then start again |
| the two VMs have the same address | cloned VM, same MAC address | step 2, point 4 |

Before the fair (Details 2 section 6): both machines are running and shared in the call, the uploaded commit is checked out and built on both, and `git log -1` shows it.
