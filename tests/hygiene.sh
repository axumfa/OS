#!/usr/bin/env bash
# tests/hygiene.sh - the zombie check (row 10) and the descriptor check (row 11).
#
#     bash tests/hygiene.sh
#
# Zombie   = a child process that ended but its parent never called wait()
#            on it. ps shows it with state "Z". We must have zero.
# Descriptor leak = a file, pipe or socket that we opened and never closed.
#            ls /proc/<pid>/fd lists what a process has open. The number
#            must be the same before and after 100 jobs.

source "$(dirname "$0")/lib.sh"

build          # make sure ./server, ./worker, ./client are up to date
port_is_free
rm -f jobs.log
start_server server-hygiene || { echo "server did not start, see $LOG/server-hygiene.log"; exit 1; }
start_worker 1 worker-hygiene || { echo "worker did not start, see $LOG/worker-hygiene.log"; exit 1; }

# First make the worker kill and reap children in every way it can:
# a normal job, a failing job, a timeout kill and a cancel.
# These are exactly the places where zombies or open pipes are usually forgotten.
echo "... warming up: normal job, failing job, timeout kill, cancel"
C submit "echo warm" 10 >/dev/null 2>&1
C submit "exit 3" 10    >/dev/null 2>&1
T=$(C submit "sleep 100" 1 2>/dev/null | head -n 1)     # killed by the timeout after 1 s
wait_state "$T" "KILLED TIMEOUT" 5
X=$(C submit "sleep 30" 60 2>/dev/null | head -n 1)
sleep 1
C cancel "$X" >/dev/null 2>&1                           # killed by cancel
wait_state "$X" "CANCELLED" 3
sleep 1

row_start "no zombies under worker or server (row 10)"
check_no_zombies         # in lib.sh
row_end

row_start "no leaked descriptors after 100 jobs (row 11)"
check_fd_leak 100        # in lib.sh
row_end

# After 100 more jobs, check zombies once more.
row_start "still no zombies after the 100 jobs"
check_no_zombies
row_end

summary
