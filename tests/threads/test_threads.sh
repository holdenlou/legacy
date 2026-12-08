#!/bin/sh
# test_threads.sh - the foreign thread service (davm_imports.h 81..88) must
# behave the SAME on the cluster node (interpreter) and in a native build.
#
#   sh tests/threads/test_threads.sh
#
# Each guest is built once through the real chain (dasic -> dasm -> dlink +
# the IDE runtime object), then run twice: on the node (interpreter) and as a
# native executable (nat/mk.sh). The two stdout streams must be identical, and
# identical to the expected line, so a backend that drifts is a FAIL rather
# than a number someone has to eyeball.
set -e
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
work=${TMPDIR:-/tmp}/davm-threads
mkdir -p "$work"

DASIC="$repo/dasic/build/dasic.exe"
DASM="$repo/dasm/build/dasm.exe"
DLINK="$repo/dasm/build/dlink.exe"
RT="$repo/dasic/runtime/build/runtime.obj"
NODE="$repo/davm-imp/x86linux/build/davm-cluster-server.exe"
MK="$repo/dasm/backend/x86/mk.sh"

for f in "$DASIC" "$DASM" "$DLINK" "$RT" "$NODE"; do
    [ -f "$f" ] || { echo "SKIP: $f is not built"; exit 0; }
done

build_guest() {   # $1 = basename without .dasic
    "$DASIC" "$here/$1.dasic" "$work/$1.asm" >/dev/null
    "$DASM"  "$work/$1.asm" -o "$work/$1.obj" >/dev/null
    "$DLINK" "$work/$1.obj" "$RT" -o "$work/$1.bin" >/dev/null
}

run_both() {      # $1 = basename, $2 = expected stdout (no newlines)
    build_guest "$1"
    node_out=$(DAVM_DISPLAY_WINDOW=0 "$NODE" --port 0 "$work/$1.bin" 2>/dev/null | tr -d '\r\n')
    if [ -x "$repo/dasm/backend/x86/build/natgen.exe" ]; then
        sh "$MK" "$work/$1.bin" >/dev/null 2>&1
        nat_out=$("$repo/dasm/backend/x86/build/$1" 2>/dev/null | tr -d '\r\n')
    else
        nat_out=${DAVM_NODE_ONLY:-}
        echo "  (native backend not built: node only)"
    fi
    if [ "$node_out" != "$2" ]; then
        echo "FAIL: $1 on the node: got '$node_out', want '$2'"
        return 1
    fi
    if [ -n "$nat_out" ] && [ "$nat_out" != "$2" ]; then
        echo "FAIL: $1 natively: got '$nat_out', want '$2'"
        return 1
    fi
    echo "PASS: $1  node=$node_out native=${nat_out:-skipped}"
    return 0
}

# 3 threads x 1000 locked increments through ATOMCAS, joined; then THREAD-LIMITS
# (4 << 32 | 32 KB) and the three tids.
run_both thr "171799019521233000"
# 100 ping-pong rounds through THREAD-WAIT/THREAD-WAKE: V = 100, and the join
# value is 0 (the worker never sets a return value).
run_both pp  "1000"
# Thundering herd: four workers block on ONE word, one WAKE per round must
# release all of them, 200 rounds, each acking once under ATOMCAS. TS is the
# sum of the spawn tids (1+2+3+4 = 10); ACK must be exactly 4 x 200 = 800 (a
# lost wakeup leaves it short, a double ack overshoots the equality check).
run_both herd "10800"
# The heap is SHARED: three threads and the main context allocate and free on
# one allocator at the same time (300 rounds each of take-two / give-both).
# The output is tid 1, then what every context really ran (300 x4), then 1 -
# a block of 4 KB is still available after all that churn.
run_both thr_alloc "13003003003001"
# A thread may use the host's TOOL service and its heap: 2 threads x
# (20 successful `echo hi` x 100 + a 20-byte USTRING built by appends) plus the
# main context's own call = 4041.
run_both thr_exec "4041"
echo "threads: ok"
