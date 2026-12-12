# Code walkthrough, branch `durability-recovery`

This file explains every source file on the branch and what each function in it does.
It is documentation only. No source file was changed.

## Files at a glance

| File | Who wrote it | Role |
|------|--------------|------|
| `jobs.h` | team (Role 4) | Public API of the job table: types, constants, function prototypes |
| `jobs.c` | team (Role 4) | Job table, state machine, journal writing, crash recovery, output files |
| `journal.h` | professor (use unchanged) | Append-only, fsync'd log file: write lines, read them back |
| `whatever/journal.h` | professor | Identical copy of `journal.h` (checked with `diff`) |
| `whatever/net.h` | professor | TCP helpers: listen, accept, connect, read one line |
| `whatever/shared_mem.h` | professor | `mmap` shared memory that survives `fork()` |
| `plans/*.pdf` | course | Six role plans (protocol, scheduler, worker, durability, operations, testing) |
| `README.md` | team | Placeholder ("# OS / test") |

There is no `server.c`, `Makefile` or `main()` on this branch yet, so `jobs.c` cannot be built into a program alone. It is meant to be linked into the server written by the other roles.

---

## `jobs.h`: the interface

### Constants

| Name | Value | Meaning |
|------|-------|---------|
| `TEAM_PREFIX` | `"T12-"` | Start of every job id (`T12-1`, `T12-2`, ...). Can be overridden at compile time with `-DTEAM_PREFIX=...` |
| `JOURNAL_PATH` | `"jobs.log"` | Journal file name |
| `OUT_DIR` | `"out"` | Folder where each job's output is saved, as `out/<id>` |
| `CMD_MAX` | `3900` | Longest command accepted. Keeps a whole `SUBMIT` line under `JOURNAL_LINE` (4096) |

### `jstate_t`: job states

`QUEUED`, `RUNNING`, `DONE`, `KILLED_TIMEOUT`, `KILLED_SIGNAL`, `CANCELLED`.
The last four are **final**: once a job reaches one, it never changes again.

### `job_t`: one job

| Field | Meaning |
|-------|---------|
| `id[16]` | Text id, e.g. `"T12-7"` |
| `num` | The number part, `7`. Also its index in the table |
| `cmd` | The shell command (heap copy) |
| `timeout` | Seconds allowed (≥ 1) |
| `prio` | Priority 0–9 |
| `state` | Current `jstate_t` |
| `code` | Exit code for `DONE`, signal number for `KILLED_SIGNAL`, else 0 |
| `worker` | Worker currently holding the job, `-1` if none. In memory only, never journalled |
| `queued_at` | Monotonic time it entered the queue. The scheduler can use it for aging |

### Cancel results

`CANCEL_OK = 0`, `CANCEL_FINISHED = 1` (already final), `CANCEL_UNKNOWN = 2` (no such id), `CANCEL_ERROR = 3` (journal write failed).

### Locking rule

`table_lock` is a global mutex. Only `server.c` locks it. Every function below must be called with the lock held, **except** `jobs_recover` (called once before the server starts listening) and `job_save_output` (only touches files, not the table).

---

## `jobs.c`: the implementation

### Design rules (from the file's header comment)

1. **Write-ahead.** Every change is first turned into a text line, written to disk with `journal_append()`, and only then applied to memory with `apply()`.
2. `apply()` never writes to the journal. Recovery at startup is just "call `apply()` on every line."
3. Final states never change.
4. `jobs[]` is an array of **pointers**. Each `job_t` is `malloc`'d once and never moves, so pointers handed out stay valid even when the array grows.

### Module-level state

| Variable | Meaning |
|----------|---------|
| `table_lock` | The mutex declared in `jobs.h` |
| `jobs` | `jobs[n]` is job number `n`; `NULL` if never issued. Index 0 is unused |
| `cap` | Number of slots allocated |
| `count` | Highest job number issued so far. The next job gets `count + 1` |
| `jfd` | Journal file descriptor for appending; `-1` until `jobs_recover` opens it |

### Journal line formats

```
SUBMIT <id> <timeout> <prio> <command with spaces>
STATE <id> QUEUED | RUNNING | DONE <code> | KILLED TIMEOUT | KILLED SIGNAL <sig> | CANCELLED
```

### Private helpers (`static`)

**`now_mono()`**
Returns the current `CLOCK_MONOTONIC` time as seconds (a `double`). Used for `queued_at`. Monotonic means it is not affected by changes to the wall clock.

**`is_final(s)`**
True if `s` is `DONE`, `KILLED_TIMEOUT`, `KILLED_SIGNAL` or `CANCELLED`.

**`allowed(from, to)`**
The state machine. Allowed moves:
- `QUEUED → RUNNING` or `QUEUED → CANCELLED`
- `RUNNING → QUEUED` (worker died) or `RUNNING → any final state`
- Nothing out of a final state.

