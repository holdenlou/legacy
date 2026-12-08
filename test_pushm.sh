#!/bin/bash
# PUSHM / PUSHMX: push one block of memory as a single stack object.
#
# One VM word is 8 bytes, so the structs below are whole words and PUSHM/PUSHMX
# take a BYTE count (a multiple of 8 here).
#
# Checks that
#   - a 24-byte struct lands on the stack byte for byte, so three POPs return
#     its three words in memory order with their exact bits;
#   - SP grows by exactly `size` (LDSP reads an ADDRESS, so it shrinks by size);
#   - size 0 does not move SP at all;
#   - no general register and no flag is touched (A/C survive, and a Z=1 from
#     CMP before PUSHM still drives the JNZ after it);
#   - PUSHMX takes the address from a register - the form a compiler needs for a
#     member, an array element or anything behind a REF;
#   - a source that overlaps the pushed block is copied the memmove way in BOTH
#     directions (dst above the source -> backward, dst below -> forward);
#   - the assembler and the disassembler agree on both encodings.
set -e
# In an MSYS2 shell /mingw64 carries the compiler runtime; a shell that already
# has a working build (the hermes host) must keep its own PATH, or the Qt6
# DLLs the simulator links against are not found and it exits silently.
case ":$PATH:" in
    *":/mingw64/bin:"*) ;;
    *) export PATH=/mingw64/bin:/usr/bin:$PATH ;;
esac
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

T="${PUSHM_T:-/tmp/pushmtest}"   # native path when the MSYS layer does not translate
rm -rf "$T" && mkdir -p "$T"
DASM="${DASM:-../../dasm/build/dasm}"
DLINK="${DLINK:-../../dasm/build/dlink}"
DISASM="${DISASM:-../../dasm/build/disasm}"
FAILS=0
ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS+1)); }

build() {   # build <name>
    "$DASM" "$T/$1.asm" -o "$T/$1.obj" >/dev/null
    "$DLINK" "$T/$1.obj" -o "$T/$1.bin" >/dev/null
}

# ---------------------------------------------------------------- 1. PUSHM ----
cat > "$T/pushm.asm" <<'EOF'
    ; ---- a 24-byte struct at 0x0100: 1111 2222 3333 (8-byte words) ----
    LDI A, 0x1111
    ST A, 0x0100
    LDI A, 0x2222
    ST A, 0x0108
    LDI A, 0x3333
    ST A, 0x0110

    LDSP B              ; sp before
    ST B, sp0

    LDI A, 0xAAAA       ; must survive the push
    LDI C, 0xCCCC       ; must survive too
    CMP A, 0xAAAA       ; Z = 1
    PUSHM 0x0100, 24    ; the whole struct, one stack object
    JNZ bad_flags       ; flags untouched -> Z is still 1 -> not taken

    OUT A               ; 0xAAAA
    OUT C               ; 0xCCCC

    LDSP B              ; LDSP reads an ADDRESS (ss - sp), so the push made it
    LD A, sp0           ; SMALLER: before - after is the byte count
    SUB A, B
    OUT A               ; 24

    ; the block starts at the SP address, so POP returns its words in memory
    ; order: 1111 2222 3333
    POP A
    OUT A
    POP A
    OUT A
    POP A
    OUT A

    ; ---- size 0 is a no-op: SP must not move ----
    LDSP B
    ST B, sp0
    PUSHM 0x0100, 0
    LDSP B
    LD A, sp0
    SUB A, B
    OUT A               ; 0
    HALT

bad_flags:
    LDI A, 0xDEAD
    OUT A
    HALT

    .data
sp0: .byte 0 0 0 0 0 0 0 0
EOF
build pushm

