#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# DAVM_FLAT64: the program is the upper half of the guest's address space.
# Checks the three sides agree - the linker hands a rodata label out as
# 0x8000 + program offset, read16 serves it from the program image, write16
# refuses it, and more than 32 KB of data is rejected at load instead of
# silently aliasing the window.
set -e
mkdir -p build/test-tmp

cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

T=build/test-tmp/windowtest
PY=${PY:-python}
TW=$(cygpath -m "$T" 2>/dev/null || echo "$T")
TW=$(cygpath -m "$T" 2>/dev/null || echo "$T")
rm -rf "$T" && mkdir -p "$T"
DASIC=../../dasic/build/dasic
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
DAVM=./build/davm
FAILS=0
ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS+1)); }

build() {   # build <asm-or-dasic> <basename> [dasic]
    if [ "$3" = "dasic" ]; then "$DASIC" "$1" "$T/$2.asm"; fi   # .asm sources are already in $T
    "$DASM" "$T/$2.asm" -o "$T/$2.obj" 2>/dev/null
    "$RT_MK" "$T/rt.obj" 2>/dev/null
    "$DLINK" "$T/$2.obj" "$T/rt.obj" -o "$T/$2.bin" 2>/dev/null
}

# ---------- 1) a rodata literal is read through the window ----------
printf 'MODE ADVANCE\nPRINT "WINDOW OK\\n"\nEND\n' > "$T/str.dasic"
build "$T/str.dasic" str dasic
OUT=$("$DAVM" "$T/str.bin" 2>"$T/str.err")
if echo "$OUT" | grep -q "WINDOW OK"; then
    ok "rodata literal printed through the 0x8000 window"
else
    bad "rodata literal printed through the 0x8000 window (got: $OUT)"
    sed -n '1,5p' "$T/str.err"
fi

# ---------- 2) the linker's immediate really is a window address ----------
# LDI A, __str0 is the first instruction: opcode, reg, then one 8-byte immediate.
# The DB6 header is parsed by scripts/dbinfo.py (struct, one field per name) so
# this file carries no offsets of its own.
NL=$($PY ../../scripts/dbinfo.py "$TW/str.bin" name_len | cut -d= -f2)
CODE=$($PY ../../scripts/dbinfo.py "$TW/str.bin" code_len | cut -d= -f2)
ROD=$($PY ../../scripts/dbinfo.py "$TW/str.bin" rodata_len | cut -d= -f2)
IMM=$($PY ../../scripts/dbinfo.py "$TW/str.bin" --imm=0)
echo "  code_len=$CODE rodata_len=$ROD first LDI imm=$IMM"
# The program window starts at 2^63 (the middle of the address space), so a
# rodata label is 0x8000000000000000 + a segment offset. bash arithmetic is
# signed 64-bit, hence the comparison in python.
VERDICT=$($PY -c "
import sys
imm, code, rod = int(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
base = 1 << 63
print('ok 0x%x' % (imm - base) if imm >= base and imm - base < code + rod else 'bad 0x%x' % imm)
" "$IMM" "$CODE" "$ROD")
case "$VERDICT" in
    ok*) ok "rodata label is 2^63 + a program offset (${VERDICT#ok })" ;;
    *)   bad "rodata label is not inside the program window ($VERDICT)" ;;
esac

# ---------- 3) a store into the window is refused, the VM keeps running ----------
cat > "$T/st.asm" <<'EOF'
    LDI A, 0x8000
    ; The program window starts at 2^63 - 0x8000 is ordinary DATA now.
    ST A, 0x8000000000000000   ; read-only program window
    LDI A, 123
    PUSH A
    .args 1
    CALL PNUM              ; the DASIC runtime entry (__print_num is gone)
    HALT
EOF
build "$T/st.asm" st
OUT=$("$DAVM" "$T/st.bin" 2>"$T/st.err" || true)
if grep -q "write to read-only program window 0x8000000000000000" "$T/st.err"; then
    ok "store into the program window is rejected"
else
    bad "store into the program window is rejected (no diagnostic)"
fi
if echo "$OUT" | grep -q "123"; then
    ok "the guest continues after the rejected store"
else
    bad "the guest continues after the rejected store (got: $OUT)"
fi

# ---------- 4) more than 32 KB of data is ordinary in 64-bit mode ----------
# The window is bounded by DAVM_MEM_LIMIT (1 GB on the host tool), not by the
# old 0x8000 split: 160 KB of globals must load and run untouched.
cat > "$T/big.dasic" <<'EOF'
MODE ADVANCE
DIM BIG[20000] AS INT ;big global array
FUNCTION MAIN() RETURNS INT
;touch the array
;RETURN: 0
BEGIN
LET BIG[0] = 1
END
EOF
build "$T/big.dasic" big dasic
set +e
"$DAVM" "$T/big.bin" >"$T/big.out" 2>"$T/big.err"
RC=$?
set -e
if [ $RC -eq 0 ] && ! grep -q "oob\|stack full\|heap full" "$T/big.err"; then
    ok "a 160 KB data segment loads and runs (no 32 KB cap any more)"
else
    bad "a 160 KB data segment failed (rc=$RC)"
    sed -n '1,5p' "$T/big.err"
fi

echo "================"
if [ $FAILS -eq 0 ]; then echo "WINDOW TESTS PASSED"; else echo "WINDOW TESTS FAILED ($FAILS)"; exit 1; fi
