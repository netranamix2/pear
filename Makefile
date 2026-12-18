# Makefile - builds server, worker and client in the repo root.
# Owner: Diyora (Operations and report).
#
#   make          build all three
#   make clean    remove what make built
#   make test     unit tests, then rows 1 to 13 (deletes jobs.log and out/)
#
# Details 1 5.1: must build on a fresh Ubuntu 22.04/24.04 with only
# build-essential. Details 2 3: no -std=c99.

CC     = gcc
CFLAGS = -Wall -pthread

SERVER_SRC = src/server.c src/jobs.c src/sched.c src/dispatch.c
SERVER_HDR = src/protocol.h src/jobs.h src/journal.h src/sched.h src/dispatch.h

all: server worker client

server: $(SERVER_SRC) $(SERVER_HDR)
	$(CC) $(CFLAGS) -o server $(SERVER_SRC)

worker: src/worker.c src/worker.h src/net.h
	$(CC) $(CFLAGS) -o worker src/worker.c

client: src/client.c src/protocol.h
	$(CC) $(CFLAGS) -o client src/client.c

test: all
	tests/unit.sh
	tests/check.sh

clean:
	rm -f server worker client
	rm -f tests/test_sched tests/test_dispatch tests/test_jobs tests/test_worker

.PHONY: all test clean
