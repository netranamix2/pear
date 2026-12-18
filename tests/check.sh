#!/bin/bash
# tests/check.sh - rows 1 to 13 of the grading script, unattended.
# Owner: Fara (Testing and load).
#
# Rows 1-12: Details 1 section 5.4.  Row 13: Details 2 section 4.
# The commands are the ones in the documents; $C is ./client 127.0.0.1 5000.
# Like the grading script, it compares the FIRST line of stdout and the exit
# code, and runs everything on one machine over 127.0.0.1.
#
#   tests/check.sh              (from anywhere; it works in the repo root)
#   PORT=5050 tests/check.sh    (if 5000 is taken)
#
# WARNING: like rows 1 and 13, it deletes jobs.log and out/ in the repo root.
# Exit code: 0 if all 13 rows pass, 1 otherwise. Logs go to a temp folder
# that is printed at the end.

cd "$(dirname "$0")/.." || exit 1
PORT=${PORT:-5000}
H=127.0.0.1
C="./client $H $PORT"
LOG=$(mktemp -d /tmp/pear-check.XXXXXX)
SPID= WPID=
PASSED=0 FAILED=0
FAILS=()

# ---------------------------------------------------------------- helpers

pass() { echo "PASS  row $1: $2"; PASSED=$((PASSED + 1)); }
fail() { echo "FAIL  row $1: $2"; FAILED=$((FAILED + 1)); FAILS+=("$1"); }

# run the client; sets OUT (first line of stdout) and RC (exit code)
cl() {
    local all
    all=$($C "$@" 2>/dev/null); RC=$?
    OUT=${all%%$'\n'*}
}

# poll until "status <id>" is exactly <want>, at most <secs> seconds
wait_state() {   # id want secs
    local end=$((SECONDS + $3 + 1))
    while [ $SECONDS -lt $end ]; do
        cl status "$1"
        [ "$OUT" = "$1 $2" ] && return 0
        sleep 0.25
    done
    return 1
}

# wait until a pid has exited, at most <ms> milliseconds
wait_gone() {    # pid ms
    local i
    for ((i = 0; i < $2 / 50; i++)); do
        kill -0 "$1" 2>/dev/null || return 0
        sleep 0.05
    done
    return 1
}

no_proc() {      # "exact command line": true if no such process
    ! pgrep -xf "$1" >/dev/null
}

zombies_of() {   # pid: how many children in state Z
    ps -o stat= --ppid "$1" 2>/dev/null | grep -c '^Z'
}

nfd() { ls /proc/"$1"/fd 2>/dev/null | wc -l; }

start_server() { ./server "$PORT" >>"$LOG/server.log" 2>&1 & SPID=$!; sleep 0.5; }
start_worker() { ./worker "$H" "$PORT" "${1:-1}" >>"$LOG/worker.log" 2>&1 & WPID=$!; sleep 0.5; }

cleanup() {
    [ -n "$WPID" ] && kill -TERM "$WPID" 2>/dev/null
    [ -n "$SPID" ] && kill -TERM "$SPID" 2>/dev/null
    [ -n "$NCPID" ] && kill "$NCPID" 2>/dev/null
    wait 2>/dev/null
}
trap cleanup EXIT

if (exec 3<>/dev/tcp/$H/$PORT) 2>/dev/null; then
    echo "port $PORT is already in use: stop that server or set PORT=..." >&2
    exit 1
fi
rm -f jobs.log
rm -rf out

# ---------------------------------------------------------------- row 1
# make ; ./server 5000 & ; ./worker 127.0.0.1 5000 1 &
if [ -f Makefile ] && make >"$LOG/make.log" 2>&1 && [ -x server ] && [ -x worker ] && [ -x client ]; then
    built=1
