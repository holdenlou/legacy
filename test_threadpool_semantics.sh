#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# Threadpool debug semantics: consecutive single-steps, breakpoint, continue,
# concurrent pause (halt), regs/mem reads, VM isolation, and VM termination.
set -e
mkdir -p build/test-tmp

export PATH=/mingw64/bin:/usr/bin:$PATH
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

T=build/test-tmp/tpsem
rm -rf "$T" && mkdir -p "$T"

# busy: infinite loop (stays runnable). finite: exits after 50000 iters.
cat > "$T/busy.dasic" <<'EOF'
MODE ADVANCE
DIM I AS INT ;outer
DIM J AS INT ;inner
FUNCTION MAIN() RETURNS INT
;busy loop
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
cat > "$T/fin.dasic" <<'EOF'
MODE ADVANCE
DIM I AS INT ;counter
FUNCTION MAIN() RETURNS INT
;finite loop
;RETURN: 0
BEGIN
LET I = 0
L: LET I = I + 1
IF I < 50000 THEN GOTO L
END
EOF
for n in busy fin; do
    ../../dasic/build/dasic "$T/$n.dasic" "$T/$n.asm"
    ../../dasm/build/dasm "$T/$n.asm" -o "$T/$n.obj"
done
"$RT_MK" "$T/r.obj"
../../dasm/build/dlink "$T/busy.obj" "$T/r.obj" -o "$T/busy.bin"
../../dasm/build/dlink "$T/fin.obj" "$T/r.obj" -o "$T/fin.bin"

kill_davm() {
    if command -v pkill >/dev/null 2>&1; then
        pkill -f 'build/davm$EXE' 2>/dev/null || true
    else
        powershell -Command "Stop-Process -Name davm -Force -ErrorAction SilentlyContinue" 2>/dev/null || true
    fi
}
kill_davm
sleep 1

PORT=8772
./build/davm$EXE --mode threadpool --workers 2 --debug-port $PORT "$T/busy.bin" "$T/fin.bin" &
DPID=$!
sleep 1

exec 3<>/dev/tcp/127.0.0.1/$PORT
read -r banner <&3
send() { echo "$1" >&3; }
recv() { read -r -t 5 "$1" <&3; }
# read a multi-line sections response until the empty end marker
drain_sections() {
    while IFS= read -r -t 3 line <&3; do
        [ -z "$line" ] && return 0
    done
}

FAILS=0

# --- consecutive single-steps on VM 0 (busy) ---
send "select 256"; recv r
send "pause"; recv r
sleep 0.5
send "regs"; recv r
PC0=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
send "sa"; recv r; PC1=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
send "sa"; recv r; PC2=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
send "sa"; recv r; PC3=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
[ "$PC0" != "$PC1" ] && [ "$PC1" != "$PC2" ] && [ "$PC2" != "$PC3" ] \
    && echo "PASS: 3 consecutive single-steps advanced PC ($PC0 -> $PC1 -> $PC2 -> $PC3)" \
    || { echo "FAIL: consecutive steps did not advance"; FAILS=$((FAILS+1)); }

# --- breakpoint at OUTER (0x0010), continue hits it ---
# Instruction sizes vary (a 64-bit immediate is 8 bytes), so name a real
# statement from the debug info instead of the old fixed 0x0010.
BP=$(awk '$1 == "STATEMENT" && $2 == 0 && $3 == 10 { print $5; exit }' "$T/busy.dbg")
send "b $BP"; recv r
send "c"; recv r
PC_HIT=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
[ "$PC_HIT" = "$BP" ] && echo "PASS: breakpoint hit at $BP" \
                       || { echo "FAIL: breakpoint (got $PC_HIT want $BP)"; FAILS=$((FAILS+1)); }

# --- concurrent pause (halt) + regs read ---
send "c"; recv r        # resume
send "pause"; recv r    # async pause request
sleep 0.5
send "regs"; recv r
[ "$(echo "$r" | grep -cE 'PC=0x')" = "1" ] && echo "PASS: regs after pause returns PC" \
    || { echo "FAIL: regs after pause (got $r)"; FAILS=$((FAILS+1)); }

# --- sections + mem read on the paused VM ---
send "sections 256"; recv r
[ "$(echo "$r" | grep -c 'code base=0')" = "1" ] && echo "PASS: sections lists code" \
    || { echo "FAIL: sections (got $r)"; FAILS=$((FAILS+1)); }
drain_sections    # consume the rest of the sections response

send "mem 256 code 0 16"; recv r
[ "$(echo "$r" | cut -c1-2)" = "OK" ] && echo "PASS: mem returns OK" \
    || { echo "FAIL: mem (got $r)"; FAILS=$((FAILS+1)); }
recv hexline      # consume the hex payload line

# --- VM isolation: VM 1 (finite) unaffected by VM 0 debugging ---
send "select 257"; recv r
send "vm 257"; recv r
if echo "$r" | grep -qE "running|halted"; then
    echo "PASS: VM 1 not paused by VM 0 debug ops ($r)"
else
    echo "FAIL: VM 1 unexpectedly paused ($r)"; FAILS=$((FAILS+1))
fi

# --- VM termination: finite VM halts, then regs reports halted ---
for i in $(seq 1 20); do
    send "vm 257"; recv r
    if echo "$r" | grep -q "halted"; then break; fi
    sleep 0.3
done
[ "$(echo "$r" | grep -c halted)" = "1" ] && echo "PASS: finite VM reached halted" \
    || { echo "FAIL: finite VM not halted"; FAILS=$((FAILS+1)); }
send "regs"; recv r
[ "$r" = "halted" ] && echo "PASS: regs on halted VM reports halted" \
    || { echo "FAIL: regs on halted VM (got $r)"; FAILS=$((FAILS+1)); }

exec 3<&-
kill "$DPID" 2>/dev/null || true
if [ "$FAILS" -eq 0 ]; then echo "=== THREADPOOL SEMANTICS TESTS PASSED ==="; else echo "=== $FAILS FAILURES ==="; exit 1; fi
