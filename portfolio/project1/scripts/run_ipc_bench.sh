#!/usr/bin/env bash
set -euo pipefail

PRESET="${1:-release-bench}"
PROD_CORE="${PROD_CORE:-2}"
CONS_CORE="${CONS_CORE:-4}"
SHM_NAME="/qe_ipc_bench_$$"

RUST_BIN="./target/release/qe-ipc-bench"
CPP_BIN="./build/${PRESET}/qe_ipc_bench"

if [[ ! -x "$RUST_BIN" || ! -x "$CPP_BIN" ]]; then
    echo "Build release binaries first: make PRESET=${PRESET} all"
    exit 1
fi

run_pair() {
    local mode="$1"
    local warmup="$2"
    local count="$3"
    local extra_rust="${4:-}"

    # shellcheck disable=SC2086
    "$RUST_BIN" --mode "$mode" --shm "$SHM_NAME" --warmup "$warmup" --count "$count" --core "$PROD_CORE" $extra_rust &
    local prod_pid=$!
    "$CPP_BIN" --mode "$mode" --shm "$SHM_NAME" --warmup "$warmup" --count "$count" --core "$CONS_CORE"
    wait "$prod_pid"
}

echo "=== 1. Cross-Language ABI Parity Gate (Rust core=${PROD_CORE} -> C++ core=${CONS_CORE}) ==="
run_pair abi 0 1

echo "=== 2. Saturated IPC Throughput (20M events, 1M warmup) ==="
run_pair throughput 1000000 20000000

echo "=== 3. Paced IPC Latency (500k events @ 2000ns pace, 50k warmup) ==="
run_pair latency 50000 500000 "--pace-ns 2000"