else
    built=0
    # build anyway, so that rows 2 to 13 still say something
    gcc -Wall -pthread -o server src/server.c src/jobs.c src/sched.c src/dispatch.c &&
    gcc -Wall -pthread -o worker src/worker.c &&
    gcc -Wall -o client src/client.c || { echo "cannot build at all" >&2; exit 1; }
fi
start_server
start_worker 1
if [ $built = 1 ] &&
   grep -qx "server: listening on port $PORT" "$LOG/server.log" &&
   grep -qx "worker: connected to $H:$PORT, K=1" "$LOG/worker.log"; then
    pass 1 "make builds server worker client; both start lines printed"
elif [ $built = 0 ]; then
    fail 1 "make failed or no Makefile (built with gcc to run the other rows; see $LOG/make.log)"
else
    fail 1 "a start line is missing (see $LOG/server.log, $LOG/worker.log)"
fi

# ---------------------------------------------------------------- row 2
# $C submit "echo hello" 10 -> id; 2 s later status; fetch
cl submit "echo hello" 10; id=$OUT; r1=$RC
sleep 2
cl status "$id"; st=$OUT
cl fetch "$id"; fe=$OUT
if [ $r1 = 0 ] && [[ $id =~ ^T5-[0-9]+$ ]] && [ "$st" = "$id DONE 0" ] && [ "$fe" = hello ]; then
    pass 2 "submit -> $id; $st; fetch = hello"
else
    fail 2 "id='$id' status='$st' fetch='$fe'"
fi

# ---------------------------------------------------------------- row 3
# exit 3 -> DONE 3; ls /nonexistent -> DONE 2, output has "No such file"
cl submit "exit 3" 10; a=$OUT
cl submit "ls /nonexistent" 10; b=$OUT
wait_state "$a" "DONE 3" 4; sa=$?
wait_state "$b" "DONE 2" 4; sb=$?
cl fetch "$a"; fa=$RC
fb=$($C fetch "$b" 2>/dev/null)
if [ $sa = 0 ] && [ $sb = 0 ] && [ $fa = 0 ] && [[ $fb == *"No such file"* ]]; then
    pass 3 "DONE 3; DONE 2; fetch has 'No such file'"
else
    cl status "$a"; x=$OUT; cl status "$b"
    fail 3 "status '$x' / '$OUT', fetch of $b: '$fb'"
fi

# ---------------------------------------------------------------- row 4
# sleep 100 with timeout 2; 4 s later KILLED TIMEOUT and no "sleep 100"
cl submit "sleep 100" 2; id=$OUT
sleep 4
cl status "$id"
if [ "$OUT" = "$id KILLED TIMEOUT" ] && no_proc "sleep 100"; then
    pass 4 "KILLED TIMEOUT; pgrep finds nothing"
else
    fail 4 "status '$OUT'; pgrep: $(pgrep -xf 'sleep 100' | tr '\n' ' ')"
fi

# ---------------------------------------------------------------- row 5
# sleep 30; 1 s later RUNNING; cancel -> CANCELLED; status CANCELLED; nothing running
cl submit "sleep 30" 60; id=$OUT
sleep 1
cl status "$id"; s1=$OUT
cl cancel "$id"; c1=$OUT; rc1=$RC
cl status "$id"; s2=$OUT
sleep 1
if [ "$s1" = "$id RUNNING" ] && [ "$c1" = "$id CANCELLED" ] && [ $rc1 = 0 ] &&
   [ "$s2" = "$id CANCELLED" ] && no_proc "sleep 30"; then
    pass 5 "RUNNING; CANCELLED; CANCELLED; nothing running"
else
    fail 5 "'$s1' / '$c1' (exit $rc1) / '$s2'; pgrep: $(pgrep -xf 'sleep 30' | tr '\n' ' ')"
fi