**`parse_num(id)`**
Turns `"T12-7"` into `7`. Rejects anything without the exact prefix, with a leading zero (`T12-07`), trailing junk, overflow, or a number over 1,000,000,000. Returns `-1` on failure. Doesn't read the table, so it is safe without the lock.

**`ensure_cap(n)`**
Makes sure `jobs[n]` exists. Starts at 64 slots and doubles until big enough, zero-filling new slots. If `realloc` fails, the old array is untouched and it returns `-1`.

**`state_words(s, code, buf, n)`**
Writes the text form of a state into `buf`: `"QUEUED"`, `"DONE 0"`, `"KILLED SIGNAL 9"`, etc. Used both for journal lines and for status replies to clients.

**`parse_state(w, &s, &code)`**
The reverse of `state_words`. Parses `"KILLED SIGNAL 9"` into `KILLED_SIGNAL, 9`. Uses `%n` to make sure nothing follows the number. Returns `0` or `-1`.

**`apply(line)`**: the only code that changes the table
- For a `SUBMIT` line: checks the id is valid and not a duplicate, `calloc`s a `job_t`, copies the command (everything after the prio and one space, inner spaces kept), sets state `QUEUED`, worker `-1`, `queued_at` = now, stores it in `jobs[n]` and raises `count` if needed.
- For a `STATE` line: finds the job, parses the state, sets `state` and `code`. If the new state is `QUEUED`, it also clears the worker and restarts `queued_at`.
- Anything else: skipped, returns `-1`.

It does **not** call `allowed()`. The journal is trusted to contain only moves that were already checked when they were written.

**`set_state(j, s, code)`**: the one function that changes a state at runtime
1. Refuses if `allowed(j->state, s)` is false.
2. Builds `"STATE <id> <words>"`.
3. `journal_append` it. If the disk write fails, nothing changes and it returns `-1`.
4. `apply` the same line.

### Public API (declared in `jobs.h`)

**`jobs_recover(path)`**: called once at startup, before `listen`
1. **Replay.** Reads the journal line by line and `apply()`s each one, counting applied and skipped lines. `jfd` is still `-1`, so nothing gets written during replay.
2. **Requeue.** Any job left `RUNNING` (the server died while it ran) is set back to `QUEUED`, in memory only. This isn't journalled: after another crash, replay would requeue it again anyway.
3. **Output folder.** Creates `out/` if it doesn't exist.
4. **Open for append.** `journal_open()` also cuts off a half-written last line.
5. Prints `server: recovered N jobs from jobs.log (A lines applied, S skipped, R requeued)`.

Returns `0`, or `-1` if the folder or the journal can't be opened.

