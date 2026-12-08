#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# ADD/SUB immediate forms: the encoding (0x26/0x27, 8-byte immediate, SP allowed)
# and the arithmetic itself. The behaviour half goes through the real chain
# (dasic -> dasm -> dlink) because a raw asm program has no way to print: the
# runtime's PRINT path is DASIC's, and the old __print_num/__print_chr helpers
# this test used no longer exist in the davm64 runtime.
set -e
mkdir -p build/test-tmp
export PATH=/mingw64/bin:/usr/bin:$PATH
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

T=build/test-tmp/arithimm
rm -rf "$T" && mkdir -p "$T"
DASIC=../../dasic/build/dasic
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
DISASM=../../dasm/build/disasm
FAILS=0
ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS+1)); }
kill_davm() { powershell -Command "Stop-Process -Name davm -Force -ErrorAction SilentlyContinue" 2>/dev/null || true; }

# ---------- 1) arithmetic through DASIC: 10+5-3=12, 100-250+150 wraps to 0 ----------
cat > "$T/arith.dasic" <<'EOF'
MODE ADVANCE
FUNCTION MAIN() RETURNS INT
;arith immediates
;RETURN: 0
BEGIN
DIM X AS INT ; result
LET X = 10 + 5 - 3
PRINT X
PRINT " "
LET X = 100 - 250 + 150
PRINT X
END
EOF
"$DASIC" "$T/arith.dasic" "$T/arith.asm"
"$DASM" "$T/arith.asm" -o "$T/arith.obj"
"$RT_MK" "$T/rt.obj"
"$DLINK" "$T/arith.obj" "$T/rt.obj" -o "$T/arith.bin"

kill_davm; sleep 1
OUT=$(timeout 20 ./build/davm$EXE "$T/arith.bin" 2>/dev/null)
NORM=$(printf '%s' "$OUT" | tr -d '\r' | tr '\n' ' ')
if printf '%s' "$NORM" | grep -q "12 0"; then
    ok "ADD/SUB with an immediate: 10+5-3=12 and 100-250+150=0"
else
    bad "ADD/SUB immediate arithmetic (output: '$NORM')"
fi

# ---------- 2) the assembler's own encoding: 0x26/0x27, imm64, SP allowed ----------
cat > "$T/dis.asm" <<'EOF'
    ADD A, 5
    SUB B, 65535
    ADD SP, 8
    SUB SP, 8
    HALT
EOF
"$DASM" "$T/dis.asm" -o "$T/dis.obj"
"$DLINK" "$T/dis.obj" -o "$T/dis.bin" >/dev/null 2>&1

D2=$("$DISASM" "$T/dis.bin" 2>/dev/null || true)
echo "$D2" | grep -q "ADD A, #5"        && ok "disasm: ADD A, #5"        || bad "disasm ADD A"
echo "$D2" | grep -q "SUB B, #65535"    && ok "disasm: SUB B, #65535"    || bad "disasm SUB B"
echo "$D2" | grep -q "ADD SP, #8"       && ok "disasm: ADD SP, #8"       || bad "disasm ADD SP"
echo "$D2" | grep -q "SUB SP, #8"       && ok "disasm: SUB SP, #8"       || bad "disasm SUB SP"

# The immediate is one 8-byte word: opcode, register, then 8 bytes of value.
BYTES=$(echo "$D2" | grep "ADD A, #5" | sed 's/^0x[0-9a-f]* *//; s/ *ADD.*//')
if [ "$BYTES" = "26 00 05 00 00 00 00 00 00 00" ]; then
    ok "ADDI encodes as 26 rd + imm64"
else
    bad "ADDI bytes are '$BYTES'"
fi

echo "=== ARITH-IMM TESTS DONE ($FAILS failures) ==="
[ "$FAILS" -eq 0 ] || exit 1
