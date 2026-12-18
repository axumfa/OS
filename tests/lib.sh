#!/usr/bin/env bash
# tests/lib.sh - shared helpers used by every test script.
#
# You do not run this file yourself. The other scripts load it with
#     source tests/lib.sh
# so they can all use the same small functions below.
#
# The scripts only use the "command-line contract" from Details 1 §5
# (./server <port>, ./worker <host> <port> [K], ./client ...).
# They never look inside our C code. The assistant's script does exactly the
# same, so if our scripts pass, theirs should pass too.

set -u   # stop on typos: using a variable that was never set is an error

# ---------------------------------------------------------------- settings --

# Go to the repository root, so ./server, ./worker and ./client are found
# no matter which folder you started the script from.
cd "$(dirname "${BASH_SOURCE[0]}")/.." || exit 1

PORT=${PORT:-5000}     # change it like this:  PORT=6000 bash tests/selfcheck.sh
HOST=127.0.0.1         # every test runs on one machine
LOG=tests/logs         # server and worker output goes here, not to the screen
mkdir -p "$LOG"

SPID=""                # pid of the server we started (empty = none running)
WPID=""                # pid of the worker we started
PREFIX="T0"            # team prefix, e.g. T12. Learned from the first id we get.
PASSED=0
FAILED=0

if [ "$(uname)" != "Linux" ]; then
    echo "WARNING: these tests are written for Ubuntu Linux (they use /proc, ps --ppid, pgrep, timeout)."
fi

# -------------------------------------------------------------- the client --

# C = "$C" in the spec: ./client 127.0.0.1 <port> ...
# "timeout 10" means: if the client hangs, kill it after 10 s,
# so one bug makes one row fail instead of freezing the whole test run.
C() { timeout 10 ./client "$HOST" "$PORT" "$@"; }

# run <command...>
# Runs a command and keeps the result in 4 variables:
#   OUT   = everything it printed on standard output
#   FIRST = only the first line of OUT (the spec only compares this line)
#   ERR   = what it printed on standard error
#   RC    = its exit code
# Example:   run C submit "echo hello" 10;   echo "$FIRST $RC"
run() {
    OUT=$("$@" 2>"$LOG/last_stderr.txt")
    RC=$?
    ERR=$(cat "$LOG/last_stderr.txt")
    FIRST=${OUT%%$'\n'*}
}

# status_of <id>  -> prints the first line of "client status <id>"
status_of() { C status "$1" 2>/dev/null | head -n 1; }

# is_id <text>  -> true if the text looks like a job id, e.g. T12-7
is_id() { [[ "$1" =~ ^T[0-9]+-[0-9]+$ ]]; }

# id_number T12-7 -> 7
id_number() { echo "${1##*-}"; }

# remember_prefix T12-7 -> sets PREFIX=T12 (used by row 9 and others)
remember_prefix() { if is_id "$1"; then PREFIX=${1%-*}; fi; }

# ------------------------------------------------------- PASS / FAIL rows --
#
# Every test is a "row". A row can contain several checks.
# The row passes only if ALL its checks pass. Usage:
#
#   row_start "row 2: echo hello"
#   expect "$FIRST" "hello" "fetch output"       # compare two strings
#   expect_true "nothing left" no_process "sleep 100"   # run a command, must succeed
#   row_end

row_start() {
    ROW_NAME=$1
    ROW_OK=1
    ROW_MSG=""
    echo "... $ROW_NAME"
}

# expect <what we got> <what we want> <short label>
expect() {
    if [ "$1" != "$2" ]; then
        ROW_MSG+="      wrong $3: got '$1', want '$2'"$'\n'
        ROW_OK=0
    fi
}

# expect_true <label> <command...>   -> the command must succeed (exit 0)
expect_true() {
    local label=$1; shift
    if ! "$@"; then
        ROW_MSG+="      failed: $label"$'\n'
        ROW_OK=0
    fi
}

row_end() {
    if [ "$ROW_OK" = 1 ]; then
        echo "PASS $ROW_NAME"
        PASSED=$((PASSED + 1))
    else
        echo "FAIL $ROW_NAME"
        printf "%s" "$ROW_MSG"
        FAILED=$((FAILED + 1))
    fi
}

