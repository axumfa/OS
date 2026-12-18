#!/usr/bin/env bash
# tests/selfcheck.sh - runs the 13 rows of the spec, unattended.
#   Rows 1-12: Details 1 §5.4      Row 13: Details 2 §4
#
# How to run (from anywhere, on Ubuntu):
#     bash tests/selfcheck.sh
#     PORT=6000 bash tests/selfcheck.sh      # if port 5000 is busy
#
# It prints PASS or FAIL for every row, then a summary like "13/13 PASS".
# Exit code 0 = everything passed, 1 = something failed.
# Server/worker output is in tests/logs/. This whole screen output is also
# saved to tests/logs/selfcheck.txt (keep the one from the upload commit!).
# It takes about 1.5 minutes.

source "$(dirname "$0")/lib.sh"

# Show the output on screen AND save it to a file.
exec > >(tee "$LOG/selfcheck.txt") 2>&1
echo "selfcheck on commit: $(git log -1 --oneline 2>/dev/null)   port: $PORT   $(date)"
echo

port_is_free
rm -f jobs.log     # start with an empty job table (Part 2 journal file)

# ---------------------------------------------------------------------------
# NEEDS: Makefile (Operations) + exact start lines from server and worker.
row_start "row 1: make, start server and worker (K=1)"
make >"$LOG/make.log" 2>&1
expect "$?" 0 "make exit code (see $LOG/make.log)"
expect_true "./server exists" test -x server
expect_true "./worker exists" test -x worker
expect_true "./client exists" test -x client
expect_true "server start line 'server: listening on port $PORT'" start_server server
expect_true "worker start line 'worker: connected to $HOST:$PORT, K=1'" start_worker 1 worker
row_end

# ---------------------------------------------------------------------------
# NEEDS: server submit/status/fetch + worker runs the job and reports it.
row_start "row 2: submit 'echo hello', status DONE 0, fetch prints hello"
run C submit "echo hello" 10
ID=$FIRST
remember_prefix "$ID"
expect_true "submit printed an id (got '$ID')" is_id "$ID"
expect "$RC" 0 "submit exit code"
sleep 2
run C status "$ID";  expect "$FIRST" "$ID DONE 0" "status";  expect "$RC" 0 "status exit code"
run C fetch "$ID";   expect "$FIRST" "hello" "fetch";        expect "$RC" 0 "fetch exit code"
row_end

# ---------------------------------------------------------------------------
# NEEDS: worker reports the real exit code (WEXITSTATUS) and sends stderr
#        into the same pipe as stdout (dup2 on 1 and 2).
row_start "row 3: 'exit 3' gives DONE 3, 'ls /nonexistent' gives DONE 2"
run C submit "exit 3" 10;          A=$FIRST
run C submit "ls /nonexistent" 10; B=$FIRST
wait_state "$B" "DONE 2" 4         # give them up to 4 s to finish
expect "$(status_of "$A")" "$A DONE 3" "status of 'exit 3'"
expect "$(status_of "$B")" "$B DONE 2" "status of 'ls /nonexistent'"
run C fetch "$A"; expect "$RC" 0 "fetch exit code of 'exit 3'"
run C fetch "$B"; expect "$RC" 0 "fetch exit code of 'ls'"
expect_true "fetched output contains 'No such file' (got '$FIRST')" grep -q "No such file" <<<"$OUT"
row_end

# ---------------------------------------------------------------------------
# NEEDS: worker timer + setpgid(0,0) in the child + kill(-pid, SIGKILL).
row_start "row 4: 'sleep 100' with timeout 2 becomes KILLED TIMEOUT"
run C submit "sleep 100" 2; ID=$FIRST
sleep 4
expect "$(status_of "$ID")" "$ID KILLED TIMEOUT" "status"
expect_true "no 'sleep 100' still running (pgrep)" no_process "sleep 100"
row_end

# ---------------------------------------------------------------------------
# NEEDS: cancel in the server (Durability) + CANCEL message to the worker.
row_start "row 5: cancel a running 'sleep 30'"
run C submit "sleep 30" 60; ID=$FIRST
sleep 1
expect "$(status_of "$ID")" "$ID RUNNING" "status before cancel"
run C cancel "$ID"
expect "$FIRST" "$ID CANCELLED" "cancel answer"
expect "$RC" 0 "cancel exit code"
expect "$(status_of "$ID")" "$ID CANCELLED" "status after cancel"
expect_true "no 'sleep 30' still running (pgrep)" gone_within "sleep 30" 1
row_end

# ---------------------------------------------------------------------------
# NEEDS: server counts free slots per worker (Scheduler).
row_start "row 6: K=1, three 'sleep 3' jobs never run at the same time"
J1=$(C submit "sleep 3" 10 2>/dev/null | head -n 1)
J2=$(C submit "sleep 3" 10 2>/dev/null | head -n 1)
J3=$(C submit "sleep 3" 10 2>/dev/null | head -n 1)
MAX=0; ALL_DONE=0
for ((i = 0; i < 24; i++)); do                 # 24 x 0.5 s = 12 s
    N=$(count_process "sleep 3")               # how many "sleep 3" run right now
    [ "$N" -gt "$MAX" ] && MAX=$N              # remember the biggest number seen
    if [ "$(status_of "$J1")" = "$J1 DONE 0" ] && [ "$(status_of "$J2")" = "$J2 DONE 0" ] \
       && [ "$(status_of "$J3")" = "$J3 DONE 0" ]; then
        ALL_DONE=1; break
    fi
    sleep 0.5
