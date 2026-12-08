# The protocol

Owner: Protocol and client.

## Framing (applies to every connection)

- TCP. **One message = one line of text ending in `\n`.** No line contains another `\n`.
- Lines are at most 4096 bytes including the `\n` (`PROTO_LINE` in `src/proto.h`).
- One `write()` is not one `read()`. Lines are **always** read with `recv_line()` from `src/proto.c`, which loops until `\n`.
- **The one exception is a job's output** (in `FETCH` answers and in `REPORT`). The header line ends with the length `N`, and **exactly N raw bytes** follow, read with `recv_exact()`. The output may contain any bytes, newlines included, and may end without a newline. Its end is known from `N`, not from a marker.
- If the other side closes **in the middle of a line**, `recv_line()` returns -1 and the half line is thrown away. A half message is **never** acted on: no job is created from a torn `SUBMIT`.
- Commands are the **last field** of their line: the receiver takes the rest of the line after the fixed fields, so spaces and quotes inside a command need no escaping.

## Client ↔ server (one request, one answer, then the server closes)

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

Examples: `SUBMIT 10 0 echo hello` → `0 T12-7`. `STATUS T12-7` → `0 T12-7 DONE 0`.

- `<timeout>` is whole seconds, ≥ 1. `<priority>` is 0–9 (the client sends 0 when none is given).
- Ids are `T<team>-<n>`, for example `T12-7`.
- Client-side exit codes that never come from the server: **3** = cannot connect (`client: cannot connect to <host>:<port>` on stderr) or the connection broke before a full answer; **4** = wrong usage.

## Worker ↔ server (one long-lived connection, opened by the worker)

| Direction | Message | Meaning |
|---|---|---|
| worker → server | `HELLO <K>` | first message: "I run up to K jobs at once" |
| server → worker | `JOB <id> <timeout> <command>` | run this job (the server marks it RUNNING when it sends this) |
| server → worker | `CANCEL <id>` | kill this job; it ends as CANCELLED |
| worker → server | `REPORT <id> DONE <code> <N>` + N bytes | the job exited with this code; its output follows |
| worker → server | `REPORT <id> KILLED TIMEOUT <N>` + N bytes | killed by the worker's timer |
| worker → server | `REPORT <id> KILLED SIGNAL <n> <N>` + N bytes | killed by signal n from someone else (or by SIGTERM shutdown: 9) |
| worker → server | `REPORT <id> CANCELLED <N>` + N bytes | killed because of a `CANCEL` |
| worker → server | `BYE` | the worker is leaving (SIGTERM); all its jobs were reported first |

- In every `REPORT`, the **last field of the header is N**, the number of output bytes that follow (0 if none).
- One `REPORT` frees one slot of that worker on the server.
- A line the receiver does not understand is ignored and logged. It never crashes the program.