# --------------------------------------------------------------- 2. PUSHMX ---
cat > "$T/pushmx.asm" <<'EOF'
    ; ---- struct at 0x0200: 0A1B 0C3D ----
    LDI A, 0x0A1B
    ST A, 0x0200
    LDI A, 0x0C3D
    ST A, 0x0208

    ; ---- register address, no overlap ----
    LDI C, 0x0200
    PUSHMX C, 16
    POP A
    OUT A
    POP A
    OUT A               ; 0A1B 0C3D

    ; ---- dst ABOVE the source (backward copy): src = dst - 8 --------------
    ; sp is 0 here, so the source sits at ss-40..ss-17 and the push lands at
    ; ss-32..ss-9: the two blocks overlap by 16 bytes, so only a backward copy
    ; returns AAAA BBBB CCCC.
    LDSP B              ; B = ss
    MOV C, B
    SUB C, 40           ; src = ss-40
    LDI A, 0xAAAA
    STX C, A
    ADD C, 8
    LDI A, 0xBBBB
    STX C, A
    ADD C, 8
    LDI A, 0xCCCC
    STX C, A            ; ss-24 (the last source word)
    LDI A, 0xEEEE       ; the make-weight push (dst = ss-8-24 = ss-32)
    PUSH A
    LDSP B              ; B = ss-8
    MOV C, B
    SUB C, 32           ; src = ss-40
    PUSHMX C, 24
    LDSP B              ; B = ss-32
    MOV C, B
    LDX A, C
    OUT A               ; AAAA
    ADD C, 8
    LDX A, C
    OUT A               ; BBBB
    ADD C, 8
    LDX A, C
    OUT A               ; CCCC  (a forward copy yields AAAA AAAA AAAA)
    POP A
    POP A
    POP A
    POP A               ; stack empty again (24 + the make-weight word)

    ; ---- dst BELOW the source (forward copy): src = dst + 8 --------------
    ; The make-weight push IS the second source word (0xDDDD): PUSHMX copies
    ; from ss-16 while sp is 8, so dst = ss-24 and the blocks overlap by 8.
    LDI A, 0xDDDD
    PUSH A              ; ss-8 = DDDD, sp = 8
    LDSP B              ; B = ss-8
    MOV C, B
    SUB C, 8            ; C = ss-16
    LDI A, 0xCCCC
    STX C, A            ; source = CCCC DDDD
    PUSHMX C, 16        ; dst = ss-24
    LDSP B              ; B = ss-24
    MOV C, B
    LDX A, C
    OUT A               ; CCCC
    ADD C, 8
    LDX A, C
    OUT A               ; DDDD  (a backward copy yields DDDD DDDD)
    POP A
    POP A
    POP A               ; 16 pushed + the make-weight word
    HALT
EOF
build pushmx

# ------------------------------------------------------------------ encoding --
if "$DISASM" "$T/pushm.bin" 2>/dev/null | grep -q "PUSHM 256, 24"; then
    ok "disasm PUSHM 256, 24"
else
    bad "disasm PUSHM ($("$DISASM" "$T/pushm.bin" 2>/dev/null | grep -i pushm | head -2))"
fi
if "$DISASM" "$T/pushmx.bin" 2>/dev/null | grep -q "PUSHMX C, 16"; then
    ok "disasm PUSHMX C, 16"
else
    bad "disasm PUSHMX ($("$DISASM" "$T/pushmx.bin" 2>/dev/null | grep -i pushmx | head -2))"
fi

# -------------------------------------------------------------- run + check ---
outs() {   # outs <bin> -> the OUT values, space separated
    ./build/davm$EXE "$1" 2>&1 | sed -n 's/^\[OUT\] r[0-9] = \([0-9]*\) .*/\1/p' | tr '\n' ' ' | sed 's/ $//'
}

EXPECT1="43690 52428 24 4369 8738 13107 0"
GOT1=$(outs "$T/pushm.bin")
if [ "$GOT1" = "$EXPECT1" ]; then
    ok "PUSHM layout / SP / flags / registers ($GOT1)"
else
    bad "PUSHM values: got [$GOT1] want [$EXPECT1]"
fi

EXPECT2="2587 3133 43690 48059 52428 52428 56797"
GOT2=$(outs "$T/pushmx.bin")
if [ "$GOT2" = "$EXPECT2" ]; then
    ok "PUSHMX register address + overlap both ways ($GOT2)"
else
    bad "PUSHMX values: got [$GOT2] want [$EXPECT2]"
fi

echo "=== PUSHM TESTS DONE ($FAILS failures) ==="
[ "$FAILS" -eq 0 ] || exit 1
