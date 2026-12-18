
# OS Team 3



## Protocol and client

Owner: Shaxina Shamsiddinova (u2410221)


| File | What it is |

|---|---|

| `PROTOCOL.md` | The wire format: every message between client, server and worker, its fields and its answer. |

| `src/proto.h` | Declarations of the shared send/receive functions and `PROTO\_LINE` (longest line, 4096 bytes). Used by client, server and worker. |

| `src/proto.c` | `send\_all` (send every byte), `send\_line` (send one line ending in `\\n`), `recv\_line` (read one line in a loop; returns -1 if the other side died halfway, so a half message is never used), `recv\_exact` (read exactly N bytes, for a job's output). |

| `src/client.c` | The client: `submit`, `status`, `cancel`, `fetch`. Sends one request line, reads one answer, prints it and exits with the contract's code (0, 1, 2; 3 = cannot connect; 4 = wrong usage). |



**Build:** `gcc -Wall -o client src/client.c src/proto.c`

**Server and worker:** read lines only with `recv\_line()` from proto.h.

## Worker and Limits

Owner: Nishonova Asalxon (u2410165)

The worker connects to the job server, executes up to `K` jobs concurrently in isolated process groups, enforces timeouts and cancellations, and reports results and captured output back over the shared wire protocol (`src/proto.c`).

| File | What it is |
|---|---|
| `src/worker.c` | Job execution worker: maintains a `K`-slot active job table protected by `slots_lock`, spawns one detached thread per running job (`fork` + `setpgid` + `exec`), drains stdout/stderr via `poll()` against a `CLOCK_MONOTONIC` deadline, reaps process groups cleanly to prevent zombies, and sends `HELLO`, `REPORT`, and `BYE` using `send_lock`. |

**Build:** `gcc -Wall -Wextra -pthread src/worker.c src/proto.c -o worker`
*(Note: do not pass `-Isrc` when compiling `worker.c`, because `src/sched.h` shadows the system `<sched.h>` included by `<pthread.h>`.)*

**Run:** `./worker <server_ip> <port> <K>`
On startup, `stdout` is line-buffered (`setvbuf(stdout, NULL, _IOLBF, 0)`) and the worker prints `worker: connected to <host>:<port>, K=<K>` so redirected test logs receive the start line immediately.

**Key behavior & limits:**
- **Concurrency & isolation:** Runs up to `K` jobs simultaneously, each in its own process group (`setpgid`) so timeouts, cancellations, and shutdown kill the entire child tree (`kill(-pid, SIGKILL)`).
- **No zombies & clean reaping:** Reaps exited children and remaining group members with `waitpid()` before reporting completion.
- **Signals & `SIGTERM` shutdown:** `SIGPIPE` is ignored. `SIGTERM` sets `stop_requested` without `SA_RESTART`. The main loop polls `server_fd` every 100 ms and checks `stop_requested` before calling `recv_line()`, sends `kill(-pid, SIGKILL)` to all active job groups, waits up to 1.5 s for job threads to reap and report `KILLED SIGNAL 9`, sends `BYE`, and exits within 2 s.

## Testing and load

Owner: Zumradxon Akbarova (u2410019)

All scripts run from the repository root on Ubuntu, after `make`. Server and worker output goes to `tests/logs/`. Every script prints `PASS` or `FAIL` per test, then a summary, and exits with 0 only if everything passed. Use another port with `PORT=6000 bash tests/selfcheck.sh`.

| Script | What it checks |
|---|---|
| `tests/selfcheck.sh` | All 13 rows of the spec (Details 1 §5.4 and Details 2 §4), unattended. Saves its output to `tests/logs/selfcheck.txt`. |
| `tests/load8.sh [K]` | Eight clients at the same second (row 7). |
| `tests/hygiene.sh` | No zombies (row 10) and no leaked file descriptors after 100 jobs (row 11). |
| `tests/crash.sh [rounds]` | Repeated `kill -9` of the server: no printed id is lost or issued twice. |
| `tests/extra.sh` | Cases outside the spec: 1 MB output, no final newline, quotes and pipes, bad arguments, two workers, half-written `jobs.log` line. |
| `tests/lib.sh` | Shared helpers, used by all the scripts above. |
| `docs/failures.md` | Every real bug: symptom, log lines, cause, fix, and the test that now catches it. |

### Status on 12 Dec 2026: what the tests are still waiting for

The scripts were checked on Ubuntu 24.04 against stand-in programs: everything passes with a correct server and worker, and planted bugs (a timeout reported as `DONE 0`, a leaked socket, no journal replay, a server that serves one client at a time) all make the right rows fail. Until the parts below are on `main`, `bash tests/selfcheck.sh` fails at row 1.

| Component | Missing on `main` | Rows that need it |
|---|---|---|
| Operations and report | `Makefile` in the root that builds `server`, `worker`, `client`; copy `whatever/journal.h` into `src/` unchanged | all (row 1) |
| Server (Scheduler + Durability) | `src/server.c` does not exist yet; it must print exactly `server: listening on port <port>` | all |
| Worker and limits | `src/worker.c` is still a stub on its branch (and that branch shares no history with `main`, so it must be merged carefully); it must print exactly `worker: connected to <host>:<port>, K=<K>` | 2–6, 10–12 |
| Scheduler and policy | nothing pushed yet: K free slots per worker, the queue, the policy | 6, 7 |
| Durability and recovery | `jobs.h` is on its branch but in the root, not in `src/`; cancel, worker `BYE`, `jobs.log` journal and replay | 5, 12, 13 |

For everyone: print each log line with `fflush(stdout)` (or `setvbuf(stdout, NULL, _IOLBF, 0)` once at the start). The tests send your output to a file, and without this the file stays empty and the test cannot see your start line.

### What testing updates once the others land

- **Makefile and server/worker merged:** run `bash tests/selfcheck.sh`, post the result in the group, and write every real bug into `docs/failures.md`.
- **Policy chosen (priority or shortest job first):** add a test to `tests/extra.sh` that shows the order (for example, a priority-9 job overtaking queued priority-0 jobs). The trace for report section 3 can come from it.
- **Output limit decided:** `tests/extra.sh` prints how many bytes of a 1 MB output come back; that number goes into the report.
- **Durability uses another output folder than `out/`:** change it in `.gitignore`.
- **Before the upload (Thu 17 Dec):** run `selfcheck.sh` on a fresh clone of the exact upload commit and keep `tests/logs/selfcheck.txt`.

Nothing in `tests/` reads our C code or our protocol; the scripts only use the command line from Details 1 §5, like the assistant's script. So changes inside `server.c` or `worker.c` never require changes to the tests.
