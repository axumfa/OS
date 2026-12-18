
# OS Team 3

test







\## Protocol and client

Owner: Shaxina



| File | What it is |

|---|---|

| `PROTOCOL.md` | The wire format: every message between client, server and worker, its fields and its answer. |

| `src/proto.h` | Declarations of the shared send/receive functions and `PROTO\_LINE` (longest line, 4096 bytes). Used by client, server and worker. |

| `src/proto.c` | `send\_all` (send every byte), `send\_line` (send one line ending in `\\n`), `recv\_line` (read one line in a loop; returns -1 if the other side died halfway, so a half message is never used), `recv\_exact` (read exactly N bytes, for a job's output). |

| `src/client.c` | The client: `submit`, `status`, `cancel`, `fetch`. Sends one request line, reads one answer, prints it and exits with the contract's code (0, 1, 2; 3 = cannot connect; 4 = wrong usage). |



\*\*Build:\*\* `gcc -Wall -o client src/client.c src/proto.c`



\*\*Server and worker:\*\* read lines only with `recv\_line()` from proto.h.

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
| `tests/stress.sh [scale]` | Hard stress test: one server, two workers (K=1, K=3). 200 jobs from 20 clients at once (each job must return its own output), timeouts + failures + cancels + big outputs together, 20 silent connections, hygiene after the storm, and a worker lost under load. `bash tests/stress.sh 3` triples it. |
| `tests/extra.sh` | Cases outside the spec: 1 MB output, no final newline, quotes and pipes, bad arguments, two workers, half-written `jobs.log` line. |
| `tests/lib.sh` | Shared helpers, used by all the scripts above. |
| `docs/failures.md` | Every real bug: symptom, log lines, cause, fix, and the test that now catches it. |

### Results on the real code (18 Dec 2026, commit 033d332, Ubuntu 24.04)

| Script | Result |
|---|---|
| `selfcheck.sh` | 13/13 PASS |
| `stress.sh` | 5/5 PASS; also at triple load (600 jobs), twice |
| `crash.sh 10` | 2/2 PASS |
| `extra.sh` | 10/10 PASS; fetch returns the first 65536 bytes of a 1 MB output (our output limit, for the report) |
| `hygiene.sh`, `load8.sh` | PASS |

The tests also fail when they should: with a planted worker bug (a timeout reported as something else), `stress.sh` fails at part 2 and names the wrong jobs.

Open points for the other owners (none of them fails a test today):

- **Durability:** `src/jobs.h` still has the example prefix `#define TEAM_PREFIX "T12-"`, so our ids are `T12-1`, `T12-2`, ... Details 1 §3: every id must start with OUR team number.
- **Worker:** on cancel it reports `KILLED CANCEL`; PROTOCOL.md says `REPORT <id> CANCELLED <N>`. Harmless today (the server already set CANCELLED), but it does not match our own protocol.
- **Worker:** `job_thread_main` sends the REPORT before it frees the slot. If the server's next JOB arrives in between, the worker answers "all slots are busy" and drops that job. Never seen even at 600 jobs, but freeing the slot before `send_report` closes the gap.
- **Repository:** `src/worker` is a compiled program in git; `make` builds it. Remove it with `git rm --cached src/worker`.

Before the upload: run `bash tests/selfcheck.sh` on a fresh clone of the exact upload commit and keep `tests/logs/selfcheck.txt`.

Nothing in `tests/` reads our C code; the scripts only use the command line from Details 1 §5, like the assistant's script. So changes inside `server.c` or `worker.c` never require changes to the tests.
