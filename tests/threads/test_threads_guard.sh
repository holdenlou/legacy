#!/bin/bash
# test_threads_guard.sh - what a VM with live threads may NOT do.
#
#   bash tests/threads/test_threads_guard.sh
#
# A thread is a host context inside one VM: it cannot be migrated, snapshotted
# or parked, and it may not drive the UI. The host answers each of those with a
# refusal that names the reason, and this script requires that answer - a silent
# success (or a silent hang) is the failure mode it is here to catch.
#
#   uithr  a worker calls UI-RECT (FCALLR 6): the interpreter traps with
#          "UI/GFX from a thread is not supported"
#   hold   one thread (and main) block forever in THREAD-WAIT: `pause` and
#          `migrate_out` on that VM must be refused with "live thread(s)"
set -u
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
work=${TMPDIR:-/tmp}/davm-threads
mkdir -p "$work"
win=$(cd "$work" && pwd -W 2>/dev/null || echo "$work")

DASIC="$repo/dasic/build/dasic.exe"
DASM="$repo/dasm/build/dasm.exe"
DLINK="$repo/dasm/build/dlink.exe"
RT="$repo/dasic/runtime/build/runtime.obj"
NODE="$repo/davm-imp/x86linux/build/davm-cluster-server.exe"
PORT=${THREAD_GUARD_PORT:-8799}

for f in "$DASIC" "$DASM" "$DLINK" "$RT" "$NODE"; do
    [ -f "$f" ] || { echo "SKIP: $f is not built"; exit 0; }
done

fail() { echo "FAIL: $*"; exit 1; }

build_guest() {   # $1 = basename without .dasic
    "$DASIC" "$here/$1.dasic" "$work/$1.asm" >/dev/null || fail "$1: dasic"
    "$DASM"  "$work/$1.asm" -o "$work/$1.obj" >/dev/null || fail "$1: dasm"
    "$DLINK" "$work/$1.obj" "$RT" -o "$work/$1.bin" >/dev/null || fail "$1: dlink"
}

# ---- 1) UI from a thread ---------------------------------------------------
build_guest uithr
# The VM stops with the trap; the node itself keeps serving, so a timeout ends it.
out=$(timeout 20 "$NODE" --port 0 "$work/uithr.bin" 2>&1)
case "$out" in
    *"FCALLR 6 (UI-RECT): UI/GFX from a thread is not supported"*)
        echo "PASS: interpreter refuses UI from a thread" ;;
    *)  fail "no UI refusal from the interpreter; node said: $out" ;;
esac

# ---- 2) pause / snapshot with a live thread --------------------------------
build_guest hold
"$NODE" --port "$PORT" "$work/hold.bin" >"$work/hold.log" 2>&1 &
DPID=$!
trap 'kill $DPID 2>/dev/null' EXIT
for _ in $(seq 1 100); do
    (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && break
    sleep 0.1
done

exec 3<>/dev/tcp/127.0.0.1/$PORT || fail "cannot reach the node on port $PORT"
read -r -t 5 _ <&3                       # banner
printf 'select 256\n' >&3
read -r -t 5 sel <&3
case "$sel" in selected\ VM\ 256*) ;; *) fail "select failed: $sel" ;; esac

printf 'pause\n' >&3
read -r -t 8 reply <&3
case "$reply" in
    error:*live\ thread*) echo "PASS: pause refuses a VM with live threads" ;;
    *) fail "pause answered '$reply', want a live-thread refusal" ;;
esac

printf 'migrate_out 256 %s\n' "$win/hold.mig" >&3
read -r -t 8 snap <&3
case "$snap" in
    error:*live\ thread*) echo "PASS: snapshot refuses a VM with live threads" ;;
    *) fail "migrate_out answered '$snap', want a live-thread refusal" ;;
esac

printf 'q\n' >&3
read -r -t 5 bye <&3
case "$bye" in bye*) ;; *) fail "detach failed: $bye" ;; esac
exec 3<&-
kill $DPID 2>/dev/null
wait $DPID 2>/dev/null
trap - EXIT
echo "threads guard: ok"
