# OS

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

