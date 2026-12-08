#!/bin/bash
# Entry-address breakpoint: a breakpoint at PC==0x0000 (the program entry) must
# fire on continue after the initial debug pause, not be skipped.
set -e
mkdir -p build/test-tmp

export PATH=/mingw64/bin:/usr/bin:$PATH
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

T=build/test-tmp/bptest
if [ ! -f "$T/busy.bin" ]; then
    echo "run test_breakpoints.sh first" >&2
    exit 1
fi
BINSIZE=$(wc -c < "$T/busy.bin")

powershell -Command "Stop-Process -Name davm -Force -ErrorAction SilentlyContinue" 2>/dev/null || true
sleep 1

PORT=8774
./build/davm$EXE --debug-port $PORT &
DPID=$!
sleep 1

exec 3<>/dev/tcp/127.0.0.1/$PORT
read -r banner <&3
send() { echo "$1" >&3; }
recv() { read -r -t 5 "$1" <&3; }

FAILS=0
check() {
    if [ "$2" = "$3" ]; then echo "PASS: $1"; else echo "FAIL: $1 (got '$2', want '$3')"; FAILS=$((FAILS+1)); fi
}
# The second breakpoint names a real statement, not a fixed address: instruction
# sizes vary (a 64-bit immediate is 8 bytes), so 0x0010 no longer means anything.
A_NEXT=$(awk '$1 == "STATEMENT" && $2 == 0 && $3 == 10 { print $5; exit }' "$T/busy.dbg")
[ -n "$A_NEXT" ] || { echo "FAIL: no STATEMENT record in busy.dbg"; exit 1; }

send "start bp.bin 1 1 $BINSIZE"; recv r
check "start -> OK" "$r" "OK"
cat "$T/busy.bin" >&3
recv r
check "started" "$(echo "$r" | cut -c1-7)" "started"

send "select 256"; recv r
check "select 256" "$(echo "$r" | cut -c1-8)" "selected"

# --- entry breakpoint at 0x0000: must hit on continue ---
send "b 0x0000"; recv r
check "b 0x0000" "$r" "breakpoint set at 0x0000"
send "c"; recv r
PC=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
check "entry breakpoint hit at 0x0000" "$PC" "0x0000"

# --- continue again: must run past the entry and hit the next breakpoint ---
send "b $A_NEXT"; recv r
check "b $A_NEXT" "$r" "breakpoint set at $A_NEXT"
send "c"; recv r
PC=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
check "second continue hits $A_NEXT" "$PC" "$A_NEXT"

exec 3<&-
kill "$DPID" 2>/dev/null || true
if [ "$FAILS" -eq 0 ]; then echo "=== ENTRY BREAKPOINT TEST PASSED ==="; else echo "=== $FAILS FAILURES ==="; exit 1; fi
