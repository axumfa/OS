#!/usr/bin/env bash
# tests/crash.sh - kill -9 the server many times; no printed id may be lost.
#
#     bash tests/crash.sh          # 20 rounds
#     bash tests/crash.sh 5        # 5 rounds (quicker)
#
# The Part 2 rule (Details 2 §2): "Once the client has printed a job id,
# that job is never lost, even if the server is killed with kill -9 at any
# moment and started again on the same port."
#
# Every round:
#   1. start server + worker
#   2. a client loop keeps submitting "echo ..." jobs and writes every id it
#      got into a file
#   3. after a random short time: kill -9 the server (the crash), stop the worker
# At the end: start them one last time and check EVERY id we ever printed:
#   - it is still known (not UNKNOWN) and reaches DONE 0
#   - no id was given out twice

source "$(dirname "$0")/lib.sh"
ROUNDS=${1:-20}
IDS="$LOG/crash-ids.txt"

build          # make sure ./server, ./worker, ./client are up to date
port_is_free
rm -f jobs.log
: >"$IDS"                                   # empty the id list

for ((r = 1; r <= ROUNDS; r++)); do
    start_server server-crash || { echo "round $r: server did not start, see $LOG/server-crash.log"; exit 1; }
    start_worker 1 worker-crash

    # The submit loop runs in the background (&) while we prepare the crash.
    (
        # Keep submitting until the server is gone, so the kill -9 really
        # lands in the middle of the submits. (Max 300, so it can never run forever.)
        for ((i = 1; i <= 300; i++)); do
            id=$(timeout 2 ./client "$HOST" "$PORT" submit "echo r$r-$i" 10 2>/dev/null | head -n 1)
            if is_id "$id"; then
                echo "$id" >>"$IDS"          # keep only ids that were really printed
            elif ! is_alive "$SPID"; then
                break                        # no answer and the server is dead: round over
            fi
        done
    ) &
    LOOP=$!

    sleep "0.$((RANDOM % 9 + 1))"            # wait a random 0.1 .. 0.9 s
    kill -9 "$SPID"; wait_exit "$SPID" 2      # the crash
    stop "$WPID"; WPID=""
    wait "$LOOP"                              # its remaining submits fail fast (no server)
    echo "round $r: $(wc -l <"$IDS" | tr -d ' ') ids printed so far"
done

# Last start: now everything must come back from jobs.log.
start_server server-crash-final
start_worker 2 worker-crash-final

row_start "no id was issued twice"
DUPS=$(sort "$IDS" | uniq -d)
expect "$(echo -n "$DUPS" | grep -c .)" 0 "number of ids printed more than once (first ones: $(echo $DUPS | cut -d' ' -f1-10))"
row_end

row_start "every printed id survived the crashes and finished"
expect_true "at least one id was printed" test -s "$IDS"
LAST=$(sort -t- -k2 -n "$IDS" | tail -n 1)  # the newest id
wait_state "$LAST" "DONE 0" 60               # when the newest is done, all should be
BAD=""                                       # ids that are not DONE 0
for id in $(sort -u "$IDS"); do
    [ "$(status_of "$id")" = "$id DONE 0" ] || BAD+="$id "
done
expect "$(echo -n "$BAD" | wc -w | tr -d ' ')" 0 "number of ids lost or not DONE 0 (first ones: $(echo $BAD | cut -d' ' -f1-10), see: ./client 127.0.0.1 $PORT status <id>)"
row_end

summary