# ---------------------------------------------------------------- row 6
# K = 1: three "sleep 3" back to back; never more than one at a time
cl submit "sleep 3" 10; j1=$OUT
cl submit "sleep 3" 10; j2=$OUT
cl submit "sleep 3" 10; j3=$OUT
max=0; start=$SECONDS; ok=0
while [ $((SECONDS - start)) -le 12 ]; do
    n=$(pgrep -xfc "sleep 3"); [ "$n" -gt $max ] && max=$n
    done3=0
    for j in $j1 $j2 $j3; do cl status "$j"; [ "$OUT" = "$j DONE 0" ] && done3=$((done3 + 1)); done
    [ $done3 = 3 ] && { ok=1; break; }
    sleep 0.5
done
if [ $ok = 1 ] && [ $max -le 1 ]; then
    pass 6 "max $max 'sleep 3' at once; all three DONE 0 in $((SECONDS - start)) s"
else
    fail 6 "max at once $max, all done: $ok"
fi

# ---------------------------------------------------------------- row 7
# eight clients in the same second: eight ids within 2 s, all DONE 0 within 25 s
t0=$(date +%s%N)
pids=()
for i in 1 2 3 4 5 6 7 8; do
    $C submit "sleep 2" 10 >"$LOG/r7.$i" 2>&1 & pids+=($!)
done
wait "${pids[@]}"
ms=$(( ($(date +%s%N) - t0) / 1000000 ))
ids=$(head -qn1 "$LOG"/r7.* | sort -u)
nids=$(echo "$ids" | grep -c '^T5-[0-9]*$')
alldone=1
for id in $ids; do wait_state "$id" "DONE 0" 25 || { alldone=0; break; }; done
if [ "$nids" = 8 ] && [ $ms -lt 2000 ] && [ $alldone = 1 ]; then
    pass 7 "8 different ids in $ms ms; all DONE 0"
else
    fail 7 "$nids different ids in $ms ms, all done: $alldone"
fi

# ---------------------------------------------------------------- row 8
# a silent connection (nc that types nothing); a submit still gets its id within 2 s
if command -v nc >/dev/null; then
    sleep 20 | nc $H "$PORT" >/dev/null 2>&1 & NCPID=$!
else
    (exec 9<>/dev/tcp/$H/$PORT; sleep 20) & NCPID=$!
fi
sleep 0.3
t0=$SECONDS
out=$(timeout 2 $C submit "echo x" 10 2>/dev/null); rc=$?
if [ $rc = 0 ] && [[ $out =~ ^T5-[0-9]+$ ]]; then
    pass 8 "silent connection open; submit got $out"
else
    fail 8 "submit with a silent connection open: '$out' exit $rc"
fi
pkill -P "$NCPID" 2>/dev/null; kill "$NCPID" 2>/dev/null; wait "$NCPID" 2>/dev/null; NCPID=

# ---------------------------------------------------------------- row 9
cl status T12-99999
if [ "$OUT" = "T12-99999 UNKNOWN" ] && [ $RC = 2 ]; then
    pass 9 "T12-99999 UNKNOWN, exit 2"
else
    fail 9 "'$OUT' exit $RC"
fi

# ---------------------------------------------------------------- row 10
# ps -o pid,ppid,stat,comm --ppid <worker pid>: no Z
sleep 0.5
z=$(zombies_of "$WPID")
if [ "$z" = 0 ]; then
    pass 10 "no zombie children of the worker"
else
    fail 10 "$z zombie(s): $(ps -o pid,ppid,stat,comm --ppid "$WPID" | tr '\n' ';')"
fi

# ---------------------------------------------------------------- row 11
# open files of server and worker, before and after 100 "echo hi" jobs
s0=$(nfd "$SPID"); w0=$(nfd "$WPID")
last=
for i in $(seq 100); do cl submit "echo hi" 10; last=$OUT; done
wait_state "$last" "DONE 0" 30
sleep 1
s1=$(nfd "$SPID"); w1=$(nfd "$WPID")
if [ "$s0" = "$s1" ] && [ "$w0" = "$w1" ] && [ -n "$s0" ] && [ -n "$w0" ]; then
    pass 11 "server $s0 -> $s1 fds, worker $w0 -> $w1 fds"
