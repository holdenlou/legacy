#!/usr/bin/env python3
"""FILE host service test - runs against a DAVM cluster node.

A guest calls the node's file service as host imports 65..74 (one FCALLR per
operation): the call runs in the guest's own thread and the host moves the bytes
between the file and the guest's data window during the call, so file data never
travels with the call - which is why a 16-bit VM can still read a file larger
than 4 GB. The older message id (FILE, 14) is still served for guests built
before the imports existed; this suite drives the library, i.e. the imports.

Programs are plain DASIC using dasic/runtime/file.dasic, i.e. the same
interface a user gets.

Scenarios
  1  create + write text                      7  invalid handle
  2  read back and verify the bytes           8  double CLOSE
  3  binary round trip (0..255)               9  two VMs on one file at once
  4  SEEK positioning                        10  VM exit releases its handles
  5  EOF / short read                        11  illegal paths
  6  missing file                            12  large file, 4 KB chunks
  13 sparse file over 4 GB (STAT, high SEEK, high READ/WRITE, 64 KB and 4 GB
     boundary crossings, and two VMs reading different regions)
  15 FLUSH puts the bytes on the disk while the handle is still open
  16 a 10 MiB + 16 KiB file is written in 16 KiB blocks and FLUSH cuts the
     file at the length actually written

Usage:
  test_file.py --exe <node exe> --dasic <dasic> --dasm <dasm> --dlink <dlink>
               --runtime <runtime.dasic> --file-dasic <runtime/file.dasic>
               [--port N] [--sparse-gb N]
"""

import argparse
import atexit
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

PASS = 0
FAIL = 0


def check(cond, msg):
    global PASS, FAIL
    if cond:
        PASS += 1
        print("PASS: %s" % msg, flush=True)
    else:
        FAIL += 1
        print("FAIL: %s" % msg, flush=True)
    return cond


def build_program(dasic, dasm, dlink, runtime_asm, workdir, name, source):
    """.dasic -> .asm -> .obj -> (.obj + runtime.obj) -> .bin"""
    src = os.path.join(workdir, name + ".dasic")
    asm = os.path.join(workdir, name + ".asm")
    obj = os.path.join(workdir, name + ".obj")
    rt_obj = os.path.join(workdir, "runtime.obj")
    bin_ = os.path.join(workdir, name + ".bin")

    with open(src, "w", encoding="ascii", newline="\n") as fh:
        fh.write(source)

    # The runtime is rebuilt in every run on purpose: a cached runtime.obj with
    # an older ABI links without a warning and misreads every frame.
    rt_asm = os.path.join(workdir, "runtime.asm")
    p = subprocess.run([dasic, runtime_asm, rt_asm], capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if p.returncode != 0:
        print("runtime compile failed:\n%s%s" % (p.stdout, p.stderr))
        return None
    steps = ((dasm, [rt_asm, "-o", rt_obj]),
             (dasic, [src, asm]),
             (dasm, [asm, "-o", obj]),
             (dlink, [obj, rt_obj, "-o", bin_]))
    for exe, args in steps:
        p = subprocess.run([exe] + args, capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        if p.returncode != 0:
            print("build step failed: %s\n%s%s" % (exe, p.stdout, p.stderr))
            return None
    return bin_


class Client:
    """One debug/control connection (the protocol is line based)."""

    def __init__(self, port, timeout=10.0):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout)
        self.buf = b""
        self.banner = self.line()
        assert self.banner.startswith("DAVM debugger"), self.banner

    def line(self, timeout=10.0):
        self.sock.settimeout(timeout)
        while b"\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                return ""
            self.buf += chunk
        raw, self.buf = self.buf.split(b"\n", 1)
        return raw.decode(errors="replace").rstrip("\r")

    def cmd(self, text, timeout=10.0):
        self.sock.sendall(text.encode() + b"\n")
        return self.line(timeout)

    def start_bin(self, name, path, count=1, debug=0):
        data = open(path, "rb").read()
        ack = self.cmd("start %s %d %d %d" % (name, count, debug, len(data)))
        if ack != "OK":
            return ack
        self.sock.sendall(data)
        return self.line()

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


class Stream:
    """Accumulating reader for one of the node's output files.

    The node's stdout is the VM output stream and its stderr carries the host's
    own lines; they are read separately because merging them chops the guest's
    PRINT bytes up with the service's per-request logging."""

    def __init__(self, path):
        self.path = path
        self.text = ""
        self.pos = 0

    def new(self):
        try:
            with open(self.path, "r", encoding="utf-8", errors="replace") as fh:
                fh.seek(self.pos)
                chunk = fh.read()
                self.pos = fh.tell()
        except OSError:
            return ""
        self.text += chunk
        return chunk

    def mark(self):
        self.new()
        return len(self.text)

    def since(self, mark):
        return self.text[mark:]

    def wait(self, marker, timeout=15.0, mark=0):
        end = time.time() + timeout
        while time.time() < end:
            self.new()
            if marker in self.text[mark:]:
                return self.text[mark:]
            time.sleep(0.05)
        return None


def kill_node(proc):
    """Never leave a node behind: a crashed run used to keep the port (and its
    log files) so the next run talked to a node nobody could read."""
    try:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)
    except Exception:
        pass


