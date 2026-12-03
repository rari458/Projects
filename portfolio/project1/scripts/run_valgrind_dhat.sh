#!/usr/bin/env bash
set -euo pipefail

EVENTS="${1:-200000}"
BIN="./build/profile-valgrind/qe_valgrind_harness"

cmake --preset profile-valgrind
cmake --build --preset profile-valgrind --target qe_valgrind_harness

echo "=== 1. Valgrind Memcheck (0 errors, 0 leaks, 0 hot-path allocs via ScopedZeroAllocGuard) ==="
valgrind --tool=memcheck --leak-check=full --error-exitcode=1 "$BIN" "$EVENTS"

echo "=== 2. Valgrind DHAT Allocation Profile (inspect run_hot_loop = 0 bytes) ==="
DHAT_OUT="build/profile-valgrind/dhat.out"
valgrind --tool=dhat --dhat-out-file="$DHAT_OUT" "$BIN" "$EVENTS"
echo "DHAT profile written to: ${DHAT_OUT}"