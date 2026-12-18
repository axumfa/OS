#!/usr/bin/env bash
# tests/stress.sh - a HARD stress test: much more load than the spec asks for.
#
#     bash tests/stress.sh          # normal size  (about 2 minutes)
#     bash tests/stress.sh 2        # twice as many clients and jobs
#
# It starts one server and TWO workers (K=1 and K=3), then:
#   1. flood:   many clients submit at the same time; every id must be
#               different, every job DONE 0, and every job's output must be
#               ITS OWN output (catches jobs or outputs getting mixed up)
#   2. chaos:   timeouts, failing jobs, cancels and big outputs, all at once
#   3. silent:  20 connections that say nothing, while submits still work
#   4. hygiene: after all that, no zombies, no leaked descriptors,
#               no job processes left behind
#   5. worker lost under load: SIGTERM one worker while it runs jobs;
#               no job may stay RUNNING forever, the other worker goes on
#
# Where it breaks, look at tests/logs/server-stress.log and worker-stress-*.log.

source "$(dirname "$0")/lib.sh"
SCALE=${1:-1}                 # 1 = normal, 2 = double, ...
DIR="$LOG/stress"
rm -rf "$DIR"; mkdir -p "$DIR"

build
port_is_free
rm -f jobs.log

start_server server-stress || { echo "server did not start, see $LOG/server-stress.log"; exit 1; }
start_worker 1 worker-stress-k1 || { echo "worker K=1 did not start"; exit 1; }
W1=$WPID
start_worker 3 worker-stress-k3 || { echo "worker K=3 did not start"; exit 1; }
W3=$WPID
# When the script ends, stop BOTH workers (lib.sh's cleanup knows only one).
trap 'stop "$W1"; stop "$W3"; cleanup' EXIT
sleep 0.5

# Numbers BEFORE the storm, compared in part 4.
S_FD=$(fd_count "$SPID"); W1_FD=$(fd_count "$W1"); W3_FD=$(fd_count "$W3")

# ---------------------------------------------------------------------------
CLIENTS=$((20 * SCALE)); PER=10; TOTAL=$((CLIENTS * PER))
row_start "1. flood: $CLIENTS clients x $PER jobs at the same time ($TOTAL jobs)"
pids=()
for ((c = 1; c <= CLIENTS; c++)); do
    (   # each client: submit PER jobs one after another, write "id text" lines
        for ((j = 1; j <= PER; j++)); do
            id=$(C submit "echo flood-$c-$j" 10 2>/dev/null | head -n 1)
            echo "$id flood-$c-$j"
        done >"$DIR/flood-$c"
    ) &
    pids+=($!)
done
wait "${pids[@]}"                                  # wait for the clients only
cat "$DIR"/flood-* >"$DIR/flood-all"
GOOD=$(awk '$1 ~ /^T[0-9]+-[0-9]+$/' "$DIR/flood-all" | wc -l | tr -d ' ')
UNIQ=$(awk '{print $1}' "$DIR/flood-all" | grep -E '^T[0-9]+-[0-9]+$' | sort -u | wc -l | tr -d ' ')
expect "$GOOD" "$TOTAL" "submits that got an id"
expect "$UNIQ" "$TOTAL" "different ids (same id twice = two jobs share one id)"
remember_prefix "$(head -n 1 "$DIR/flood-all" | cut -d' ' -f1)"

wait_all_state "$(awk '{print $1}' "$DIR/flood-all")" "DONE 0" $((60 * SCALE))
expect_true "all $TOTAL jobs DONE 0 within $((60 * SCALE)) s (not yet: $(echo $NOT_OK | wc -w | tr -d ' '), e.g. $(show_states "$NOT_OK"))" [ -z "$NOT_OK" ]

# Each job must return ITS OWN text: a mix-up of outputs is caught here.
WRONG=""
while read -r id text; do
    [ "$(C fetch "$id" 2>/dev/null)" = "$text" ] || WRONG+="$id "
done <"$DIR/flood-all"
expect "$(echo $WRONG | wc -w | tr -d ' ')" 0 "jobs whose fetch is not their own output (e.g. $(echo $WRONG | cut -d' ' -f1-5))"
row_end

# ---------------------------------------------------------------------------
N=$((5 * SCALE))
row_start "2. chaos: timeouts, failures, cancels and big outputs together ($((N * 4)) jobs)"
: >"$DIR/timeout"; : >"$DIR/fail"; : >"$DIR/cancel"; : >"$DIR/big"
pids=()
for ((i = 1; i <= N; i++)); do
    ( C submit "sleep 5" 1                  2>/dev/null | head -n 1 >>"$DIR/timeout" ) & pids+=($!)
    ( C submit "exit 7" 10                  2>/dev/null | head -n 1 >>"$DIR/fail" )    & pids+=($!)
    ( C submit "sleep 20" 60                2>/dev/null | head -n 1 >>"$DIR/cancel" )  & pids+=($!)
    ( C submit "yes big | head -c 300000" 10 2>/dev/null | head -n 1 >>"$DIR/big" )    & pids+=($!)
