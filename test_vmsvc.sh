#!/bin/bash
# VM host service (msg 12): a guest LOADs a bin into a new VM (resources only, no
# instructions run) and later STARTs it by id.
#
#   scenario 1  load only            -> the child never runs (no 'K')
#   scenario 2  load then start      -> the child runs, prints 'K' and reports back
#   scenario 3  start an id nobody loaded -> status 4
#
# One VM word is 8 bytes: a SEND block is
#   target (8) | msg_id (8) | len in BYTES (8) | payload at +24
# and the interrupt frame puts the payload bytes at D+56 (D = LDSP inside a
# CALLed helper from handler 0).
#
# The guest is hand-written asm built here; the child is a PRINT plus one SEND.
set -e
mkdir -p build/test-tmp

cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)
RUNDIR=$(pwd)
T=build/test-tmp/vmsvc
rm -rf "$T" && mkdir -p "$T"
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
FAILS=0

ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS+1)); }
kill_davm() {
    if command -v pkill >/dev/null 2>&1; then pkill -f 'build/davm$EXE' 2>/dev/null || true
    else taskkill //F //IM davm.exe >/dev/null 2>&1 || true; fi
}
waitfor() {
    local i=0
    while [ $i -lt ${3:-40} ]; do
        grep -q "$2" "$1" 2>/dev/null && return 0
        sleep 0.2; i=$((i+1))
    done
    return 1
}
# run_node <logbase> <bin>: starts the node from $T, so "child.bin" resolves.
# The log paths are absolute because the subshell cds into $T first, and the
# bin argument is reduced to its bare name for the same reason.
run_node() {
    local bin="${2##*/}"
    ( cd "$T" && exec "$RUNDIR/build/davm$EXE" "$bin" > "$RUNDIR/$T/$1.log" 2> "$RUNDIR/$T/$1.err" ) &
    echo $! > "$T/$1.pid"
}

# ---------- child: print 'K', tell VM 256 it is done, halt ----------
cat > "$T/child.asm" <<'EOF'
    LDI A, kb
    SEND
    LDI A, db
    SEND
    HALT

    .data
; PRINT 'K'
kb:
    .byte 0x01 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x02 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x01 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x4B
; "done" to VM 256: msg 7, no payload
db:
    .byte 0x00 0x01 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x07 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x00 0x00 0x00 0x00 0x00 0x00 0x00 0x00
EOF
"$DASM" "$T/child.asm" -o "$T/child.obj" >/dev/null 2>&1
"$DLINK" "$T/child.obj" -o "$T/child.bin" >/dev/null 2>&1

# ---------- parent: LOAD "child.bin", keep the id, optionally START ----------
make_parent() {   # $1 = start|nostart, $2 = output name
    local with_start="$1" out="$2"
    {
        cat <<'EOF'
    LDI A, mb
    SEND
w1:
    LD A, got
    LDI B, 1
    CMP A, B
    JZ loaded
    IDLE
    JMP w1
loaded:
EOF
        if [ "$with_start" = start ]; then
            cat <<'EOF'
    LDI A, sb
    SEND
w2:
    LD A, got
    LDI B, 2
    CMP A, B
    JZ started
    IDLE
    JMP w2
started:
    ; wait for the child's own message before we halt: the node exits when its
    ; command-line VMs are gone, and the child must get its chance to run
w3:
    LD A, got
    LDI B, 3
    CMP A, B
    JZ done
    IDLE
    JMP w3
done:
EOF
        fi
        cat <<'EOF'
    HALT

    SECTION INTERRUPT
INTHANDLER0:
    CALL hsave
    IRET
    ENDSECTION

; one message = got + 1; a VM-service answer carries the vm id at payload+16,
; and the payload starts at D+56 inside this CALLed helper.
hsave:
    LDSP D
    MOV A, D
    LDI B, 72
    ADD A, B
    LDBX A, A          ; id low byte
    STB A, sb_id_lo
    MOV A, D
    LDI B, 73
    ADD A, B
    LDBX A, A          ; id high byte
    STB A, sb_id_hi
    LD A, got
    INC A
    ST A, got
    RET

    .data
got:
    .byte 0x00 0x00 0x00 0x00 0x00 0x00 0x00 0x00
; LOAD block: host, VM(12), len 25, kind 1, id 0, "child.bin"
; Every field is one 8-byte word: kind | id | path at payload+16.
mb:
    .word 1
    .word 12
    .word 25
    .word 1
    .word 0
    .byte 0x63 0x68 0x69 0x6C 0x64 0x2E 0x62 0x69 0x6E
; START block: host, VM(12), len 16, kind 2, id (patched by the handler)
sb:
    .word 1
    .word 12
    .word 16
    .word 2
sb_id_lo:
    .byte 0x00
sb_id_hi:
    .byte 0x00
    .byte 0x00 0x00 0x00 0x00 0x00 0x00
EOF
    } > "$T/$out.asm"
    "$DASM" "$T/$out.asm" -o "$T/$out.obj" >/dev/null 2>&1
    "$DLINK" "$T/$out.obj" -o "$T/$out.bin" >/dev/null 2>&1
}
make_parent nostart p_nostart
make_parent start   p_start

