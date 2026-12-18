# Team 3 - Job Runner (SOC 3010 Term Project)

Team leader: Axmedov Umidjon

| Component | Owner |
|---|---|
| Protocol and client | Shaxinabonu Shamsiddinova |
| Scheduler and policy | Ilyas Qdirbaev |
| Worker and limits | Asalxon Nishonova |
| Durability and recovery, `src/server.c` | Umidjon Axmedov |
| Operations and report | Shahrizoda Nizomova |
| Testing and load | Zumradxon Akbarova |

## Build and run

    make
    ./server <port>
    ./worker <server-host> <server-port> [K]
    ./client <server-host> <server-port> <verb> ...

## Tests

    bash tests/selfcheck.sh     # rows 1-13
    bash tests/load8.sh         # eight clients
    bash tests/hygiene.sh       # zombies and descriptors
    bash tests/crash.sh         # kill -9 recovery

## Protocol and client

Owner: Shaxina Shamsiddinova

This section covers the full wire format (both connections, every message, every exit code) and the code that implements it.

### Framing (applies to every connection)

- TCP. **One message = one line of text ending in `\n`.** No line contains another `\n`.
- Lines are at most 4096 bytes including the `\n` (`PROTO_LINE` in `src/proto.h`).
- One `write()` is not one `read()`. Lines are **always** read with `recv_line()` from `src/proto.c`, which loops until `\n`.
- **The one exception is a job's output** (in `FETCH` answers and in `REPORT`). The header line ends with the length `N`, and **exactly N raw bytes** follow, read with `recv_exact()`. The output may contain any bytes, newlines included, and may end without a newline. Its end is known from `N`, not from a marker.
- If the other side closes **in the middle of a line**, `recv_line()` returns -1 and the half line is thrown away. A half message is **never** acted on: no job is created from a torn `SUBMIT`.
- Commands are the **last field** of their line: the receiver takes the rest of the line after the fixed fields, so spaces and quotes inside a command need no escaping.

### Client ↔ server (one request, one answer, then the server closes)

Every answer starts with the **exit code the client uses**, then the text the client prints.

| Client sends | Server answers | Client prints | Exit |
|---|---|---|---|
| `SUBMIT <timeout> <priority> <command>` | `0 <id>` | `<id>` | 0 |
| `STATUS <id>` | `0 <id> QUEUED` / `RUNNING` / `DONE <code>` / `KILLED TIMEOUT` / `KILLED SIGNAL <n>` / `CANCELLED` | the text | 0 |
| `CANCEL <id>` | `0 <id> CANCELLED` or `1 <id> ALREADY FINISHED` | the text | 0 / 1 |
| `FETCH <id>` (finished) | `0 <N>` + N bytes of output | the bytes, nothing added | 0 |
| `FETCH <id>` (not finished) | `1 <id> NOT FINISHED` | the text, on **stderr** | 1 |
| any verb, id never issued | `2 <id> UNKNOWN` | the text | 2 |
| a line the server cannot parse | `4 ERR <reason>` | the text, on stderr | 4 |

Examples: `SUBMIT 10 0 echo hello` → `0 T3-7`. `STATUS T3-7` → `0 T3-7 DONE 0`.

- `<timeout>` is whole seconds, ≥ 1. `<priority>` is 0–9 (the client sends 0 when none is given).
- Ids are `T<team>-<n>`, for example `T3-7`.
- Client-side exit codes that never come from the server: **3** = cannot connect (`client: cannot connect to <host>:<port>` on stderr) or the connection broke before a full answer; **4** = wrong usage.

### Worker ↔ server (one long-lived connection, opened by the worker)

| Direction | Message | Meaning |
|---|---|---|
| worker → server | `HELLO <K>` | first message: "I run up to K jobs at once" |
| server → worker | `JOB <id> <timeout> <command>` | run this job (the server marks it RUNNING when it sends this) |
| server → worker | `CANCEL <id>` | kill this job; it ends as CANCELLED |
| worker → server | `REPORT <id> DONE <code> <N>` + N bytes | the job exited with this code; its output follows |
| worker → server | `REPORT <id> KILLED TIMEOUT <N>` + N bytes | killed by the worker's timer |
| worker → server | `REPORT <id> KILLED SIGNAL <n> <N>` + N bytes | killed by signal n from someone else (or by SIGTERM shutdown: 9) |
| worker → server | `REPORT <id> CANCELLED <N>` + N bytes | killed because of a `CANCEL` |
| worker → server | `BYE` | the worker is leaving (SIGTERM); it waits up to 1.5 s for its jobs to report first |

