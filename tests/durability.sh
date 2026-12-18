#!/usr/bin/env bash
# tests/durability.sh - Part 2 (Details 2): the server must remember its jobs.
#
#     bash tests/durability.sh
#
# Row 13 checks one crash with DONE, RUNNING and QUEUED jobs.
# This script checks the rest of Details 2 §2:
#   1. "write first, then answer": the journal line is in jobs.log BEFORE
#      the client prints the id
#   2. every kind of FINAL state survives kill -9 (DONE 3, KILLED TIMEOUT,
#      CANCELLED, KILLED SIGNAL 9), and fetch gives the same bytes afterwards
#   3. a QUEUED job stays QUEUED after a restart, can be cancelled then,
#      and a SECOND crash (replaying the journal twice) changes nothing
#   4. new ids continue after the old ones (an id is never issued twice)
#   5. jobs.log is written in the folder the server was STARTED FROM,
#      and without a jobs.log there the server starts with an empty table

source "$(dirname "$0")/lib.sh"

build
port_is_free
rm -f jobs.log
rm -rf out                     # old job outputs (server output folder, not in git)

# crash_and_restart <log name>: kill -9 the server, start it again
crash_and_restart() {
    kill -9 "$SPID"; wait_exit "$SPID" 2
    start_server "$1"
}

start_server server-dur1 || { echo "server did not start, see $LOG/server-dur1.log"; exit 1; }
start_worker 1 worker-dur1 || { echo "worker did not start"; exit 1; }

# --- make one job of every final kind ------------------------------------
A_DONE=$(C submit "echo durable" 10 2>/dev/null | head -n 1);   wait_state "$A_DONE" "DONE 0" 5
remember_prefix "$A_DONE"
A_EXIT=$(C submit "exit 3" 10 2>/dev/null | head -n 1);          wait_state "$A_EXIT" "DONE 3" 5
A_BYTES=$(C submit "printf 'x\ny'" 10 2>/dev/null | head -n 1);  wait_state "$A_BYTES" "DONE 0" 5
A_TIME=$(C submit "sleep 100" 1 2>/dev/null | head -n 1);        wait_state "$A_TIME" "KILLED TIMEOUT" 5
A_CANC=$(C submit "sleep 30" 60 2>/dev/null | head -n 1);        sleep 1
C cancel "$A_CANC" >/dev/null 2>&1;                              wait_state "$A_CANC" "CANCELLED" 3
A_SIG=$(C submit "sleep 30" 60 2>/dev/null | head -n 1);         sleep 1
kill -TERM "$WPID"; wait_exit "$WPID" 2; WPID=""                 # worker leaves: job becomes KILLED SIGNAL 9
wait_state "$A_SIG" "KILLED SIGNAL 9" 3

FINALS="$A_DONE $A_EXIT $A_BYTES $A_TIME $A_CANC $A_SIG"
declare -A BEFORE                                                  # id -> status line before the crash
for id in $FINALS; do BEFORE[$id]=$(status_of "$id"); done
C fetch "$A_DONE"  >"$LOG/dur-done.before"  2>/dev/null
C fetch "$A_BYTES" >"$LOG/dur-bytes.before" 2>/dev/null

# --- no worker now, so these two stay QUEUED -----------------------------
Q_RUN=$(C submit "echo queued" 10 2>/dev/null | head -n 1)
row_start "1. write first, then answer: the id is in jobs.log when the client prints it"
expect_true "jobs.log exists in the start folder" test -f jobs.log
expect_true "a line with $Q_RUN is in jobs.log right after the submit answered" grep -q -- "$Q_RUN" jobs.log
row_end
Q_CANC=$(C submit "echo never" 10 2>/dev/null | head -n 1)

# --- crash 1 --------------------------------------------------------------
crash_and_restart server-dur2

row_start "2. every final state and its output survive kill -9"
for id in $FINALS; do
    expect "$(status_of "$id")" "${BEFORE[$id]}" "status of $id after the crash"
