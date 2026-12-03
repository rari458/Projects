#!/usr/bin/env bash
set -euo pipefail

echo "=== kernel ==="
uname -a
echo "=== CPU & Cache ==="
lscpu | grep -E 'Model name|Core\(s\)|Thread\(s\)|L1d|L2|L3|NUMA node'
echo "=== SMT Sibling Pairs ==="
for f in /sys/devices/system/cpu/cpu[0-9]*/topology/thread_siblings_list; do
    printf "  %s: %s\n" "$(basename "$(dirname "$(dirname "$f")")")" "$(cat "$f")"
done | sort -V
echo "=== Limits & /dev/shm ==="
echo "  ulimit -l (KB): $(ulimit -l)"
df -h /dev/shm
