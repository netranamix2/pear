#!/bin/bash
# tests/load.sh - load and robustness beyond the 13 rows.
# Owner: Fara (Testing and load).
#
#   tests/load.sh                       defaults below
#   PORT=5001 CLIENTS=32 JOBS=200 tests/load.sh
#
# It runs in its own temp folder (its own jobs.log and out/), so it does not
# touch the repo's jobs.log. Needs the binaries: run make first.
#
#   A  silent connections: 3 connections that type nothing stay open while
#      CLIENTS clients submit in the same second; every one gets an id.
#   B  burst: JOBS jobs, 16 clients at a time, on 2 workers with K=4. Every
#      job ends DONE 0 and fetch returns exactly its own output.
#   C  a worker dies with kill -9 in the middle of jobs: they go back to
#      QUEUED and finish on the other worker.
#   D  hygiene after all that: no zombies, no descriptor growth.

ROOT=$(cd "$(dirname "$0")/.." && pwd)
PORT=${PORT:-5001}
CLIENTS=${CLIENTS:-32}
JOBS=${JOBS:-200}
H=127.0.0.1
DIR=$(mktemp -d /tmp/pear-load.XXXXXX)
C="$ROOT/client $H $PORT"
PASSED=0 FAILED=0
SPID= W1= W2=
SILENT=()

for b in server worker client; do
    [ -x "$ROOT/$b" ] || { echo "no ./$b: run make first" >&2; exit 1; }
done

pass() { echo "PASS  $1: $2"; PASSED=$((PASSED + 1)); }
fail() { echo "FAIL  $1: $2"; FAILED=$((FAILED + 1)); }
nfd()  { ls /proc/"$1"/fd 2>/dev/null | wc -l; }
zombies() { local n=0 p; for p in "$@"; do n=$((n + $(ps -o stat= --ppid "$p" | grep -c '^Z'))); done; echo $n; }

cleanup() {
    for p in "${SILENT[@]}" $W1 $W2 $SPID; do kill -TERM "$p" 2>/dev/null; done
    wait 2>/dev/null
}
trap cleanup EXIT

# wait until every id in file $1 is DONE 0, at most $2 seconds; prints the count not done
wait_all_done() {
    local end=$((SECONDS + $2)) left id
    while :; do
        left=0
        while read -r id; do
            [ "$($C status "$id" 2>/dev/null)" = "$id DONE 0" ] || left=$((left + 1))
        done <"$1"
        [ $left = 0 ] || [ $SECONDS -ge $end ] && break
        sleep 1
    done
    echo $left
}

cd "$DIR" || exit 1
"$ROOT/server" "$PORT" >server.log 2>&1 & SPID=$!
sleep 0.5
"$ROOT/worker" $H "$PORT" 4 >worker1.log 2>&1 & W1=$!
"$ROOT/worker" $H "$PORT" 4 >worker2.log 2>&1 & W2=$!
sleep 0.5
kill -0 $SPID 2>/dev/null || { echo "server did not start (port $PORT taken?)"; cat server.log; exit 1; }
s0=$(nfd $SPID); w10=$(nfd $W1)

# ------------------------------------------------------------------ A
for i in 1 2 3; do
    (exec 9<>/dev/tcp/$H/$PORT; sleep 60) & SILENT+=($!)
done
sleep 0.3
t0=$(date +%s%N); pids=()
for i in $(seq "$CLIENTS"); do
    timeout 5 $C submit "echo a$i" 10 >"a.$i" 2>&1 & pids+=($!)
done
wait "${pids[@]}"
ms=$(( ($(date +%s%N) - t0) / 1000000 ))
n=$(head -qn1 a.* | grep '^T5-[0-9]*$' | sort -u | tee ids.a | wc -l)
if [ "$n" = "$CLIENTS" ]; then
    pass A "$CLIENTS clients at once with 3 silent connections open: $n different ids in $ms ms"
else
    fail A "only $n of $CLIENTS ids (in $ms ms)"
fi
for p in "${SILENT[@]}"; do pkill -P "$p" 2>/dev/null; kill "$p" 2>/dev/null; done
SILENT=()
left=$(wait_all_done ids.a 30)
[ "$left" = 0 ] || fail A "$left of them not DONE 0 after 30 s"

# ------------------------------------------------------------------ B
: >ids.b
t0=$SECONDS
for ((i = 1; i <= JOBS; i += 16)); do
    pids=()
    for ((k = i; k < i + 16 && k <= JOBS; k++)); do
        (id=$($C submit "echo job-$k; echo err-$k >&2" 10 2>/dev/null); echo "$id $k" >"b.$k") & pids+=($!)
    done
    wait "${pids[@]}"
done
cat b.* | awk '{print $1}' >ids.b
left=$(wait_all_done ids.b 120)
bad=0
for f in b.*; do
    read -r id k <"$f"
    want=$(printf 'job-%s\nerr-%s\n' "$k" "$k")
    got=$($C fetch "$id" 2>/dev/null)
    [ "$got" = "$want" ] || { bad=$((bad + 1)); [ $bad -le 3 ] && echo "   $id: wanted '$want' got '$got'"; }
done
if [ "$left" = 0 ] && [ $bad = 0 ] && [ "$(sort -u ids.b | wc -l)" = "$JOBS" ]; then
    pass B "$JOBS jobs on 2 workers (K=4): all DONE 0, every fetch exact, $((SECONDS - t0)) s"
else
    fail B "$left not DONE 0, $bad wrong outputs"
fi

# ------------------------------------------------------------------ C
: >ids.c
for i in $(seq 8); do $C submit "sleep 2; echo c$i" 20 >>ids.c 2>/dev/null; done
sleep 1                                   # both workers hold 4 jobs each now
kill -9 $W2; wait $W2 2>/dev/null; W2=
left=$(wait_all_done ids.c 20)
lost=$(grep -c "worker 2 gone" server.log)
if [ "$left" = 0 ] && [ "$lost" -ge 1 ]; then
    pass C "worker 2 killed with -9 mid-job: its jobs went back to QUEUED and all 8 finished on worker 1"
else
    fail C "$left of 8 not DONE 0 (server saw worker 2 gone: $lost)"
fi
[ "$(pgrep -fc 'sleep 2; echo c')" = 0 ] || echo "   note: kill -9 on a worker leaves its jobs running (they are not its children any more)"

# ------------------------------------------------------------------ D
sleep 1
z=$(zombies $SPID $W1)
s1=$(nfd $SPID); w11=$(nfd $W1)
if [ "$z" = 0 ] && [ "$w10" = "$w11" ] && [ "$s1" -le "$s0" ]; then
    pass D "no zombies; worker fds $w10 -> $w11; server fds $s0 -> $s1 (one worker fewer)"
else
    fail D "zombies $z; worker fds $w10 -> $w11; server fds $s0 -> $s1"
fi

echo
echo "$PASSED passed, $FAILED failed. logs: $DIR"
[ $FAILED = 0 ]
