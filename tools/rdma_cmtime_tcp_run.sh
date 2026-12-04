#!/usr/bin/env bash
# Usage: bash tools/rdma_cmtime_tcp_run.sh server|client (start the server first).
# Required configuration: SERVER_ADDR on the client. Set DEV, IB_PORT and GID_IDX for each host.
# Defaults: COUNT_MIN=2 COUNT_MAX=100 REPEAT=1 SETTLE=10 TIMEOUT_MS=120000.
# Use BIN to select the benchmark executable rebuilt from this revision.
# Both sides allocate N new business endpoints per measured batch, with one shared receive queue.
# Set SEGMENT_BYTES on both hosts to register one buffer per QP (default 0).
# Set SYNC_MODE=off for manual synchronization without the separate TCP rendezvous.
set -euo pipefail
script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
exec python3 "$script_dir/cmtime_pair_sweep.py" rdma-tcp "$@"