- In every `REPORT`, the **last field of the header is N**, the number of output bytes that follow (0 if none).
- One `REPORT` for a job assigned to that worker frees one slot of that worker on the server; a stale one is ignored.
- On this connection, a line the receiver does not understand is ignored and logged; it never crashes the program. The exception is a `REPORT` header the server cannot parse: it cannot know how many bytes follow, so it drops that worker.

### Code

| File | What it is |
|---|---|
| `src/proto.c`, `src/proto.h` | Shared by server, worker and client. `send_all` / `send_line` write until every byte is out; `recv_line` reads one `\n`-terminated line (at most `PROTO_LINE` = 4096 bytes) and returns -1 on a half line; `recv_exact` reads exactly N raw bytes for job output. |
| `src/client.c` | The command-line client: checks its arguments, connects, sends one request line, reads one answer, prints it and exits with the code the server put first on the answer line. |

**Run:**

    ./client <host> <port> submit "<command>" <timeout> [priority]
    ./client <host> <port> status <id>
    ./client <host> <port> cancel <id>
    ./client <host> <port> fetch  <id>

**Key behavior:**
- **Checked before connecting:** timeout must be a whole number ≥ 1, priority 0–9 (default 0), the command one non-empty line, the id one word. Anything else prints an error message (or, for a wrong number of arguments or an unknown verb, the usage text) and exits **4** without touching the network.
- **Exit codes:** 0–2 and 4 come from the server's answer; **3** means the client could not connect, or the connection broke before a full answer arrived.
- **`fetch`:** writes exactly the N output bytes to stdout, adding nothing (no extra newline). `NOT FINISHED` and `ERR` answers go to stderr.
- **`SIGPIPE` is ignored**, so a server that dies mid-request gives exit 3 instead of killing the client.

## Scheduler and policy

Owner: Ilyas Qdirbaev

The scheduler decides **which queued job runs next** and **on which worker**. It owns the worker table; the job table belongs to `jobs.c`.

| File | What it is |
|---|---|
| `src/sched.c`, `src/sched.h` | Worker table (up to 128 workers, each with capacity `K` and a free-slot count), the priority policy with aging, and `sched_dispatch()`, which sends `JOB` lines while there is both a free slot and a queued job. |

**Policy** (chosen at server start with the `POLICY` environment variable; the server logs which one is active):
- `prio` (default): effective priority = `prio + waited / AGE_STEP`, capped at 9, with `AGE_STEP` = 5 s. A priority 0 job therefore reaches 9 after 45 s of waiting, so low-priority jobs are never starved. Ties go to the job queued first, then the lower job number.
- `POLICY=fifo ./server <port>`: plain first-come first-served.

**Choosing a worker:** the one with the most free slots (ties: the lower worker id), which spreads jobs across workers instead of filling the first one.

**Key behavior:**
- **When it runs:** `sched_dispatch()` is called after every event that could start a job: a `SUBMIT`, a worker's `HELLO`, a `REPORT` (one slot freed), and a worker leaving (its jobs requeued).
- **Locking:** every function except `sched_init()` (called once, before any thread starts) is called with the server's `table_lock` held, so the job table and worker table always change together.
- **Slots:** a slot is taken when `JOB` is sent and freed only by that job's `REPORT`, never by `CANCEL` alone, because the job is still using the slot until the worker has killed it.
- **Failed send:** in the code, if writing `JOB` to a worker fails, the worker is marked gone and its socket shut down, so the server's worker thread then requeues its jobs. No test triggers this path yet.
- **Logs (stderr):** `sched: queue T3-4(p0,e2) ...` shows each queued job's base and effective priority; `sched: pick T3-4 prio=0 eff=2 waited=10.3s -> worker 1 (free 0/2)` shows each decision.

## Worker and Limits

Owner: Nishonova Asalxon (u2410165)

The worker connects to the job server, executes up to `K` jobs concurrently in isolated process groups, enforces timeouts and cancellations, and reports results and captured output back over the shared wire protocol (`src/proto.c`).

| File | What it is |
|---|---|
| `src/worker.c` | Job execution worker: maintains a `K`-slot active job table protected by `slots_lock`, spawns one detached thread per running job (`fork` + `setpgid` + `exec`), drains stdout/stderr via `poll()` against a `CLOCK_MONOTONIC` deadline, reaps process groups cleanly to prevent zombies, sends `HELLO` once at startup, and sends `REPORT` and `BYE` under `send_lock`. |

**Build:** `gcc -Wall -Wextra -pthread src/worker.c src/proto.c -o worker`
*(Note: do not pass `-Isrc` when compiling `worker.c`, because `src/sched.h` shadows the system `<sched.h>` included by `<pthread.h>`.)*