def wait_for_port(port, timeout=20.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            with socket.create_connection(("127.0.0.1", port), 1):
                return True
        except OSError:
            time.sleep(0.1)
    return False


# ---------------------------------------------------------------- guest sources

PROLOGUE = "MODE EXPERT\nINCLUDE \"%s\"\n\n"


def src(header, body):
    return header + body


BUF64 = "DIM BUF[64] AS BYTE ; data buffer\n"


def fill_helper(n=64):
    return ("""FUNCTION FILL(S AS STRING, N AS INT) RETURNS INT
; copy up to N characters of S into BUF as bytes
;PARAM S: text
;PARAM N: maximum characters
;RETURN: characters copied
BEGIN
    DIM I AS INT ; index
    LET I = 0
FILL-LOOP:
    IF I >= N THEN GOTO FILL-DONE
    IF S[I] = 0 THEN GOTO FILL-DONE
    LET BUF[I] = S[I] & 255
    LET I = I + 1
    GOTO FILL-LOOP
FILL-DONE:
    RETURN I
END

FUNCTION SHOW(N AS UINT) RETURNS INT
; print the first N bytes of BUF
;PARAM N: byte count
;RETURN: 0
BEGIN
    DIM I AS INT ; index
    LET I = 0
SHOW-LOOP:
    IF I >= N THEN GOTO SHOW-DONE
    PUTC(BUF[I])
    LET I = I + 1
    GOTO SHOW-LOOP
SHOW-DONE:
    RETURN 0
END
""")


def prog_text(lib):
    """1 + 2: create, write text, close, reopen, read back, verify."""
    body = BUF64 + """DIM H AS UINT32 ; handle
DIM N AS UINT ; byte count
""" + fill_helper() + """
LET N = FILL("hello file", 10)
LET H = FILE-OPEN("t1.txt", FILE-MODE-CREATE)
PRINT "T1-OPEN=", FILE-STATUS, " H=", H, "\\n"
LET N = FILE-WRITE(H, 0, N, REF BUF)
PRINT "T1-WRITE=", N, " S=", FILE-STATUS, "\\n"
PRINT "T1-CLOSE=", FILE-CLOSE(H), "\\n"
; reopen for reading and compare what comes back
LET H = FILE-OPEN("t1.txt", FILE-MODE-READ)
PRINT "T1-RDOPEN=", FILE-STATUS, "\\n"
LET N = FILE-READ(H, 0, 10, REF BUF)
PRINT "T1-READ=", N, " S=", FILE-STATUS, " DATA="
SHOW(N)
PRINT "\\n"
PRINT "T1-RDCLOSE=", FILE-CLOSE(H), "\\n"
PRINT "T1-STAT=", FILE-STAT("t1.txt"), " SIZE=", FILE-SIZE, " TYPE=", FILE-COUNT, "\\n"
PRINT "T1DONE\\n"
"""
    return src(PROLOGUE % lib, body)


def prog_binary(lib):
    """3: 256 distinct byte values, written and read back byte for byte."""
    body = """DIM BUF[256] AS BYTE ; data buffer
DIM H AS UINT32 ; handle
DIM N AS UINT ; byte count
DIM I AS INT ; index
DIM BAD AS INT ; mismatches

FUNCTION MK() RETURNS INT
; fill BUF with the byte values 0..255
;RETURN: 0
BEGIN
    LET I = 0
MK-LOOP:
    IF I >= 256 THEN GOTO MK-DONE
    LET BUF[I] = I & 255
    LET I = I + 1
    GOTO MK-LOOP
MK-DONE:
    RETURN 0
END

MK()
LET H = FILE-OPEN("t2.bin", FILE-MODE-CREATE)
LET N = FILE-WRITE(H, 0, 256, REF BUF)
PRINT "BIN-WRITE=", N, " S=", FILE-STATUS, "\\n"
FILE-CLOSE(H)
; read into the same buffer after scrambling it, so a stale buffer cannot pass
LET I = 0
MK-CLR:
IF I >= 256 THEN GOTO MK-CLRD
LET BUF[I] = 0
LET I = I + 1
GOTO MK-CLR
MK-CLRD:
LET H = FILE-OPEN("t2.bin", FILE-MODE-READ)
LET N = FILE-READ(H, 0, 256, REF BUF)
LET I = 0
LET BAD = 0
BIN-CHK:
IF I >= 256 THEN GOTO BIN-CHKD
IF BUF[I] != (I & 255) THEN GOTO BIN-BAD
GOTO BIN-NEXT
BIN-BAD:
LET BAD = BAD + 1
BIN-NEXT:
LET I = I + 1
GOTO BIN-CHK
BIN-CHKD:
PRINT "BIN-READ=", N, " BAD=", BAD, "\\n"
IF BAD != 0 THEN GOTO BIN-FAIL
PRINT "BINOK\\n"
GOTO BIN-DONE
BIN-FAIL:
PRINT "BINBAD\\n"
BIN-DONE:
PRINT "BIN-CLOSE=", FILE-CLOSE(H), "\\n"
"""
    return src(PROLOGUE % lib, body)


def prog_seek(lib):
    """4: SEEK from BEGIN/CURRENT/END, and a read at the sought offset."""
    body = BUF64 + """DIM H AS UINT32 ; handle
DIM N AS UINT ; byte count
DIM P AS UINT64 ; position
""" + fill_helper() + """
LET N = FILL("0123456789", 10)
LET H = FILE-OPEN("t4.txt", FILE-MODE-CREATE)
FILE-WRITE(H, 0, N, REF BUF)
; SEEK from BEGIN
LET P = FILE-SEEK(H, 4, FILE-SEEK-BEGIN)
PRINT "S1-POS=", P, " S=", FILE-STATUS, "\\n"
LET N = FILE-READ(H, 4, 3, REF BUF)
PRINT "S1-DATA="
SHOW(N)
PRINT "\\n"
; SEEK from END, backwards
LET P = FILE-SEEK(H, 0 - 2, FILE-SEEK-END)
PRINT "S2-POS=", P, " S=", FILE-STATUS, "\\n"
LET N = FILE-READ(H, 8, 2, REF BUF)
PRINT "S2-DATA="
SHOW(N)
PRINT "\\n"
; SEEK from CURRENT: at 8 after S2, +0 stays there
LET P = FILE-SEEK(H, 0, FILE-SEEK-CURRENT)
PRINT "S3-POS=", P, " S=", FILE-STATUS, "\\n"
PRINT "S4-END=", FILE-SEEK(H, 0, FILE-SEEK-END), "\\n"
PRINT "SEEKDONE\\n"
FILE-CLOSE(H)
"""
    return src(PROLOGUE % lib, body)


def prog_eof(lib):
    """5: short read at EOF, then a zero-length read at EOF."""
    body = BUF64 + """DIM H AS UINT32 ; handle
DIM N AS UINT ; byte count
""" + fill_helper() + """
LET N = FILL("0123456789", 10)
LET H = FILE-OPEN("t5.txt", FILE-MODE-CREATE)
FILE-WRITE(H, 0, N, REF BUF)
FILE-CLOSE(H)
LET H = FILE-OPEN("t5.txt", FILE-MODE-READ)
LET N = FILE-READ(H, 8, 10, REF BUF)
PRINT "E1-SHORT=", N, " S=", FILE-STATUS, " DATA="
SHOW(N)
PRINT "\\n"
LET N = FILE-READ(H, 10, 4, REF BUF)
PRINT "E2-EOF=", N, " S=", FILE-STATUS, "\\n"
LET N = FILE-READ(H, 0, 4, REF BUF)
PRINT "E3-BACK=", N, " S=", FILE-STATUS, " DATA="
SHOW(N)
PRINT "\\n"
PRINT "EOFDONE\\n"
FILE-CLOSE(H)
"""
    return src(PROLOGUE % lib, body)


def prog_errors(lib):
    """6, 7, 8, 11: missing file, bad handle, double close, illegal paths."""
    body = BUF64 + """DIM H AS UINT32 ; handle
DIM N AS UINT ; byte count
DIM S AS INT ; status

; 6: a file that does not exist
LET H = FILE-OPEN("nope.txt", FILE-MODE-READ)
PRINT "M1-HANDLE=", H, " S=", FILE-STATUS, "\\n"
; 7: a handle that was never issued
LET N = FILE-READ(999, 0, 4, REF BUF)
PRINT "M2-READ=", N, " S=", FILE-STATUS, "\\n"
PRINT "M2-CLOSE=", FILE-CLOSE(999), "\\n"
; 8: double CLOSE
LET H = FILE-OPEN("e8.txt", FILE-MODE-CREATE)
PRINT "M3-OPEN=", FILE-STATUS, "\\n"
PRINT "M3-CLOSE1=", FILE-CLOSE(H), "\\n"
LET S = FILE-CLOSE(H)
PRINT "M3-CLOSE2=", S, "\\n"
; 11: paths that must not leave the root
LET H = FILE-OPEN("../escape.txt", FILE-MODE-CREATE)
PRINT "P1-PARENT=", FILE-STATUS, "\\n"
LET H = FILE-OPEN("/etc/passwd", FILE-MODE-READ)
PRINT "P2-ABS=", FILE-STATUS, "\\n"
LET H = FILE-OPEN("a/../../b.txt", FILE-MODE-CREATE)
PRINT "P3-NESTED=", FILE-STATUS, "\\n"
LET S = FILE-STAT("..")
PRINT "P4-STAT=", S, "\\n"
; MKDIR / DELETE round trip
PRINT "D1-MKDIR=", FILE-MKDIR("sub"), "\\n"
PRINT "D2-MKDIR-AGAIN=", FILE-MKDIR("sub"), "\\n"
PRINT "D3-STAT=", FILE-STAT("sub"), " TYPE=", FILE-COUNT, "\\n"
PRINT "D4-DELETE=", FILE-DELETE("sub"), "\\n"
PRINT "D5-DELETE-MISSING=", FILE-DELETE("nosuch.txt"), "\\n"
PRINT "ERRDONE\\n"
"""
    return src(PROLOGUE % lib, body)


def prog_chunk(lib):
    """12: 300 KB written and read back in 4096-byte pieces."""
    body = """DIM BUF[4096] AS BYTE ; one chunk
DIM H AS UINT32 ; handle
DIM N AS UINT ; bytes this request
DIM OFF AS UINT64 ; file offset
DIM TOTAL AS UINT32 ; bytes moved
DIM I AS INT ; index
DIM BAD AS INT ; mismatches
DIM CHUNK AS INT ; chunk counter

DEFINE CHUNKS 75
DEFINE CHUNKLEN 4096

FUNCTION MK(C AS INT) RETURNS INT
; fill BUF with the pattern of chunk C
;PARAM C: chunk number
;RETURN: 0
BEGIN
    LET I = 0
MK-LOOP:
    IF I >= 4096 THEN GOTO MK-DONE
    LET BUF[I] = (C + I) & 255
    LET I = I + 1
    GOTO MK-LOOP
MK-DONE:
    RETURN 0
END

FUNCTION CHECK(C AS INT) RETURNS INT
; count the bytes of BUF that do not match chunk C
;PARAM C: chunk number
;RETURN: mismatches
BEGIN
    DIM B AS INT ; mismatches of this chunk
    LET B = 0
    LET I = 0
CK-LOOP:
    IF I >= 4096 THEN GOTO CK-DONE
    IF BUF[I] != ((C + I) & 255) THEN GOTO CK-BAD
    GOTO CK-NEXT
CK-BAD:
    LET B = B + 1
CK-NEXT:
    LET I = I + 1
    GOTO CK-LOOP
CK-DONE:
    RETURN B
END

LET H = FILE-OPEN("t12.bin", FILE-MODE-CREATE)
PRINT "C-OPEN=", FILE-STATUS, "\\n"
LET TOTAL = 0
LET OFF = 0
LET CHUNK = 0
C-WRITE:
IF CHUNK >= CHUNKS THEN GOTO C-WRITTEN
MK(CHUNK)
LET N = FILE-WRITE(H, OFF, CHUNKLEN, REF BUF)
IF N != CHUNKLEN THEN GOTO C-SHORT
LET TOTAL = TOTAL + N
LET OFF = OFF + CHUNKLEN
LET CHUNK = CHUNK + 1
GOTO C-WRITE
C-SHORT:
PRINT "C-WSHORT=", N, " S=", FILE-STATUS, " AT=", CHUNK, "\\n"
C-WRITTEN:
PRINT "C-WROTE=", TOTAL, "\\n"
PRINT "C-WCLOSE=", FILE-CLOSE(H), "\\n"
LET H = FILE-OPEN("t12.bin", FILE-MODE-READ)
LET TOTAL = 0
LET OFF = 0
LET CHUNK = 0
LET BAD = 0
C-READ:
IF CHUNK >= CHUNKS THEN GOTO C-READDONE
LET N = FILE-READ(H, OFF, CHUNKLEN, REF BUF)
IF N != CHUNKLEN THEN GOTO C-RSHORT
LET BAD = BAD + CHECK(CHUNK)
LET TOTAL = TOTAL + N
LET OFF = OFF + CHUNKLEN
LET CHUNK = CHUNK + 1
GOTO C-READ
C-RSHORT:
PRINT "C-RSHORT=", N, " S=", FILE-STATUS, " AT=", CHUNK, "\\n"
C-READDONE:
PRINT "C-READ=", TOTAL, " BAD=", BAD, "\\n"
PRINT "C-RCLOSE=", FILE-CLOSE(H), "\\n"
; the last, partial block: 100 bytes at 307100, 4096 asked for
LET H = FILE-OPEN("t12.bin", FILE-MODE-READ)
LET N = FILE-READ(H, 307100, 4096, REF BUF)
PRINT "C-TAIL=", N, " S=", FILE-STATUS, "\\n"
FILE-CLOSE(H)
PRINT "CHUNKDONE\\n"
"""
    return src(PROLOGUE % lib, body)


def prog_parallel_a(lib):
    """9: VM A writes 2000 bytes of pattern 'A' to its own region."""
    body = """DIM BUF[512] AS BYTE ; one piece
DIM H AS UINT32 ; handle
DIM N AS UINT ; bytes
DIM OFF AS UINT64 ; file offset
DIM R AS INT ; round
DIM I AS INT ; index

FUNCTION MK() RETURNS INT
; fill BUF with 'A'
;RETURN: 0
BEGIN
    LET I = 0
MKA:
    IF I >= 512 THEN GOTO MKAD
    LET BUF[I] = 65
    LET I = I + 1
    GOTO MKA
MKAD:
    RETURN 0
END

MK()
LET H = FILE-OPEN("t9.bin", FILE-MODE-READ-WRITE)
PRINT "A-OPEN=", FILE-STATUS, "\\n"
LET R = 0
A-LOOP:
IF R >= 8 THEN GOTO A-DONE
LET OFF = 0
LET I = 0
A-PIECE:
IF I >= 4 THEN GOTO A-PIECED
LET N = FILE-WRITE(H, OFF, 512, REF BUF)
IF N != 512 THEN GOTO A-FAIL
LET OFF = OFF + 512
LET I = I + 1
GOTO A-PIECE
A-PIECED:
LET R = R + 1
GOTO A-LOOP
A-DONE:
PRINT "A-WROTE=", FILE-SEEK(H, 0, FILE-SEEK-END), "\\n"
PRINT "A-CLOSE=", FILE-CLOSE(H), "\\n"
PUTC(126)
GOTO A-END
A-FAIL:
PRINT "A-FAIL=", N, " S=", FILE-STATUS, "\\n"
A-END:
"""
    return src(PROLOGUE % lib, body)


def prog_parallel_b(lib):
    """9: VM B writes 2000 bytes of pattern 'B' at offset 4096 at the same time."""
    src_text = prog_parallel_a(lib)
    src_text = src_text.replace('LET BUF[I] = 65', 'LET BUF[I] = 66')
    src_text = src_text.replace('A-OPEN', 'B-OPEN')
    src_text = src_text.replace('PUTC(126)', 'PUTC(94)')
    src_text = src_text.replace('LET OFF = 0\n', 'LET OFF = 4096\n')
    src_text = src_text.replace('"A-', '"B-').replace('"ADONE', '"BDONE')
    src_text = src_text.replace('A-LOOP', 'B-LOOP').replace('A-PIECE', 'B-PIECE')
    src_text = src_text.replace('A-PIECED', 'B-PIECED').replace('A-DONE', 'B-DONE')
    src_text = src_text.replace('A-FAIL', 'B-FAIL').replace('A-END', 'B-END')
    src_text = src_text.replace('MKA', 'MKB').replace('MKAD', 'MKBD')
    return src_text


def prog_leak(lib):
    """10: open, write, and exit WITHOUT closing: the host must release it."""
    body = BUF64 + """DIM H AS UINT32 ; handle
DIM N AS UINT ; byte count
""" + fill_helper() + """
LET N = FILL("leaked", 6)
LET H = FILE-OPEN("t10.txt", FILE-MODE-CREATE)
PRINT "L-OPEN=", FILE-STATUS, " H=", H, "\\n"
PRINT "L-WRITE=", FILE-WRITE(H, 0, N, REF BUF), "\\n"
PRINT "LDONE\\n"
; no FILE-CLOSE: the VM stops here and the host has to clean up
"""
    return src(PROLOGUE % lib, body)


GB4 = 4294967296


def prog_big(lib):
    """13: the sparse file over 4 GB."""
    body = """DIM BUF[4096] AS BYTE ; one chunk
DIM H AS UINT32 ; handle
DIM N AS UINT ; bytes
DIM P AS UINT64 ; position
DIM OFF AS UINT64 ; file offset
DIM I AS INT ; index
DIM Z AS INT ; zeros seen

LET OFF = 4294967296
LET H = FILE-OPEN("big.bin", FILE-MODE-READ-WRITE)
PRINT "G-OPEN=", FILE-STATUS, "\\n"

; STAT: the size must be reported in 64 bits
PRINT "G-STAT=", FILE-STAT("big.bin"), " SIZE=", FILE-SIZE, " TYPE=", FILE-COUNT, "\\n"

; SEEK: 0 from END is the size; a high offset must come back exactly
LET P = FILE-SEEK(H, 0, FILE-SEEK-END)
PRINT "G-END=", P, " S=", FILE-STATUS, "\\n"
LET P = FILE-SEEK(H, 4294967304, FILE-SEEK-BEGIN)
PRINT "G-SEEKHI=", P, " S=", FILE-STATUS, "\\n"

; READ at 4 GiB + 8: the marker the host wrote there
LET N = FILE-READ(H, 4294967304, 16, REF BUF)
PRINT "G-R4G=", N, " S=", FILE-STATUS, " B0=", BUF[0], " B3=", BUF[3], " B8=", BUF[8], "\\n"

; READ 4096 starting 2048 bytes BEFORE 4 GiB: spans the 4 GiB boundary
LET N = FILE-READ(H, 4294965248, 4096, REF BUF)
PRINT "G-RCROSS4G=", N, " Z0=", BUF[0], " Z2047=", BUF[2047], " M2048=", BUF[2048], "\\n"

; READ 200 bytes straddling the 64 KiB boundary
LET N = FILE-READ(H, 65436, 200, REF BUF)
PRINT "G-RCROSS64K=", N, " B0=", BUF[0], " B99=", BUF[99], " B100=", BUF[100], "\\n"

; WRITE at a high offset, then read it back
LET I = 0
GW:
IF I >= 8 THEN GOTO GWD
LET BUF[I] = 200 + I
LET I = I + 1
GOTO GW
GWD:
LET N = FILE-WRITE(H, 4294967496, 8, REF BUF)
PRINT "G-WHI=", N, " S=", FILE-STATUS, "\\n"
LET N = FILE-READ(H, 4294967496, 8, REF BUF)
PRINT "G-RWHI=", N, " B0=", BUF[0], " B7=", BUF[7], "\\n"
PRINT "G-CLOSE=", FILE-CLOSE(H), "\\n"
PRINT "BIGDONE\\n"
"""
    return src(PROLOGUE % lib, body)


# ------------------------------------------------------------------ host helpers

def create_sparse(path, size):
    """Create a file of `size` bytes without allocating the data."""
    with open(path, "wb") as fh:
        fh.truncate(size)
    if os.name == "nt":
        try:
            import ctypes
            FSCTL_SET_SPARSE = 0x000900C4
            GENERIC_WRITE = 0x40000000
            OPEN_EXISTING = 3
            k32 = ctypes.windll.kernel32
            h = k32.CreateFileW(path, GENERIC_WRITE, 3, None, OPEN_EXISTING, 0, None)
            if h not in (None, -1, 0xFFFFFFFFFFFFFFFF):
                got = ctypes.c_uint32(0)
                k32.DeviceIoControl(h, FSCTL_SET_SPARSE, None, 0, None, 0,
                                    ctypes.byref(got), None)
                k32.CloseHandle(h)
        except Exception:
            pass


def write_at(path, off, data):
    with open(path, "r+b") as fh:
        fh.seek(off)
        fh.write(data)


def read_file(path):
    with open(path, "rb") as fh:
        return fh.read()


def prog_hammer(lib):
    """14: many FILE calls in a row - the lost-IDLE-wakeup shape."""
    body = """DIM BUF[64] AS BYTE ; data buffer
DIM H AS UINT32 ; handle
DIM N AS UINT ; bytes this call
DIM I AS UINT ; iteration

DEFINE HAMMER-N 12000

; a small file to read from
LET H = FILE-OPEN("h14.bin", FILE-MODE-CREATE)
LET N = FILE-WRITE(H, 0, 8, REF BUF)
PRINT "HAMMER-WRITE=", N, " S=", FILE-STATUS, "\\n"
PRINT "HAMMER-WCLOSE=", FILE-CLOSE(H), "\\n"
LET H = FILE-OPEN("h14.bin", FILE-MODE-READ)
PRINT "HAMMER-OPEN=", FILE-STATUS, "\\n"
LET I = 0
HAM-LOOP:
IF I >= HAMMER-N THEN GOTO HAM-DONE
LET N = FILE-READ(H, 0, 8, REF BUF)
IF N != 8 THEN GOTO HAM-BAD
LET I = I + 1
GOTO HAM-LOOP
HAM-DONE:
PRINT "HAMMER-DONE=", I, "\\n"
GOTO HAM-CLOSE
HAM-BAD:
PRINT "HAMMER-BAD=", I, " N=", N, " S=", FILE-STATUS, "\\n"
HAM-CLOSE:
PRINT "HAMMER-CLOSE=", FILE-CLOSE(H), "\\n"
"""
    return src(PROLOGUE % lib, body)


def prog_flush(lib):
    """15: FLUSH puts the bytes on disk while the handle is still open."""
    body = BUF64 + """DIM H AS UINT32 ; handle
DIM H2 AS UINT32 ; a read handle
DIM N AS UINT ; byte count
""" + fill_helper() + """
LET N = FILL("flush me", 8)
LET H = FILE-OPEN("t15.txt", FILE-MODE-CREATE)
PRINT "FL-OPEN=", FILE-STATUS, "\\n"
LET N = FILE-WRITE(H, 0, N, REF BUF)
PRINT "FL-WRITE=", N, " S=", FILE-STATUS, "\\n"
; the host keeps a new file in memory; this is the moment it reaches the disk
PRINT "FL-FLUSH=", FILE-FLUSH(H), " SIZE=", FILE-SIZE, "\\n"
; hold the handle open: the host looks at the file while this sleeps
SLEEP(3)
; a second write, at 8, then flush again: the file must be cut at 14, not at
; the 10 MiB the host reserved for it
LET N = FILL(" +more", 6)
LET N = FILE-WRITE(H, 8, N, REF BUF)
PRINT "FL-WRITE2=", N, "\\n"
PRINT "FL-FLUSH2=", FILE-FLUSH(H), " SIZE=", FILE-SIZE, "\\n"
; FLUSH on a read-only handle is a no-op that still succeeds
LET H2 = FILE-OPEN("t15.txt", FILE-MODE-READ)
PRINT "FL-RDOPEN=", FILE-STATUS, "\\n"
PRINT "FL-RDFLUSH=", FILE-FLUSH(H2), "\\n"
PRINT "FL-RDCLOSE=", FILE-CLOSE(H2), "\\n"
; an unknown handle is the same error every other op answers
PRINT "FL-BADFLUSH=", FILE-FLUSH(123456), "\\n"
PRINT "FL-CLOSE=", FILE-CLOSE(H), "\\n"
PRINT "FLUSHDONE\\n"
"""
    return src(PROLOGUE % lib, body)


def prog_grow(lib):
    """16: a new file starts with a 10 MiB image and grows in 10 MiB steps."""
    body = """DIM BUF[16384] AS BYTE ; one block
DIM H AS UINT32 ; handle
DIM N AS UINT ; bytes this request
DIM OFF AS UINT64 ; file offset
DIM I AS INT ; block index

DEFINE BLOCKS 641
DEFINE BLOCKLEN 16384

; The pattern does not depend on the block, only BUF[0] carries the block
; number, so 16 KB are filled once - the guest loop stays cheap even though it
; moves 10 MiB.
LET I = 0
GR-FILL:
IF I >= BLOCKLEN THEN GOTO GR-FILLD
LET BUF[I] = (I * 7) & 255
LET I = I + 1
GOTO GR-FILL
GR-FILLD:

LET H = FILE-OPEN("t16.bin", FILE-MODE-CREATE)
PRINT "GR-OPEN=", FILE-STATUS, "\\n"
LET I = 0
LET OFF = 0
GR-LOOP:
IF I >= BLOCKS THEN GOTO GR-DONE
LET BUF[0] = I & 255
LET N = FILE-WRITE(H, OFF, BLOCKLEN, REF BUF)
IF N != BLOCKLEN THEN GOTO GR-SHORT
LET OFF = OFF + BLOCKLEN
LET I = I + 1
GOTO GR-LOOP
GR-SHORT:
PRINT "GR-SHORT=", N, " S=", FILE-STATUS, " AT=", I, "\\n"
GR-DONE:
PRINT "GR-BLOCKS=", I, "\\n"
PRINT "GR-END=", FILE-SEEK(H, 0, FILE-SEEK-END), "\\n"
PRINT "GR-FLUSH=", FILE-FLUSH(H), " SIZE=", FILE-SIZE, "\\n"
PRINT "GR-CLOSE=", FILE-CLOSE(H), "\\n"
PRINT "GROWDONE\\n"
"""
    return src(PROLOGUE % lib, body)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--dasic", required=True)
    ap.add_argument("--dasm", required=True)
    ap.add_argument("--dlink", required=True)
    ap.add_argument("--runtime", required=True)
    ap.add_argument("--file-dasic", required=True)
    ap.add_argument("--port", type=int, default=0, help="0 = pick a free port")
    ap.add_argument("--sparse-gb", type=int, default=5)
    # A GPU node pays the IGC device compile on its first launch (~40 s, longer
    # for a cold cache): every marker wait is this long, and a caller running
    # against a GPU backend passes 240.
    ap.add_argument("--timeout", type=float, default=25.0)
    ap.add_argument("--workdir", default="",
                    help="scratch directory (default: $TMPDIR/davm_file_test)")
    args = ap.parse_args()

    lib = os.path.abspath(args.file_dasic).replace("\\", "/")
    workdir = args.workdir or os.path.join(os.environ.get("TMPDIR") or tempfile.gettempdir(),
                                           "davm_file_test")
    root = os.path.join(workdir, "root")
    # A leftover directory from the previous run makes "MKDIR created a
    # directory" fail with EXISTS, so remove the whole tree, not just files.
    if os.path.isdir(root):
        shutil.rmtree(root, ignore_errors=True)
    os.makedirs(root, exist_ok=True)

    outpath = os.path.join(workdir, "node.out")
    errpath = os.path.join(workdir, "node.err")
    outfh = open(outpath, "w", encoding="utf-8", errors="replace")
    errfh = open(errpath, "w", encoding="utf-8", errors="replace")

    port = args.port
    if port == 0:
        probe = socket.socket()
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
        probe.close()

    print("== FILE host service (%s) ==" % args.exe, flush=True)
    print("   root: %s" % root, flush=True)
    proc = subprocess.Popen([args.exe, "--port", str(port), "--max-vm", "32",
                             "--file-root", root],
                            stdout=outfh, stderr=errfh,
                            env=dict(os.environ, DAVM_FILE_LOG="1"))
    atexit.register(kill_node, proc)
    if not wait_for_port(port):
        check(False, "node listens on port %d" % port)
        proc.terminate()
        return 1
    check(True, "node listens on port %d" % port)

    stdout = Stream(outpath)
    stderr = Stream(errpath)
    c = Client(port)

    ok_start = stderr.wait("service ready", 10.0)
    check(ok_start is not None, "the FILE service initialised (%s)"
          % (ok_start.strip().splitlines()[-1] if ok_start else "no line"))

    def build(name, source):
        return build_program(args.dasic, args.dasm, args.dlink, args.runtime,
                             workdir, name, source)

    def wait_all(marks, timeout, mark):
        """Wait until every string in `marks` shows up after `mark`."""
        end = time.time() + timeout
        while time.time() < end:
            stdout.new()
            got = stdout.since(mark)
            if all(m in got for m in marks):
                return got
            time.sleep(0.05)
        return None

    def run(name, source, marker, timeout=None, count=1):
        """Build, start and wait for `marker`; returns (stdout_tail, stderr_tail, bin)."""
        if timeout is None:
            timeout = args.timeout
        b = build(name, source)
        if b is None:
            return None, None, None
        om, em = stdout.mark(), stderr.mark()
        sr = c.start_bin(name + ".bin", b, count, debug=0)
        if "ids=" not in sr:
            print("   start failed: %s" % sr)
            return None, None, b
        got = stdout.wait(marker, timeout, om)
        return got, stderr.since(em), b

    # ---- 1 + 2: text in, text out ------------------------------------------
    out, err, _ = run("file_text", prog_text(lib), "T1DONE")
    if check(out is not None, "1/2: the text program finished"):
        check("T1-OPEN=0 H=65537" in out or "T1-OPEN=0 H=" in out,
              "1: CREATE returned a handle (0 status)")
        check("T1-WRITE=10 S=0" in out, "1: wrote 10 bytes")
        check("T1-READ=10 S=0 DATA=hello file" in out,
              "2: read the same bytes back")
        check("T1-STAT=0 SIZE=10 TYPE=0" in out,
              "2: STAT reports size 10 and a regular file")
        check("T1-RDCLOSE=0" in out, "2: closed the read handle")
    check(read_file(os.path.join(root, "t1.txt")) == b"hello file",
          "2: the host file holds exactly the text the guest wrote")

    # ---- 3: binary round trip ----------------------------------------------
    out, _, _ = run("file_bin", prog_binary(lib), "BIN-CLOSE=")
    if check(out is not None, "3: the binary program finished"):
        check("BIN-WRITE=256 S=0" in out, "3: wrote 256 bytes")
        check("BIN-READ=256 BAD=0" in out, "3: read 256 bytes, every one identical")
        check("BINOK" in out, "3: no byte was changed by the round trip")
    data = read_file(os.path.join(root, "t2.bin"))
    check(data == bytes(range(256)),
          "3: the host file is the exact 0..255 byte sequence")

    # ---- 4: SEEK ------------------------------------------------------------
    out, _, _ = run("file_seek", prog_seek(lib), "SEEKDONE")
    if check(out is not None, "4: the seek program finished"):
        check("S1-POS=4 S=0" in out, "4: SEEK 4 from BEGIN answered 4")
        check("S1-DATA=456" in out, "4: the read at offset 4 returned '456'")
        check("S2-POS=8 S=0" in out, "4: SEEK -2 from END answered 8")
        check("S2-DATA=89" in out, "4: the read at offset 8 returned '89'")
        check("S3-POS=8 S=0" in out, "4: SEEK 0 from CURRENT kept the position")
        check("S4-END=10" in out, "4: SEEK 0 from END is the file size")

    # ---- 5: EOF and short reads --------------------------------------------
    out, _, _ = run("file_eof", prog_eof(lib), "EOFDONE")
    if check(out is not None, "5: the EOF program finished"):
        check("E1-SHORT=2 S=0 DATA=89" in out,
              "5: a read past the end returns the 2 remaining bytes, not an error")
        check("E2-EOF=0 S=0" in out, "5: a read at EOF returns 0 with status 0")
        check("E3-BACK=4 S=0 DATA=0123" in out,
              "5: the handle still reads after EOF")

    # ---- 6, 7, 8, 11: errors and paths -------------------------------------
    out, _, _ = run("file_err", prog_errors(lib), "ERRDONE")
    if check(out is not None, "6-8/11: the error program finished"):
        check("M1-HANDLE=0 S=3" in out, "6: a missing file answers NOENT (3), no handle")
        check("M2-READ=0 S=5" in out, "7: an unknown handle answers HANDLE (5)")
        check("M2-CLOSE=5" in out, "7: CLOSE on an unknown handle answers HANDLE (5)")
        check("M3-CLOSE1=0" in out, "8: the first CLOSE succeeds")
        check("M3-CLOSE2=5" in out, "8: the second CLOSE answers HANDLE (5)")
        check("P1-PARENT=4" in out, "11: \"../escape.txt\" is refused with ACCESS (4)")
        check("P2-ABS=4" in out, "11: an absolute path is refused with ACCESS (4)")
        check("P3-NESTED=4" in out, "11: \"a/../../b.txt\" is refused with ACCESS (4)")
        check("P4-STAT=4" in out, "11: STAT on \"..\" is refused with ACCESS (4)")
        check("D1-MKDIR=0" in out, "11: MKDIR created a directory")
        check("D2-MKDIR-AGAIN=6" in out, "11: a second MKDIR answers EXISTS (6)")
        check("D3-STAT=0 TYPE=1" in out, "11: STAT sees the directory (type 1)")
        check("D4-DELETE=8" in out, "11: DELETE refuses a directory with ISDIR (8)")
        check("D5-DELETE-MISSING=3" in out, "11: DELETE of a missing name answers NOENT")
    check(not os.path.exists(os.path.join(workdir, "escape.txt")),
          "11: nothing was created outside the root")
    check(os.path.isdir(os.path.join(root, "sub")),
          "11: the directory really exists in the root")

    # ---- 12: large file in chunks ------------------------------------------
    out, _, _ = run("file_chunk", prog_chunk(lib), "CHUNKDONE", timeout=60.0)
    if check(out is not None, "12: the chunk program finished"):
        check("C-WROTE=307200" in out, "12: wrote 307200 bytes in 4096-byte writes")
        check("C-READ=307200 BAD=0" in out,
              "12: read them back in 4096-byte reads, all identical")
        check("C-TAIL=100 S=0" in out, "12: the last block is short (100 of 4096)")
    data = read_file(os.path.join(root, "t12.bin"))
    ok = len(data) == 307200 and all(
        data[i] == ((i // 4096) + (i % 4096)) & 255 for i in range(0, len(data), 997))
    check(ok, "12: the host file matches the pattern the guest wrote")

    # ---- 9: two VMs on one file at the same time ---------------------------
    with open(os.path.join(root, "t9.bin"), "wb") as fh:
        fh.truncate(6144)          # both VMs write into one existing file
    ba = build("file_par_a", prog_parallel_a(lib))
    bb = build("file_par_b", prog_parallel_b(lib))
    if check(ba is not None and bb is not None, "9: built both parallel programs"):
        om, em = stdout.mark(), stderr.mark()
        sa = c.start_bin("file_par_a.bin", ba, 1, debug=0)
        sb = c.start_bin("file_par_b.bin", bb, 1, debug=0)
        check("ids=" in sa and "ids=" in sb, "9: started both VMs (%s / %s)" % (sa, sb))
        got = wait_all(["~", "^"], 30.0, om)
        check(got is not None, "9: both VMs finished")
        if got:
            # PRINT is one message per character, so two VMs printing at the same
            # time interleave: the FILE bytes below are the real evidence, and the
            # single-byte end markers are the only text that cannot be chopped.
            check(got.count("~") >= 1 and got.count("^") >= 1,
                  "9: both VMs reached their last statement")
    shared = read_file(os.path.join(root, "t9.bin"))
    check(len(shared) == 6144, "9: the shared file is still 6144 bytes")
    check(set(shared[0:2048]) == {65},
          "9: VM A's 2048 bytes at 0 survived VM B's concurrent writes")
    check(set(shared[2048:4096]) == {0},
          "9: the gap between the two regions is untouched")
    check(set(shared[4096:6144]) == {66},
          "9: VM B's 2048 bytes at 4096 are intact")

    # ---- 10: a VM that exits without closing -------------------------------
    out, err, _ = run("file_leak", prog_leak(lib), "LDONE")
    if check(out is not None, "10: the leaking program finished"):
        check("L-OPEN=0" in out and "L-WRITE=6" in out,
              "10: it wrote through a handle it never closes")
        got = stderr.wait("handle(s) on exit", 10.0)
        check(got is not None and "closed 1 handle(s) on exit" in got,
              "10: the host logged that it closed the VM's handle on exit")
    # the file must be free: a host-side delete would fail if a handle leaked
    leaked = os.path.join(root, "t10.txt")
    removed = True
    try:
        os.remove(leaked)
    except OSError as e:
        removed = False
        print("   delete failed: %s" % e)
    check(removed, "10: the file can be deleted afterwards (no handle survived)")

    # ---- 13: sparse file over 4 GB -----------------------------------------
    size = args.sparse_gb * (1 << 30)
    big = os.path.join(root, "big.bin")
    create_sparse(big, size)
    write_at(big, GB4, b"\x5a" * 2048)          # the 4 GiB boundary block
    write_at(big, GB4 + 8, b"MARKAT4GIBxxxxxx")  # marker inside it, written last
    write_at(big, 65436, b"\xa5" * 200)
    real = os.path.getsize(big)
    print("   sparse file: %d bytes (%.2f GiB)" % (real, real / float(1 << 30)), flush=True)

    out, _, _ = run("file_big", prog_big(lib), "BIGDONE", timeout=60.0)
    if check(out is not None, "13: the big-file program finished"):
        check("G-OPEN=0" in out, "13: opened the 5 GiB file")
        check("G-STAT=0 SIZE=%d TYPE=0" % size in out,
              "13: STAT reports the full 64-bit size (%d)" % size)
        check("G-END=%d S=0" % size in out, "13: SEEK 0 from END is the full size")
        check("G-SEEKHI=4294967304 S=0" in out, "13: SEEK to 4 GiB + 8 answered exactly")
        check("G-R4G=16 S=0 B0=77 B3=75 B8=73" in out,
              "13: READ at 4 GiB + 8 returned the marker ('M','K','x')")
        check("G-RCROSS4G=4096 Z0=0 Z2047=0 M2048=90" in out,
              "13: a 4096-byte read across the 4 GiB boundary is right")
        check("G-RCROSS64K=200 B0=165 B99=165 B100=165" in out,
              "13: a read across the 64 KiB boundary is right")
        check("G-WHI=8 S=0" in out, "13: WRITE at 4 GiB + 200 wrote 8 bytes")
        check("G-RWHI=8 B0=200 B7=207" in out, "13: they read back unchanged")
        check("G-CLOSE=0" in out, "13: closed it")
    got = read_file(big)[GB4 + 200:GB4 + 208]
    check(got == bytes(range(200, 208)), "13: the host file holds the high-offset write")
    check(os.path.getsize(big) == size, "13: the file is still exactly 5 GiB")

    # ---- 14: many FILE calls in a row --------------------------------------
    # The answer can be dequeued between the guest's flag check and its IDLE
    # (the poll runs after every instruction). Before the wake latch that
    # parked the VM for ever - one run in two at this size.
    #
    # The marker is the CLOSE line, but DONE and CLOSE are two separate PRINTs
    # and the node hands its output over in blocks: waiting for the prefix
    # "HAMMER-CLOSE=" can return the text before the value arrived (one run in
    # three reported a failed close that was really a half-read line). Wait for
    # the whole LINE, then compare it.
    out, _, _ = run("file_hammer", prog_hammer(lib), "HAMMER-DONE=", timeout=180.0)
    if check(out is not None, "14: 12,000 reads in a row finished"):
        out = out or ""
        check("HAMMER-DONE=12000" in out, "14: every request was answered")
        end = time.time() + 120.0
        line = ""
        while time.time() < end:
            at = out.find("HAMMER-CLOSE=")
            if at >= 0 and "\n" in out[at:]:
                line = out[at:out.index("\n", at)].strip()
                break
            out += stdout.new() or ""
            time.sleep(0.05)
        check("HAMMER-BAD=" not in out, "14: no read came back short")
        check(line == "HAMMER-CLOSE=0",
              "14: the handle still closes (%s)" % (line or "no CLOSE line"))

    # ---- 15: FLUSH while the handle is still open --------------------------
    b = build("file_flush", prog_flush(lib))
    if check(b is not None, "15: built the FLUSH program"):
        om, em = stdout.mark(), stderr.mark()
        sr = c.start_bin("file_flush.bin", b, 1, debug=0)
        check("ids=" in sr, "15: started the FLUSH program (%s)" % sr)
        first = stdout.wait("FL-FLUSH=0 SIZE=8", 20.0, om)
        if check(first is not None, "15: the guest flushed 8 bytes"):
            # The guest is inside SLEEP() with the handle open: what the host
            # sees on the disk now can only have come from FLUSH, not CLOSE.
            disk = read_file(os.path.join(root, "t15.txt"))
            check(disk == b"flush me",
                  "15: the file on disk holds the bytes before CLOSE")
            check(len(disk) == 8,
                  "15: FLUSH wrote the actual length, not the 10 MiB image")
        out = stdout.wait("FLUSHDONE", 40.0, om)
        stderr.new()
        err15 = stderr.since(em)
        if check(out is not None, "15: the FLUSH program finished"):
            txt = out or ""
            check("FL-WRITE2=6" in txt, "15: the second write went to offset 8")
            check("FL-FLUSH2=0 SIZE=14" in txt,
                  "15: the second FLUSH answers the new length (14)")
            check("FL-RDFLUSH=0" in txt,
                  "15: FLUSH on a read handle succeeds (nothing to write)")
            check("FL-BADFLUSH=5" in txt,
                  "15: FLUSH on an unknown handle answers HANDLE (5)")
            check("FL-RDCLOSE=0" in txt and "FL-CLOSE=0" in txt,
                  "15: both handles close")
        check(read_file(os.path.join(root, "t15.txt")) == b"flush me +more",
              "15: the file ends up with exactly the 14 bytes written")
        check("cache t15.txt" not in err15,
              "15: no whole-file image is kept any more (no cache line)")
        check(err15.count("kind=2 ") >= 2 and "[file] vm=" in err15,
              "15: both WRITEs were served by the host branch")

    # ---- 16: the image grows in 10 MiB steps, FLUSH cuts at the real size ---
    out, _, _ = run("file_grow", prog_grow(lib), "GROWDONE", timeout=180.0)
    if check(out is not None, "16: the 10 MiB grow program finished"):
        txt = out or ""
        check("GR-BLOCKS=641" in txt, "16: wrote 641 blocks of 16 KiB")
        check("GR-END=10502144" in txt,
              "16: the guest sees 10502144 bytes (10 MiB + 16 KiB)")
        check("GR-FLUSH=0 SIZE=10502144" in txt,
              "16: FLUSH answers the exact length")
        check("GR-CLOSE=0" in txt, "16: closed it")
    grown = read_file(os.path.join(root, "t16.bin"))
    check(len(grown) == 10502144,
          "16: the file on disk is 10502144 bytes, not the 20 MiB image")
    good = True
    for k in (0, 1, 256, 640):
        blk = grown[k * 16384:(k + 1) * 16384]
        pat = bytes((j * 7) & 255 for j in range(16384))
        if len(blk) != 16384 or blk[0] != (k & 255) or blk[1:] != pat[1:]:
            good = False
            print("   block %d does not match" % k, flush=True)
    check(good, "16: sampled blocks hold the pattern the guest wrote")
    stderr.new()
    log16 = stderr.text
    check("cache t16.bin" not in log16,
          "16: no whole-file image grew behind the file")
    check("kind=2 " in log16,
          "16: the writes went through the host branch")

    # ---- every request went through the host branch ------------------------
    stderr.new()
    err_all = stderr.text
    for kind, name in ((0, "OPEN"), (1, "READ"), (2, "WRITE"), (3, "SEEK"),
                       (4, "CLOSE"), (5, "STAT"), (6, "DELETE"), (7, "MKDIR"),
                       (9, "FLUSH")):
        check(("[file] vm=" in err_all) and ("kind=%d " % kind in err_all),
              "host logged at least one %s request (kind %d)" % (name, kind))

    c.close()
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
    outfh.close()
    errfh.close()

    print("\n== %d passed, %d failed ==" % (PASS, FAIL), flush=True)
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