# ---------- 1: load only ----------
kill_davm; sleep 0.5
run_node l1 "$T/p_nostart.bin@1"
waitfor "$T/l1.err" "kind=1 .*status 0" 30 || true
sleep 1
kill "$(cat "$T/l1.pid")" 2>/dev/null || true
sleep 0.5; kill_davm
grep -q "kind=1 id=0 len=25 -> status 0 (vm 257)" "$T/l1.err" \
    && ok "LOAD answered with the new VM id (257)" || bad "no LOAD answer with id 257"
grep -q "\[VM 257\] loaded" "$T/l1.err" \
    && ok "the child image was loaded (resources created)" || bad "no [VM 257] loaded line"
grep -q "K" "$T/l1.log" && bad "the child ran before it was started" \
    || ok "loading does not start the VM (no output from it)"

# ---------- 2: load then start ----------
kill_davm; sleep 0.5
run_node l2 "$T/p_start.bin@1"
waitfor "$T/l2.log" "K" 40 || true
sleep 0.5
kill "$(cat "$T/l2.pid")" 2>/dev/null || true
sleep 0.5; kill_davm
grep -q "kind=2 id=257 len=16 -> status 0 (vm 257)" "$T/l2.err" \
    && ok "START answered for the loaded id" || bad "no START answer for 257"
grep -q "K" "$T/l2.log" && ok "the started VM ran (printed K)" || bad "the child did not run after START"
grep -q "\[VM 257\].*exit code" "$T/l2.err" && ok "the child ran to completion" || bad "the child never finished"

# ---------- 3: START an id that nobody loaded ----------
cat > "$T/badstart.asm" <<'EOF'
    LDI A, sb
    SEND
    IDLE
    HALT

    SECTION INTERRUPT
INTHANDLER0:
    CALL h
    IRET
    ENDSECTION
h:
    RET

    .data
; START block: host, VM(12), len 16, kind 2, id 999 (nothing loaded it)
sb:
    .word 1
    .word 12
    .word 16
    .word 2
    .word 999
EOF
"$DASM" "$T/badstart.asm" -o "$T/badstart.obj" >/dev/null 2>&1
"$DLINK" "$T/badstart.obj" -o "$T/badstart.bin" >/dev/null 2>&1
kill_davm; sleep 0.5
run_node l3 "$T/badstart.bin@1"
waitfor "$T/l3.err" "kind=2 .*status 4" 30 || true
kill "$(cat "$T/l3.pid")" 2>/dev/null || true
sleep 0.5; kill_davm
grep -q "kind=2 .*status 4" "$T/l3.err" \
    && ok "START refuses an id that was never loaded" || bad "START of an unknown id was not refused"

echo
if [ $FAILS -eq 0 ]; then echo "ALL VM SERVICE TESTS PASSED"; else echo "$FAILS FAILURE(S)"; exit 1; fi
