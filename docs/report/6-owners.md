# 6. Who owns what

| Component | Owner | Files |
|---|---|---|
| Protocol and client | Sirojiddin | `docs/protocol.md`, `src/protocol.h`, `src/client.c`, `src/server.c` |
| Scheduler and policy | Akmal (team leader) | `src/sched.c`, `src/sched.h`, `src/dispatch.c`, `src/dispatch.h` |
| Worker and limits | Kirill | `src/worker.c`, `src/worker.h`, `src/net.h` |
| Durability and recovery | Humoyun | `src/jobs.c`, `src/jobs.h`, `src/journal.h` (given, unchanged) |
| Operations and report | Diyora | `Makefile`, `README.md`, `report.pdf` |
| Testing and load | Fara | `tests/check.sh`, `tests/load.sh`, `tests/unit.sh` |
