#!/usr/bin/env bash
# tests/load8.sh - eight clients at the same moment (row 7 of the spec).
#
#     bash tests/load8.sh          # worker with K=1 (8 x 2 s = about 16 s)
#     bash tests/load8.sh 4        # worker with K=4 (faster)
#
# It starts its own server and worker, starts 8 clients in the same second
# (each one: submit "sleep 2" 10), and checks:
#   - 8 different ids came back within 2 s
#   - all 8 jobs reach DONE 0 within 25 s

source "$(dirname "$0")/lib.sh"
K=${1:-1}

build          # make sure ./server, ./worker, ./client are up to date
port_is_free
rm -f jobs.log
start_server server-load8 || { echo "server did not start, see $LOG/server-load8.log"; exit 1; }
start_worker "$K" worker-load8 || { echo "worker did not start, see $LOG/worker-load8.log"; exit 1; }

row_start "eight clients at once (K=$K)"
eight_clients            # the real work is in lib.sh, shared with selfcheck.sh
row_end

summary