**Run:** `./worker <server_ip> <port> [K]` (K defaults to 1)
On startup, `stdout` is line-buffered (`setvbuf(stdout, NULL, _IOLBF, 0)`) and the worker prints `worker: connected to <host>:<port>, K=<K>` so redirected test logs receive the start line immediately.

**Key behavior & limits:**
- **Concurrency & isolation:** Runs up to `K` jobs simultaneously, each in its own process group (`setpgid`) so timeouts, cancellations, and shutdown kill the whole group (`kill(-pid, SIGKILL)`). A child that leaves the group (for example with `setsid`) is not killed.
- **No zombies & clean reaping:** Reaps the job's shell with `waitpid()` before reporting completion, after killing whatever is left in its process group.
- **Signals & `SIGTERM` shutdown:** `SIGPIPE` is ignored. `SIGTERM` sets `stop_requested` without `SA_RESTART`. The main loop polls `server_fd` every 100 ms and checks `stop_requested` before calling `recv_line()`, sends `kill(-pid, SIGKILL)` to all active job groups, waits up to 1.5 s for job threads to reap and report `KILLED SIGNAL 9`, sends `BYE`, and exits within 2 s.

## Durability and recovery (and the server)

Owner: Umidjon Axmedov

The server survives `kill -9` at any moment: no job id it ever printed is lost or issued twice, and every finished job keeps its state and output.

| File | What it is |
|---|---|
| `src/server.c` | The server. The main thread replays the journal, then accepts forever; each connection gets its own detached thread. The first line decides the role: `HELLO <K>` (K ≥ 1) means a long-lived worker; a `HELLO` with a bad K is logged and closed without an answer; anything else is a client (one request, one answer, close). |
| `src/jobs.c`, `src/jobs.h` | The job table, the state machine, the journal and recovery. |
| `src/journal.h` | The course's journal helpers, used unchanged: `journal_append` writes one line in one `write()` and `fsync`s it. |

**Files on disk** (in the folder the server was started from, both ignored by git):
- `jobs.log`: one line per change, `SUBMIT <id> <timeout> <prio> <command>` or `STATE <id> <state>`.
- `out/<id>`: the job's output, exactly as the worker sent it.

**Rules the code keeps:**
1. **Disk first, then memory, then the answer.** Every state change (except the requeue at recovery, which replay would simply redo) is a journal line that is written and `fsync`ed before the table changes, and before the client sees anything. The id is printed only after its `SUBMIT` line is on disk.
2. **Replay is just apply.** At start, every journal line goes through the same `apply()` that live changes use; `apply()` never writes. A torn last line (no `\n`) is dropped, and unknown or bad lines are skipped and counted.
3. **Allowed transitions only.** QUEUED → RUNNING or CANCELLED; RUNNING → QUEUED or a final state; a final state (DONE, KILLED TIMEOUT, KILLED SIGNAL, CANCELLED) never changes.
4. **Output before final state.** `out/<id>` is written to a `.tmp` file, `fsync`ed, `rename`d and the directory `fsync`ed, and only *then* is the final state journalled. So a `FETCH` that sees a DONE or KILLED job always finds its file. The exception is a job cancelled while it runs: it is CANCELLED at once, `FETCH` answers `0 0` until the worker's late `REPORT` arrives, and after that it returns the job's output.

**Recovery:** jobs that were RUNNING when the server died go back to QUEUED and run again from the start once a worker connects. The server logs `server: recovered N jobs from jobs.log (A lines applied, S skipped, R requeued)`. Ids continue from the highest one in the journal.

**Workers coming and going:** when a worker disconnects (EOF, broken stream or `BYE`), its RUNNING jobs are journalled back to QUEUED and dispatched elsewhere. A `REPORT` for a job not currently assigned to that worker is ignored as stale, so a slow report can never overwrite a newer result.

**Locking:** one mutex, `table_lock`, protects the job table and the scheduler's worker table, and serialises every write to a worker socket. Slow work (reading output from a worker, writing `out/<id>`, streaming `FETCH` output to a client) is done without it.

**Robustness:** `SIGPIPE` is ignored; sockets are opened `CLOEXEC`; `accept` backs off briefly when out of descriptors instead of exiting; a `REPORT` header claiming more than 64 MB drops that worker.

## Operations and report

Owner: Shahrizoda Nizomova

**Typical session** (three terminals, from the repository root):

    make
    ./server 5000                       # or: POLICY=fifo ./server 5000
    ./worker localhost 5000 2
    ./client localhost 5000 submit "sleep 2; echo hi" 10 5
    ./client localhost 5000 status T3-1
    ./client localhost 5000 fetch  T3-1

**Stopping:**
- Worker: `kill <pid>` (SIGTERM). It kills its running jobs, reports them as `KILLED SIGNAL 9`, sends `BYE` and exits within 2 s.
- Server: `Ctrl-C` or `kill -9`. Nothing is lost; start it again in the **same folder** so it finds `jobs.log`.

