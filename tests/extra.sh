#!/usr/bin/env bash
# tests/extra.sh - cases the spec does not list, but an examiner can try live.
#
#     bash tests/extra.sh
#
# Each block below is one small test: what we do, and what must happen.

source "$(dirname "$0")/lib.sh"

build          # make sure ./server, ./worker, ./client are up to date
port_is_free
rm -f jobs.log
start_server server-extra || { echo "server did not start, see $LOG/server-extra.log"; exit 1; }
start_worker 1 worker-extra || { echo "worker did not start, see $LOG/worker-extra.log"; exit 1; }

# submit_and_wait "<command>" -> submits with timeout 10, waits until it is
# finished (any final state), and leaves the id in $ID.
submit_and_wait() {
    ID=$(C submit "$1" 10 2>/dev/null | head -n 1)
    remember_prefix "$ID"
    local i
    for ((i = 0; i < 50; i++)); do                 # max 10 s
        case "$(status_of "$ID")" in *DONE*|*KILLED*|*CANCELLED*) return 0 ;; esac
        sleep 0.2
    done
    return 1
}

# ---------------------------------------------------------------------------
row_start "big output (1 MB): fetch does not hang and returns at least 64 KiB"
# If the worker reads the pipe only after wait(), a big output fills the pipe,
# the job blocks forever, and this test catches it.
submit_and_wait "yes x | head -c 1048576"
expect "$(status_of "$ID")" "$ID DONE 0" "status"
C fetch "$ID" >"$LOG/big.out" 2>/dev/null
SIZE=$(wc -c <"$LOG/big.out" | tr -d ' ')
echo "      fetched $SIZE bytes (the spec needs at least 65536; write our limit in the report)"
expect_true "at least 65536 bytes (got $SIZE)" [ "$SIZE" -ge 65536 ]
row_end

# ---------------------------------------------------------------------------
row_start "output without a final newline: fetch adds nothing"
submit_and_wait "printf abc"
C fetch "$ID" >"$LOG/abc.out" 2>/dev/null
expect "$(od -An -c "$LOG/abc.out" | tr -s ' ')" " a b c" "fetched bytes (od -c)"
row_end

# ---------------------------------------------------------------------------
row_start "quotes and pipes go through sh -c untouched"
submit_and_wait 'echo "a b" | wc -c'
run C fetch "$ID"; expect "$(echo "$FIRST" | tr -d ' ')" "4" "output of: echo \"a b\" | wc -c"
submit_and_wait 'false || echo ok'
run C fetch "$ID"; expect "$FIRST" "ok" "output of: false || echo ok"
row_end

# ---------------------------------------------------------------------------
row_start "cancel a finished job: ALREADY FINISHED, exit 1"
submit_and_wait "echo done"
run C cancel "$ID"
expect "$FIRST" "$ID ALREADY FINISHED" "cancel answer"
expect "$RC" 1 "exit code"
row_end

# ---------------------------------------------------------------------------
row_start "fetch an unfinished job: nothing on stdout, NOT FINISHED on stderr, exit 1"
ID=$(C submit "sleep 3" 10 2>/dev/null | head -n 1)
run C fetch "$ID"
expect "$OUT" "" "standard output"
expect "$ERR" "$ID NOT FINISHED" "standard error"
expect "$RC" 1 "exit code"
wait_state "$ID" "DONE 0" 6
row_end

# ---------------------------------------------------------------------------
row_start "unknown id: UNKNOWN and exit 2 for every verb"
for VERB in status cancel fetch; do
    run C "$VERB" "$PREFIX-99999"
    expect "$FIRST" "$PREFIX-99999 UNKNOWN" "$VERB answer"
    expect "$RC" 2 "$VERB exit code"
done
row_end

# ---------------------------------------------------------------------------
row_start "bad arguments are refused with exit 4 (README protocol: 4 = wrong usage)"
# timeout must be at least 1, priority must be 0-9, a command must be given.
# The client checks these itself, before it even connects.
run C submit "echo bad" 0;     expect "$RC" 4 "exit code for timeout 0"
run C submit "echo bad" 10 10; expect "$RC" 4 "exit code for priority 10"
run C submit "" 10;            expect "$RC" 4 "exit code for an empty command"
run C submit;                  expect "$RC" 4 "exit code for a missing command"
run C dance T1-1;              expect "$RC" 4 "exit code for an unknown verb"
row_end

# ---------------------------------------------------------------------------
row_start "client to a closed port: exit 3 and the right message"
run timeout 5 ./client "$HOST" 1 status T1-1          # nothing listens on port 1
expect "$RC" 3 "exit code"
expect "$ERR" "client: cannot connect to $HOST:1" "standard error"
row_end

# ---------------------------------------------------------------------------
row_start "two workers, K=1 and K=2: never more than 3 jobs at once"
W1=$WPID                             # remember the first worker
start_worker 2 worker-extra-k2       # a second worker (WPID now points to this one)
WPID2=$WPID
for i in 1 2 3 4 5 6; do LASTID=$(C submit "sleep 2" 10 2>/dev/null | head -n 1); done
MAX=0
for ((i = 0; i < 20; i++)); do                    # watch for 10 s
    N=$(count_process "sleep 2"); [ "$N" -gt "$MAX" ] && MAX=$N
    sleep 0.5
done
echo "      most 'sleep 2' running at once: $MAX"
expect_true "never more than 3 at once (saw $MAX)" [ "$MAX" -le 3 ]
expect_true "both workers were used: 3 at once at some moment (saw $MAX)" [ "$MAX" -ge 3 ]
expect_true "last job DONE 0" wait_state "$LASTID" "DONE 0" 10
stop "$WPID2"; WPID=$W1             # back to the first worker only
row_end

# ---------------------------------------------------------------------------
row_start "half-written last line in jobs.log: the server still starts"
# A server killed while writing leaves half a line. journal_open must cut it off.
ID=$(C submit "echo keep" 10 2>/dev/null | head -n 1)
wait_state "$ID" "DONE 0" 5
kill -9 "$SPID"; wait_exit "$SPID" 2
printf 'SUBMIT %s-12345 10 0 echo hal' "$PREFIX" >>jobs.log    # no \n at the end
expect_true "server starts again" start_server server-extra-halfline
expect "$(status_of "$ID")" "$ID DONE 0" "old job after restart"
run C fetch "$ID"; expect "$FIRST" "keep" "old job output after restart"
row_end

summary