done
echo "      most 'sleep 3' running at once: $MAX"
expect_true "never more than 1 running at once (saw $MAX)" [ "$MAX" -le 1 ]
expect_true "all three DONE 0 within 12 s" [ "$ALL_DONE" = 1 ]
row_end

# ---------------------------------------------------------------------------
# NEEDS: server serves many clients at once (fork, threads or a pool).
row_start "row 7: eight clients at once"
eight_clients                                  # the check itself is in lib.sh
row_end

# ---------------------------------------------------------------------------
# NEEDS: a silent client must not block the others (same as row 7).
row_start "row 8: a silent client (nc) does not block a submit"
# "sleep 15 | nc ..." opens a connection and sends nothing for 15 s.
( sleep 15 | nc "$HOST" "$PORT" >/dev/null 2>&1 ) 2>/dev/null &   # 2>/dev/null: no "Terminated" message when we kill it
HOLD=$!
sleep 0.5                                      # let nc connect first
run timeout 2 ./client "$HOST" "$PORT" submit "echo x" 10
expect "$RC" 0 "submit exit code (124 means it waited more than 2 s)"
expect_true "submit printed an id within 2 s (got '$FIRST')" is_id "$FIRST"
pkill -P "$HOLD" 2>/dev/null; kill "$HOLD" 2>/dev/null; wait "$HOLD" 2>/dev/null   # close the silent client
row_end

# ---------------------------------------------------------------------------
# NEEDS: server answers UNKNOWN for ids it never issued.
row_start "row 9: an id the server never issued is UNKNOWN"
run C status "$PREFIX-99999"
expect "$FIRST" "$PREFIX-99999 UNKNOWN" "status answer"
expect "$RC" 2 "exit code"
row_end

# ---------------------------------------------------------------------------
# NEEDS: worker reaps every child (waitpid).
row_start "row 10: no zombies"
check_no_zombies                               # in lib.sh
row_end

# ---------------------------------------------------------------------------
# NEEDS: everybody closes pipe ends and finished sockets.
row_start "row 11: no leaked file descriptors after 100 jobs"
check_fd_leak 100                              # in lib.sh
row_end

# ---------------------------------------------------------------------------
# NEEDS: SIGTERM handlers in worker and server, SO_REUSEADDR on the listening socket.
row_start "row 12: SIGTERM to worker, then SIGTERM to server and restart"
run C submit "sleep 30" 60; ID=$FIRST
sleep 1
kill -TERM "$WPID"
sleep 2
expect "$(status_of "$ID")" "$ID KILLED SIGNAL 9" "status after worker got SIGTERM"
expect_true "no 'sleep 30' still running (pgrep)" no_process "sleep 30"
expect_true "worker has exited" wait_exit "$WPID" 0
stop "$WPID"; WPID=""

kill -TERM "$SPID"
expect_true "server exited within 2 s of SIGTERM" wait_exit "$SPID" 2
stop "$SPID"                                   # (only does something if it did not exit)
expect_true "new server starts on the same port at once" start_server server-row12
expect_true "no 'Address already in use' in the new server's log" no_text "Address already in use" "$LOG/server-row12.log"
row_end

# ---------------------------------------------------------------------------
# NEEDS: jobs.log journal and replay at start (Durability, Details 2).
row_start "row 13: kill -9 the server, restart it, no job is lost"
stop "$SPID"; SPID=""
rm -f jobs.log
start_server server-row13a
start_worker 1 worker-row13a
run C submit "echo a" 10;  A=$FIRST
sleep 2
run C submit "sleep 2" 20; B=$FIRST          # B will be RUNNING when the server dies
run C submit "echo c" 10;  JC=$FIRST         # C will be QUEUED behind B
sleep 1
kill -9 "$SPID";   wait_exit "$SPID" 2       # the crash
kill -TERM "$WPID" 2>/dev/null; wait_exit "$WPID" 2 || stop "$WPID"   # (it may have exited by itself already)
start_server server-row13b                   # same port, same folder, reads jobs.log
start_worker 1 worker-row13b
sleep 12
expect "$(status_of "$A")"  "$A DONE 0"  "status of A (was DONE)"
expect "$(status_of "$B")"  "$B DONE 0"  "status of B (was RUNNING, must run again)"
expect "$(status_of "$JC")" "$JC DONE 0" "status of C (was QUEUED)"
run C fetch "$A";  expect "$FIRST" "a" "fetch of A"
run C fetch "$JC"; expect "$FIRST" "c" "fetch of C"
run C submit "echo d" 10; D=$FIRST
expect_true "D is an id (got '$D')" is_id "$D"
expect_true "D ($D) is different from A, B and C" [ "$D" != "$A" -a "$D" != "$B" -a "$D" != "$JC" ]
expect_true "D ($D) comes after C ($JC)" [ "$(id_number "$D")" -gt "$(id_number "$JC")" ]
row_end

summary   # prints "x/13 PASS"; the script's exit code is its result
