#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# Verify threadpool mode + debugger: pause/single-step/continue work on a VM
# scheduled by worker threads (not a dedicated pthread).
set -e
mkdir -p build/test-tmp

export PATH=/mingw64/bin:/usr/bin:$PATH
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

T=build/test-tmp/tpdbg
rm -rf "$T" && mkdir -p "$T"

cat > "$T/b.dasic" <<'EOF'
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
../../dasic/build/dasic "$T/b.dasic" "$T/b.asm"
../../dasm/build/dasm "$T/b.asm" -o "$T/b.obj"
"$RT_MK" "$T/r.obj"
../../dasm/build/dlink "$T/b.obj" "$T/r.obj" -o "$T/b.bin"

kill_davm() {
    if command -v pkill >/dev/null 2>&1; then
        pkill -f 'build/davm$EXE' 2>/dev/null || true
    else
        powershell -Command "Stop-Process -Name davm -Force -ErrorAction SilentlyContinue" 2>/dev/null || true
    fi
}
kill_davm
sleep 1

PORT=8770
./build/davm$EXE --mode threadpool --workers 2 --debug-port $PORT "$T/b.bin@1" &
DPID=$!
sleep 1

exec 3<>/dev/tcp/127.0.0.1/$PORT
read -r banner <&3
echo "BANNER: $banner"

send() { echo "$1" >&3; }
recv() { read -r -t 3 "$1" <&3; }

send "select 256"; recv r; echo "T1 select: $r"
send "regs";     recv r; echo "T2 regs(running): $r"
send "pause";    recv r; echo "T3 pause: $r"
sleep 0.5
send "regs";     recv r; echo "T4 regs(paused): $r"
PC1=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
send "sa";       recv r; echo "T5 sa: $r"
PC2=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
[ "$PC1" != "$PC2" ] && echo "PASS: single-step advanced PC ($PC1 -> $PC2)" \
                      || echo "FAIL: PC did not advance on sa"
# Instruction sizes vary (a 64-bit immediate is 8 bytes), so the breakpoint
# names a real statement from the debug info, not a fixed address.
BP=$(awk '$1 == "STATEMENT" && $2 == 0 && $3 == 10 { print $5; exit }' "$T/b.dbg")
[ -n "$BP" ] || { echo "FAIL: no STATEMENT record in b.dbg"; exit 1; }
send "b $BP"; recv r; echo "T6 b: $r"
send "c";       recv r; echo "T7 c: $r"
PC3=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
[ "$PC3" = "$BP" ] && echo "PASS: continue hit breakpoint $BP" \
                       || echo "FAIL: continue hit $PC3"

exec 3<&-
kill "$DPID" 2>/dev/null || true
echo "THREADPOOL DEBUG TEST DONE"