**Starting from zero:** stop the server, then `rm -rf jobs.log out/`. Ids start again at `T3-1`.

**Logs:** the server prints one line per submit, cancel, report and worker arrival or departure on stdout (line-buffered, so redirecting to a file works); the worker prints only its start line and `worker: exiting`. Scheduler decisions go to the server's stderr. The test scripts keep these in `tests/logs/`.

**Report:** report.pdf. Real bugs we hit are in docs/failures.md.

## Testing and load

Owner: Zumradxon Akbarova (u2410019)

All scripts run from the repository root on Ubuntu, after `make`. Server and worker output goes to `tests/logs/`. Every script prints `PASS` or `FAIL` per test, then a summary, and exits with 0 only if everything passed. Use another port with `PORT=6000 bash tests/selfcheck.sh`.

| Script | What it checks |
|---|---|
| `tests/selfcheck.sh` | All 13 rows of the spec (Details 1 §5.4 and Details 2 §4), unattended. Saves its output to `tests/logs/selfcheck.txt`. |
| `tests/load8.sh [K]` | Eight clients at the same second (row 7). |
| `tests/hygiene.sh` | No zombies (row 10) and no leaked file descriptors after 100 jobs (row 11). |
| `tests/durability.sh` | Part 2 beyond row 13: the journal line is in `jobs.log` before the id is printed; every final state (DONE 3, KILLED TIMEOUT, CANCELLED, KILLED SIGNAL 9) and its output survive `kill -9`; QUEUED stays QUEUED and can be cancelled after a restart; a second crash changes nothing; ids continue; `jobs.log` lives in the folder the server was started from. |
| `tests/crash.sh [rounds]` | Repeated `kill -9` of the server: no printed id is lost or issued twice. |
| `tests/stress.sh [scale]` | Hard stress test: one server, two workers (K=1, K=3). 200 jobs from 20 clients at once (each job must return its own output), timeouts + failures + cancels + big outputs together, 20 silent connections, hygiene after the storm, and a worker lost under load. `bash tests/stress.sh 3` triples it. |
| `tests/extra.sh` | Cases outside the spec: 1 MB output, no final newline, quotes and pipes, bad arguments, two workers, half-written `jobs.log` line. |
| `tests/lib.sh` | Shared helpers, used by all the scripts above. |
| `docs/failures.md` | The bug diary: symptom, log lines, cause, fix, and the test that now catches it. One entry so far (a race in `crash.sh`), log lines not filled in yet. |

### Results on the real code (18 Dec 2026)

| Script | Result | Numbers |
|---|---|---|
| `selfcheck.sh` | 13/13 PASS | rows 1 to 13 of the spec |
| `durability.sh` | 5/5 PASS | server log: `recovered 8 jobs from jobs.log (20 lines applied, 0 skipped, 0 requeued)` |
| `crash.sh` | 2/2 PASS | over the default 20 `kill -9` restarts, no printed id lost, none issued twice |
| `stress.sh` | 5/5 PASS | 200 jobs; also 600 jobs (`stress.sh 3`), twice |
| `extra.sh` | 10/10 PASS | fetch returns the first 65536 bytes of a 1 MB output: our output limit |
| `hygiene.sh` | 3/3 PASS | open descriptors: server 6 -> 6, worker 4 -> 4 after 100 jobs; 0 zombies |
| `load8.sh` | 1/1 PASS | 8 different ids, far inside the 2 s limit |

The tests also fail when they should. We planted bugs in copies of the code and ran the tests again:

| Planted bug | Caught by |
|---|---|
| server does not replay `jobs.log` at start | `durability.sh` rows 2, 3, 4 (and `selfcheck.sh` row 13, `crash.sh`) |
| worker reports a timeout as something else | `stress.sh` part 2, `selfcheck.sh` row 4 |
| killed job reported as `DONE 0` | `selfcheck.sh` rows 4 and 12 |
| server leaks one socket per client | `selfcheck.sh` row 11 |
| server serves one client at a time | `selfcheck.sh` rows 2 to 9 |

Before the upload: run `bash tests/selfcheck.sh` on a fresh clone of the exact upload commit and keep `tests/logs/selfcheck.txt`.

Nothing in `tests/` reads our C code. The scripts use the command line from Details 1 §5, plus the two start lines fixed by Details 1 §5.2: `server: listening on port <port>` and `worker: connected to <host>:<port>, K=<K>`. Changes inside `server.c` or `worker.c` need no test changes as long as those two lines stay the same.

Protocol: "Protocol and client" above. Real bugs: docs/failures.md.