# summary -> prints "12/13 PASS" and returns 0 only if nothing failed
summary() {
    local total=$((PASSED + FAILED))
    echo
    echo "$PASSED/$total PASS"
    if [ "$FAILED" -gt 0 ]; then
        # Keep a copy of the logs of a failed run: they are the "own log
        # lines" we need for report section 5 and docs/failures.md.
        local keep="$LOG/failed-$(date +%Y%m%d-%H%M%S)"
        mkdir -p "$keep"
        cp "$LOG"/*.log "$LOG"/*.txt "$keep"/ 2>/dev/null
        echo "Logs of this failed run were copied to $keep"
        return 1
    fi
    return 0
}

# ------------------------------------------------------------------ waiting --

# wait_for <text> <file> [seconds]
# Waits until <text> appears in <file>. Default: 2 seconds. True if it appeared.
wait_for() {
    local i
    for ((i = 0; i < ${3:-2} * 10; i++)); do
        grep -qF -- "$1" "$2" 2>/dev/null && return 0
        sleep 0.1
    done
    return 1
}

# wait_state <id> <state> <seconds>
# Asks "status <id>" again and again until the answer is "<id> <state>".
# Example: wait_state T12-3 "DONE 0" 5
wait_state() {
    local i
    for ((i = 0; i < $3 * 5; i++)); do
        [ "$(status_of "$1")" = "$1 $2" ] && return 0
        sleep 0.2
    done
    return 1
}

# wait_all_state "<id id id ...>" <state> <seconds>
# Like wait_state, but for MANY ids with ONE shared time limit.
# Jobs may finish in any order, so it checks all of them again and again.
# Afterwards NOT_OK holds the ids that never reached <state> (empty = all good).
wait_all_state() {
    local want=$2 end=$((SECONDS + $3)) id still
    NOT_OK=$(echo $1)                       # echo squeezes extra spaces away
    while [ -n "$NOT_OK" ]; do
        still=""
        for id in $NOT_OK; do
            [ "$(status_of "$id")" = "$id $want" ] || still+="$id "
        done
        NOT_OK=$(echo $still)
        [ -z "$NOT_OK" ] || [ "$SECONDS" -ge "$end" ] && break
        sleep 1
    done
    [ -z "$NOT_OK" ]
}

# show_states "<id id ...>" -> prints the status of the first 5 ids (for FAIL messages)
show_states() {
    local id
    for id in $(echo $1 | cut -d' ' -f1-5); do echo -n "[$(status_of "$id")] "; done
}

# ---------------------------------------------------------------- processes --

# is_alive <pid> -> true while the process is running.
# (A process that has ended but was not yet reaped is a zombie: state Z.
#  We count that as "not alive".)
is_alive() {
    local st
    st=$(ps -o stat= -p "$1" 2>/dev/null) || return 1
    case "$st" in Z*) return 1 ;; esac
    return 0
}

# wait_exit <pid> <seconds> -> true if the process ended within that time.
# It also reaps it (wait), so it does not stay a zombie of this script.
wait_exit() {
    local i
    for ((i = 0; i < $2 * 10; i++)); do
        if ! is_alive "$1"; then
            wait "$1" 2>/dev/null
            return 0
        fi
        sleep 0.1
    done
    if ! is_alive "$1"; then wait "$1" 2>/dev/null; return 0; fi   # one last look
    return 1
}

# stop <pid> -> polite SIGTERM; if still alive after 2 s, SIGKILL (-9).
stop() {
    [ -n "$1" ] || return 0
    kill -TERM "$1" 2>/dev/null
    if ! wait_exit "$1" 2; then
        kill -9 "$1" 2>/dev/null
        wait "$1" 2>/dev/null
    fi
}

# no_process "<exact command line>" -> true if no such process runs.
# pgrep -x -f matches the WHOLE command line exactly, so "sleep 100"
# finds the job but not the shell "sh -c sleep 100" that started it.
no_process() { ! pgrep -xf "$1" >/dev/null; }

# gone_within "<command line>" <seconds> -> true if it disappears in time
gone_within() {
    local i
    for ((i = 0; i < $2 * 10; i++)); do
        no_process "$1" && return 0
        sleep 0.1
    done
    no_process "$1"
}

# count_process "<command line>" -> prints how many such processes run now
count_process() { pgrep -xfc "$1" 2>/dev/null || true; }

# zombies_of <pid> -> prints how many children of <pid> are zombies (state Z)
zombies_of() { ps -o stat= --ppid "$1" 2>/dev/null | grep -c '^Z' || true; }

# fd_count <pid> -> prints how many files/sockets/pipes the process has open
fd_count() { ls "/proc/$1/fd" 2>/dev/null | wc -l | tr -d ' '; }

# no_text <text> <file> -> true if the text is NOT in the file
no_text() { ! grep -qF -- "$1" "$2" 2>/dev/null; }

# --------------------------------------------- starting server and worker --

# build -> runs make (quick if nothing changed). Stops the script if it fails,
# so you see "make failed" and not a confusing "server did not start".
build() {
    if ! make >"$LOG/make.log" 2>&1; then
        echo "make failed, see $LOG/make.log"
        exit 1
    fi
}

# port_is_free -> stops the test early if something already uses our port
# (usually an old server you forgot to stop).
port_is_free() {
    if command -v ss >/dev/null && ss -ltn | grep -q ":$PORT "; then
        echo "Port $PORT is already in use. Stop the old server, or run with PORT=6000."
        exit 1
    fi
}

# start_server [log name]
# Starts ./server in the background, output into tests/logs/<name>.log,
# and waits (max 2 s) for its start line "server: listening on port <port>".
start_server() {
    local log="$LOG/${1:-server}.log"
    ./server "$PORT" >"$log" 2>&1 &
    SPID=$!
    if ! wait_for "server: listening on port $PORT" "$log" 2; then
        echo "      (server start line not found in $log. If the server runs but the log"
        echo "       is empty, its printf output is buffered: add fflush(stdout) after"
        echo "       each line or setvbuf(stdout, NULL, _IOLBF, 0) at the start of main.)"
        return 1
    fi
}

# start_worker [K] [log name]
# Starts ./worker with K slots (default 1) and waits for
# "worker: connected to 127.0.0.1:<port>, K=<K>".
start_worker() {
    local k=${1:-1}
    local log="$LOG/${2:-worker}.log"
    ./worker "$HOST" "$PORT" "$k" >"$log" 2>&1 &
    WPID=$!
    wait_for "worker: connected to $HOST:$PORT, K=$k" "$log" 2
}

# cleanup runs automatically when a script ends (even after Ctrl-C):
# stop our worker and server, and remove test jobs that may still run.
cleanup() {
    stop "$WPID"
    stop "$SPID"
    local cmd
    for cmd in "sleep 100" "sleep 30" "sleep 3" "sleep 2"; do
        pkill -xf "$cmd" 2>/dev/null
    done
}
trap cleanup EXIT

# =========================================================================
# Checks that more than one script uses. They add to the current row.
# =========================================================================

# eight_clients
# Row 7: eight clients submit "sleep 2" 10 in the same second.
# Expect 8 different ids within 2 s, and all 8 DONE 0 within 25 s.
eight_clients() {
    local dir="$LOG/ids" i id t0 ms left
    local pids=()
    rm -rf "$dir"
    mkdir -p "$dir"

    t0=$(date +%s%N)                       # now, in nanoseconds
    for i in 1 2 3 4 5 6 7 8; do
        C submit "sleep 2" 10 >"$dir/$i" 2>/dev/null &   # & = do not wait, start the next one
        pids+=($!)
    done
    wait "${pids[@]}"                      # wait for the 8 clients only (not the server!)
    ms=$(( ($(date +%s%N) - t0) / 1000000 ))

    echo "      ids: $(cat "$dir"/* | tr '\n' ' ')(took $ms ms)"
    expect "$(cat "$dir"/* | grep -E '^T[0-9]+-[0-9]+$' | sort -u | wc -l | tr -d ' ')" 8 "number of different ids"
    expect_true "all 8 ids printed within 2 s (took $ms ms)" [ "$ms" -lt 2000 ]

    # Every job must reach DONE 0 within 25 s of the start.
    for id in $(cat "$dir"/*); do
        left=$(( 25 - ($(date +%s%N) - t0) / 1000000000 ))
        [ "$left" -lt 1 ] && left=1
        expect_true "$id DONE 0 within 25 s" wait_state "$id" "DONE 0" "$left"
    done
}

# check_no_zombies
# Row 10: no child of the worker (or of the server) is in state Z.
check_no_zombies() {
    echo "      worker children:"
    ps -o pid,ppid,stat,comm --ppid "$WPID" 2>/dev/null | sed 's/^/        /'
    expect "$(zombies_of "$WPID")" 0 "zombies under the worker"
    expect "$(zombies_of "$SPID")" 0 "zombies under the server"
}

# check_fd_leak [number of jobs]
# Row 11: count open descriptors of server and worker, run 100 "echo hi"
# jobs, wait until the last one is DONE, count again. Must be the same.
check_fd_leak() {
    local n=${1:-100} i id last=""
    local s_before w_before s_after w_after
    s_before=$(fd_count "$SPID")
    w_before=$(fd_count "$WPID")

    for ((i = 1; i <= n; i++)); do
        id=$(C submit "echo hi" 10 2>/dev/null | head -n 1)
        is_id "$id" && last=$id
        if [ "$i" = 1 ] && ! is_id "$id"; then
            # The server does not answer at all. Stop here, otherwise 100
            # submits x 10 s timeout = 16 minutes of waiting for nothing.
            expect "$id" "<an id>" "first submit (server not answering, row stopped)"
            return
        fi
    done
    expect_true "last of $n jobs ($last) DONE 0 within 60 s" wait_state "$last" "DONE 0" 60
    sleep 1                                 # give both a moment to close finished connections

    s_after=$(fd_count "$SPID")
    w_after=$(fd_count "$WPID")
    echo "      server fds: $s_before -> $s_after    worker fds: $w_before -> $w_after"
    expect "$s_after" "$s_before" "server open descriptors after $n jobs"
    expect "$w_after" "$w_before" "worker open descriptors after $n jobs"
}