done
wait "${pids[@]}"
sleep 1
# Cancel every "sleep 20": some are RUNNING, some still QUEUED. Both must end CANCELLED.
for id in $(cat "$DIR/cancel"); do C cancel "$id" >/dev/null 2>&1 & done
wait_all_state "$(cat "$DIR/cancel")"  "CANCELLED"      30; expect "$NOT_OK" "" "not CANCELLED: $(show_states "$NOT_OK")"
wait_all_state "$(cat "$DIR/fail")"    "DONE 7"         30; expect "$NOT_OK" "" "not DONE 7: $(show_states "$NOT_OK")"
wait_all_state "$(cat "$DIR/timeout")" "KILLED TIMEOUT" 60; expect "$NOT_OK" "" "not KILLED TIMEOUT: $(show_states "$NOT_OK")"
wait_all_state "$(cat "$DIR/big")"     "DONE 0"         60; expect "$NOT_OK" "" "big output not DONE 0: $(show_states "$NOT_OK")"
for id in $(cat "$DIR/big"); do
    SIZE=$(C fetch "$id" 2>/dev/null | wc -c | tr -d ' ')
    expect_true "fetch of $id gives at least 65536 bytes (got $SIZE)" [ "$SIZE" -ge 65536 ]
done
expect_true "no cancelled 'sleep 20' still running" gone_within "sleep 20" 2
expect_true "no timed-out 'sleep 5' still running"  gone_within "sleep 5" 2
row_end

# ---------------------------------------------------------------------------
row_start "3. silent: 20 connections say nothing, submits still answer within 2 s"
HOLDERS=()
for i in $(seq 20); do
    ( sleep 20 | nc "$HOST" "$PORT" >/dev/null 2>&1 ) 2>/dev/null &   # 2>/dev/null: no "Terminated" message when we kill it
    HOLDERS+=($!)
done
sleep 1
IDS3=""
for i in 1 2 3 4 5; do
    run timeout 2 ./client "$HOST" "$PORT" submit "echo silent-$i" 10
    expect_true "submit $i answered within 2 s (exit $RC, got '$FIRST')" is_id "$FIRST"
    IDS3+="$FIRST "
done
wait_all_state "$IDS3" "DONE 0" 10; expect "$NOT_OK" "" "jobs not DONE 0 while 20 clients were silent"
for h in "${HOLDERS[@]}"; do pkill -P "$h" 2>/dev/null; kill "$h" 2>/dev/null; done
wait "${HOLDERS[@]}" 2>/dev/null
row_end

# ---------------------------------------------------------------------------
row_start "4. hygiene after the storm: no zombies, no leaks, nothing left running"
sleep 2                                            # let finished connections close
expect "$(zombies_of "$SPID")" 0 "zombies under the server"
expect "$(zombies_of "$W1")"   0 "zombies under worker K=1"
expect "$(zombies_of "$W3")"   0 "zombies under worker K=3"
echo "      fds  server: $S_FD -> $(fd_count "$SPID")   worker K=1: $W1_FD -> $(fd_count "$W1")   worker K=3: $W3_FD -> $(fd_count "$W3")"
expect "$(fd_count "$SPID")" "$S_FD"  "server open descriptors (before -> after)"
expect "$(fd_count "$W1")"   "$W1_FD" "worker K=1 open descriptors"
expect "$(fd_count "$W3")"   "$W3_FD" "worker K=3 open descriptors"
expect_true "no 'sleep 20' left" no_process "sleep 20"
expect_true "no 'sleep 5' left"  no_process "sleep 5"
row_end

# ---------------------------------------------------------------------------
row_start "5. worker lost under load: SIGTERM the K=3 worker while it runs jobs"
IDS5=""
for i in 1 2 3 4 5 6 7 8; do IDS5+="$(C submit "sleep 3" 10 2>/dev/null | head -n 1) "; done
sleep 1                                            # now both workers are busy
kill -TERM "$W3"
expect_true "worker K=3 exited within 2 s" wait_exit "$W3" 2
stop "$W3"
# Every job must END: DONE 0 (ran on K=1) or KILLED SIGNAL 9 (was on K=3).
# What must never happen: a job stuck in RUNNING or QUEUED forever.
STUCK=""
END=$((SECONDS + 40))
for id in $IDS5; do
    while :; do
        case "$(status_of "$id")" in
            "$id DONE 0"|"$id KILLED SIGNAL 9") break ;;
        esac
        [ "$SECONDS" -ge "$END" ] && { STUCK+="$id "; break; }
        sleep 0.5
    done
done
expect "$STUCK" "" "jobs that never ended: $(show_states "$STUCK")"
run C submit "echo still-alive" 10; ID=$FIRST
expect_true "the K=1 worker still takes new jobs" wait_state "$ID" "DONE 0" 15
expect_true "no 'sleep 3' left" gone_within "sleep 3" 2
row_end

summary
