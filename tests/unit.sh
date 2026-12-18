#!/bin/bash
# tests/unit.sh - build and run the four C unit tests.
# Owner: Fara (Testing and load). Each test file says what it checks.
#
#   tests/unit.sh
cd "$(dirname "$0")/.." || exit 1
fails=0

run() {     # name, then the gcc arguments
    local name=$1; shift
    if ! gcc -Wall -pthread -Isrc -o "tests/$name" "$@" 2>"tests/$name.err"; then
        echo "FAIL  $name: does not build"; cat "tests/$name.err"; fails=$((fails + 1)); return
    fi
    rm -f "tests/$name.err"
    if (cd tests && timeout 120 "./$name" >"$name.out" 2>&1); then
        echo "PASS  $name: $(tail -n1 "tests/$name.out")"
        rm -f "tests/$name.out"
    else
        echo "FAIL  $name (see tests/$name.out):"; grep -i fail "tests/$name.out" | head
        fails=$((fails + 1))
    fi
}

run test_sched    tests/test_sched.c src/sched.c
run test_dispatch tests/test_dispatch.c src/dispatch.c src/sched.c
run test_jobs     tests/test_jobs.c src/jobs.c src/sched.c
run test_worker   -DWORKER_NO_MAIN tests/test_worker.c src/worker.c

[ $fails = 0 ]