**`job_submit(cmd, timeout, prio)`**
Validates input: command not empty, no `\n`, at most `CMD_MAX` chars, `timeout ≥ 1`, `0 ≤ prio ≤ 9`. Picks id number `count + 1`, grows the array **before** journalling (so a journalled job can't fail to fit in the table), writes the `SUBMIT` line, applies it, and returns the new id string (owned by the table). Returns `NULL` on any failure.

**`job_find(id)`**
Parses the id and returns the `job_t *`, or `NULL` if the id is malformed or unknown.

**`job_status(id, out, n)`**
Writes `"<id> <state words>"` (e.g. `"T12-7 DONE 0"`) into `out`. Returns `0`, or `-1` if the job is unknown.

**`job_cancel(id, &running_on)`**
- Unknown id → `CANCEL_UNKNOWN`.
- Already final → `CANCEL_FINISHED`.
- Otherwise journals `CANCELLED`. If the job was running, `*running_on` is set to its worker so the server can kill it. The worker stays recorded on the job until that worker reports back, so its slot is freed exactly once.
- Journal failure → `CANCEL_ERROR`.

**`job_start(j, worker)`**
Called by the scheduler when it hands a job to a worker. Only works on a `QUEUED` job. Journals `RUNNING`, then records `j->worker = worker`. Returns `0` or `-1`.

**`job_save_output(id, data, n)`**: safe to call without the lock
Saves a job's output to `out/<id>` crash-safely:
1. Writes everything to `out/<id>.tmp` (retrying on `EINTR`).
2. `fsync` the file.
3. `rename` the tmp file to the real name. This is atomic: readers see either the old file or the complete new one.
4. `fsync` the `out/` directory so the rename itself survives a crash.

On any error it removes the tmp file and returns `-1`. Only well-formed ids are accepted, so a client can't use it to write to arbitrary paths.

**`job_report(worker, id, result)`**
Called when a worker sends back a result such as `"DONE 0"`.
- If the job doesn't exist or isn't assigned to this worker, it's a stale or duplicate report: returns `0` and does nothing.
- If `result` parses as a final state and the job is still `RUNNING`, it journals that state. If the job is already final (e.g. it was cancelled while running), the report is ignored.
- In all accepted cases, `j->worker = -1` frees the worker's slot. Returns `1`.

**`jobs_worker_gone(worker)`**
Called when a worker process dies or disconnects. For every job held by that worker: if it was `RUNNING`, journals `QUEUED` so it runs again; in every case, clears `worker`, which covers cancelled jobs that were still waiting for this worker's report.

**`job_output_path(id, path, n)`**
For an output request: `-1` if unknown, `1` if the job hasn't finished yet, `0` with `path = "out/<id>"` if it has.

**`jobs_count()`** / **`jobs_at(i)`**
Let other code (scheduler, status listing) loop over the table: `for (i = 1; i <= jobs_count(); i++) { job_t *j = jobs_at(i); if (j) ... }`. `jobs_at` returns `NULL` for out-of-range indexes or gaps.

---

## `journal.h` (and its copy `whatever/journal.h`)

Professor's file. The comment says to use it unchanged.

**`journal_open(path)`**
Opens or creates the file with `O_APPEND`, so every write lands at the end. Then walks backward from the end to the last `\n` and `ftruncate`s there, which removes a torn last line left by a crash so the next line doesn't get glued onto it. Returns an fd or `-1`.

**`journal_append(fd, line)`**
Rejects empty lines, lines that are too long, or lines containing `\n`. Adds a `\n`, writes the whole line with **one** `write()` so two writers can't interleave, then `fsync`s so it is physically on disk before returning. Returns `0` if safe, `-1` otherwise.

**`journal_read_open(path)`**
Plain `open(O_RDONLY)`. Returns `-1` if no journal exists yet. That just means a first start, not an error.

**`journal_next(fd, line, size)`**
Reads one byte at a time until `\n`. Returns `1` with the line (without `\n`), or `0` at end of file. A final line with no `\n` is treated as torn and dropped. Lines longer than `size` are truncated, not lost. Safe to call with `fd == -1` (returns `0`).

**`journal_read_close(fd)`**
Closes the fd if it is valid.

---

## `whatever/net.h`

Professor's networking helpers. Every error prints a message and **exits the process**.

**`server_listen(port)`**
Creates a TCP socket, sets `SO_REUSEADDR` (so you can restart on the same port immediately), binds to all interfaces on `port`, and listens with a backlog of 16. Returns the listening fd.

**`server_accept(listen_fd)`**
Blocks until a client connects and returns a new fd for that connection.

**`client_connect(host, port)`**
Resolves `host` with `getaddrinfo` (IPv4), creates a socket, connects, and returns the fd.

**`read_line(fd, buf, size)`**
Reads one byte at a time up to `\n` (removed). Returns the line length, `1` for an empty line (so it is not confused with EOF), or `0` when the peer closed the connection.

## `whatever/shared_mem.h`

**`shared_alloc(size)`**
`mmap` with `MAP_SHARED | MAP_ANONYMOUS`. If called **before** `fork()`, parent and children see the same memory. Exits on failure.

---

## How the pieces fit (expected flow)

```
startup:   jobs_recover("jobs.log")  → replay, requeue RUNNING, mkdir out/, open journal
client:    SUBMIT  → lock → job_submit()                         → unlock → send id
scheduler: lock → pick a QUEUED job via jobs_at() → job_start(j, w) → unlock → send to worker
worker:    result  → job_save_output(id, ...)  (no lock)
                   → lock → job_report(w, id, "DONE 0")          → unlock
client:    STATUS  → lock → job_status()                         → unlock
client:    CANCEL  → lock → job_cancel() → if running_on ≥ 0, kill that worker's job
worker dies        → lock → jobs_worker_gone(w)                  → unlock
```

## Things noticed while reading (not changed)

These are notes only. Nothing was modified.

1. **`job_report` with an unparseable or non-final result.** If `result` doesn't parse as a final state (e.g. garbage or `"RUNNING"`), the job stays `RUNNING` but `worker` is still set to `-1`. After that, `jobs_worker_gone` won't find it, so the job can stay `RUNNING` until the next restart's recovery requeues it.
2. **`apply()` doesn't check `allowed()` during replay.** That is by design (rule 2), but a hand-edited or corrupted journal could put a job into an impossible state.
3. **The header comment says `src/jobs.c`,** but the file is at the repo root, next to `journal.h`. That matters once a `Makefile` exists.
4. **`journal.h` exists twice** (root and `whatever/`), identical today. If one gets edited, they could drift apart.
5. **No upper bound on `timeout`** in `job_submit`. Any positive `int` is accepted.
6. **`job_find` and friends depend on `count`,** not on `jobs[n] != NULL`. That's fine because `apply` always sets `jobs[n]` when it raises `count`, but it is worth keeping true if the code changes.