else
    fail 11 "server $s0 -> $s1 fds, worker $w0 -> $w1 fds"
fi

# ---------------------------------------------------------------- row 12
# sleep 30; 1 s later kill -TERM worker; 2 s later KILLED SIGNAL 9, nothing
# running, worker gone with no zombies; then kill -TERM server and start a new
# one at once: old exits within 2 s, new one starts (no "Address already in use")
cl submit "sleep 30" 60; id=$OUT
sleep 1
kill -TERM "$WPID"
wait_gone "$WPID" 2000; wgone=$?
sleep 1
cl status "$id"; st=$OUT
wait "$WPID" 2>/dev/null; WPID=
z=$(ps -eo stat=,args= | grep -c '^Z.*sleep')
oldS=$SPID
kill -TERM "$SPID"
./server "$PORT" >"$LOG/server2.log" 2>&1 & SPID=$!
wait_gone "$oldS" 2000; sgone=$?
sleep 0.5
if [ "$st" = "$id KILLED SIGNAL 9" ] && no_proc "sleep 30" && [ $wgone = 0 ] && [ "$z" = 0 ] &&
   [ $sgone = 0 ] && kill -0 "$SPID" 2>/dev/null &&
   grep -qx "server: listening on port $PORT" "$LOG/server2.log"; then
    pass 12 "KILLED SIGNAL 9; worker gone; old server exited; new server listening"
else
    fail 12 "status '$st', worker gone=$((1 - wgone)), zombies $z, old server gone=$((1 - sgone)); new: $(head -c 200 "$LOG/server2.log")"
fi

# ---------------------------------------------------------------- row 13
# Delete jobs.log; server; worker K=1; A = echo a; 2 s later B = sleep 4 and
# C = echo c; 1 s later kill -9 server and kill -TERM worker; when both have
# exited, start both again; 12 s later status A B C, fetch A and C; D = echo d
kill -TERM "$SPID"; wait_gone "$SPID" 2000; wait "$SPID" 2>/dev/null
rm -f jobs.log
rm -rf out          # not in the row, but an old out/T5-1 must not answer for a new T5-1
start_server
start_worker 1
cl submit "echo a" 10; A=$OUT
sleep 2
cl submit "sleep 4" 20; B=$OUT
cl submit "echo c" 10; Cc=$OUT
sleep 1
kill -9 "$SPID"; kill -TERM "$WPID"
wait_gone "$SPID" 2000; wait_gone "$WPID" 2000
wait "$SPID" "$WPID" 2>/dev/null
cp jobs.log "$LOG/jobs.log.at-crash" 2>/dev/null
start_server
start_worker 1
sleep 12
cl status "$A"; sa=$OUT
cl status "$B"; sb=$OUT
cl status "$Cc"; sc=$OUT
cl fetch "$A"; fa=$OUT
cl fetch "$Cc"; fc=$OUT
cl submit "echo d" 10; D=$OUT
if [ "$sa" = "$A DONE 0" ] && [ "$sb" = "$B DONE 0" ] && [ "$sc" = "$Cc DONE 0" ] &&
   [ "$fa" = a ] && [ "$fc" = c ] && [[ $D =~ ^T5-[0-9]+$ ]] &&
   [ "$D" != "$A" ] && [ "$D" != "$B" ] && [ "$D" != "$Cc" ]; then
    pass 13 "A B C DONE 0 after kill -9; fetch a, c; D = $D is new"
else
    fail 13 "'$sa' '$sb' '$sc' fetch '$fa' '$fc' D '$D'"
fi

# ---------------------------------------------------------------- summary
echo
echo "$PASSED of 13 rows passed.${FAILS:+ Failed: ${FAILS[*]}}"
echo "logs: $LOG"
[ $FAILED = 0 ]
