#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# Breakpoint command semantics over the DAVM debug protocol: set (b), batch-set
# (bset), delete (bdel), clear-all (bclear), and hit (c stops at the address).
set -e
mkdir -p build/test-tmp

export PATH=/mingw64/bin:/usr/bin:$PATH
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

T=build/test-tmp/bptest
rm -rf "$T" && mkdir -p "$T"

cat > "$T/busy.dasic" <<'EOF'
MODE ADVANCE
DIM I AS INT ;outer
DIM J AS INT ;inner
FUNCTION MAIN() RETURNS INT
;busy loop for breakpoint tests
;RETURN: 0
BEGIN
LET I = 0
OUTER:
    LET J = 0
    INNER:
        LET J = J + 1
        IF J < 60000 THEN GOTO INNER
    LET I = I + 1
    GOTO OUTER
END
EOF
../../dasic/build/dasic "$T/busy.dasic" "$T/busy.asm"
../../dasm/build/dasm "$T/busy.asm" -o "$T/busy.obj"
"$RT_MK" "$T/r.obj"
../../dasm/build/dlink "$T/busy.obj" "$T/r.obj" -o "$T/busy.bin"
BINSIZE=$(wc -c < "$T/busy.bin")

kill_davm() {
    if command -v pkill >/dev/null 2>&1; then
        pkill -f 'build/davm$EXE' 2>/dev/null || true
    else
        powershell -Command "Stop-Process -Name davm -Force -ErrorAction SilentlyContinue" 2>/dev/null || true
    fi
}
kill_davm
sleep 1

PORT=8773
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

# The addresses come from the linked debug info: instruction sizes are not fixed
# (a 64-bit immediate operand is 8 bytes), so naming a statement by a literal
# address would silently point into the middle of an instruction.
stmt_addr() {  # <source line> -> 0x.... of its first instruction
    awk -v ln="$1" '$1 == "STATEMENT" && $2 == 0 && $3 == ln { print $5; exit }' "$T/busy.dbg"
}
A_LOOP=$(stmt_addr 10)      # LET J = 0        - the head of the OUTER body
A_INNER=$(stmt_addr 12)     # LET J = J + 1    - the INNER body
A_OUTER=$(stmt_addr 14)     # LET I = I + 1    - after the inner loop
[ -n "$A_LOOP" ] && [ -n "$A_INNER" ] && [ -n "$A_OUTER" ] || { echo "FAIL: no STATEMENT records in busy.dbg"; exit 1; }

# --- start a debug VM (1 copy) ---
send "start bp.bin 1 1 $BINSIZE"; recv r
check "start -> OK" "$r" "OK"
cat "$T/busy.bin" >&3
recv r
check "started" "$(echo "$r" | cut -c1-7)" "started"

send "select 256"; recv r
check "select 256" "$(echo "$r" | cut -c1-8)" "selected"

# --- set a breakpoint at the OUTER body and hit it ---
send "b $A_LOOP"; recv r
check "b $A_LOOP" "$r" "breakpoint set at $A_LOOP"
send "c"; recv r
PC=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
check "breakpoint hit at $A_LOOP" "$PC" "$A_LOOP"

# --- delete it, confirm the table is empty ---
send "bdel $A_LOOP"; recv r
check "bdel $A_LOOP" "$r" "breakpoint cleared at $A_LOOP"
send "b"; recv r
check "b list empty after bdel" "$r" "(none)"

# --- batch set two breakpoints, hit the first ---
send "bset $A_INNER $A_OUTER"; recv r
check "bset 2 addrs" "$r" "breakpoints set: 2"
send "c"; recv r
PC=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
check "hit first batch breakpoint at $A_INNER" "$PC" "$A_INNER"

# --- clear all ---
send "bclear"; recv r
check "bclear" "$r" "breakpoints cleared"
send "b"; recv r
check "b list empty after bclear" "$r" "(none)"

exec 3<&-
kill "$DPID" 2>/dev/null || true
if [ "$FAILS" -eq 0 ]; then echo "=== BREAKPOINT TESTS PASSED ==="; else echo "=== $FAILS FAILURES ==="; exit 1; fi