done
expect "${BEFORE[$A_EXIT]} | ${BEFORE[$A_TIME]} | ${BEFORE[$A_CANC]} | ${BEFORE[$A_SIG]}" \
       "$A_EXIT DONE 3 | $A_TIME KILLED TIMEOUT | $A_CANC CANCELLED | $A_SIG KILLED SIGNAL 9" "the states before the crash"
C fetch "$A_DONE"  >"$LOG/dur-done.after"  2>/dev/null
C fetch "$A_BYTES" >"$LOG/dur-bytes.after" 2>/dev/null
expect_true "fetch of $A_DONE gives the same bytes as before (cmp)"  cmp -s "$LOG/dur-done.before"  "$LOG/dur-done.after"
expect_true "fetch of $A_BYTES gives the same bytes as before (cmp)" cmp -s "$LOG/dur-bytes.before" "$LOG/dur-bytes.after"
expect "$(od -An -c "$LOG/dur-bytes.after" | tr -s ' ')" " x \\n y" "bytes of printf 'x\\ny' (no newline added)"
row_end

row_start "3. QUEUED stays QUEUED, cancel after a restart, a second crash changes nothing"
expect "$(status_of "$Q_RUN")"  "$Q_RUN QUEUED"  "status of a queued job after the crash"
expect "$(status_of "$Q_CANC")" "$Q_CANC QUEUED" "status of the other queued job"
run C cancel "$Q_CANC"; expect "$FIRST" "$Q_CANC CANCELLED" "cancel after the restart"

crash_and_restart server-dur3                                      # crash 2: the journal is replayed again
for id in $FINALS; do
    expect "$(status_of "$id")" "${BEFORE[$id]}" "status of $id after the second crash"
done
expect "$(status_of "$Q_CANC")" "$Q_CANC CANCELLED" "cancel survives the second crash"
expect "$(status_of "$Q_RUN")"  "$Q_RUN QUEUED"     "queued job still QUEUED after the second crash"

start_worker 1 worker-dur3                                         # now a worker comes back
expect_true "the queued job runs: $Q_RUN DONE 0" wait_state "$Q_RUN" "DONE 0" 10
run C fetch "$Q_RUN"; expect "$FIRST" "queued" "its output"
sleep 1
expect "$(status_of "$Q_CANC")" "$Q_CANC CANCELLED" "the cancelled job never ran"
row_end

row_start "4. new ids continue after the old ones"
NEW=$(C submit "echo new" 10 2>/dev/null | head -n 1)
expect_true "new id ($NEW) is a real id" is_id "$NEW"
expect_true "new id ($NEW) is after the last old one ($Q_CANC)" [ "$(id_number "$NEW")" -gt "$(id_number "$Q_CANC")" ]
row_end

# --- jobs.log belongs to the folder the server is started from ------------
stop "$WPID"; WPID=""
stop "$SPID"; SPID=""
ROOT_LINES=$(wc -l <jobs.log | tr -d ' ')
DIR=$(mktemp -d)                                                   # a new, empty folder
( cd "$DIR" && exec "$OLDPWD/server" "$PORT" ) >"$LOG/server-dur-dir.log" 2>&1 &
SPID=$!
row_start "5. jobs.log lives in the start folder; no jobs.log there = empty table"
expect_true "server started in another folder" wait_for "server: listening on port $PORT" "$LOG/server-dur-dir.log" 2
expect "$(status_of "$A_DONE")" "$A_DONE UNKNOWN" "an old job in a server with no jobs.log"
ID=$(C submit "echo here" 10 2>/dev/null | head -n 1)
expect "$(id_number "$ID")" 1 "first id of an empty table"
expect_true "jobs.log was created in the start folder ($DIR)" test -f "$DIR/jobs.log"
expect "$(wc -l <jobs.log | tr -d ' ')" "$ROOT_LINES" "lines in the repository's jobs.log (must not change)"
row_end
stop "$SPID"; SPID=""
rm -rf "$DIR"

summary
