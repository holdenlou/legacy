#!/usr/bin/env python3
"""MEM (msg 11) kind 3 GROW - the ONLY way a VM's data window gets bigger.

  1. a guest asks for 16 KB. The host parks it, reallocs the buffer, moves the
     used stack and answers with the resulting size; the guest then calls a
     function whose frame alone is 6 KB, which cannot fit the initial 4 KB
     window. That call running to completion is what proves the resize worked.
  2. the same call WITHOUT the request stops the VM at the 4 KB window
     (`SP overflow (sub)`): no instruction grows on demand any more, the window
     is the host's decision. (davm's own test_basic.c pins the other half: a
     stack that runs into a live heap stops with `stack full (use MEM GROW)` and
     vm.mem_size does not move.)
  3. GROW naming another VM is refused (status 1): a VM resizes only its own
     window, because the host holds it parked while the stack moves.
  4. a size that is not larger than the current window, or past the platform
     ceiling (DAVM_MEM_LIMIT, 1 TB for host tools), is refused with status 7.

Usage:
  test_mem_grow.py --exe <cluster node exe> --dasic <dasic> --dasm <dasm>
                   --dlink <dlink> --runtime <runtime.asm> --lib <message.dasic>
                   [--port N]
"""

import argparse
import os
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
    """build_program(): .dasic -> .asm -> .obj -> (.obj + runtime.obj) -> .bin"""
    src = os.path.join(workdir, name + ".dasic")
    asm = os.path.join(workdir, name + ".asm")
    obj = os.path.join(workdir, name + ".obj")
    rt = os.path.join(workdir, "runtime.obj")
    bin_ = os.path.join(workdir, name + ".bin")
    with open(src, "w", encoding="ascii", newline="\n") as fh:
        fh.write(source)
    if not os.path.exists(rt):
        p = subprocess.run([dasm, runtime_asm, "-o", rt], capture_output=True,
                           text=True, encoding="utf-8", errors="replace")
        if p.returncode != 0:
            print("runtime build failed:\n%s%s" % (p.stdout, p.stderr))
            return None
    for exe, args in ((dasic, [src, asm]), (dasm, [asm, "-o", obj]),
                      (dlink, [obj, rt, "-o", bin_])):
        p = subprocess.run([exe] + args, capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        if p.returncode != 0:
            print("build step failed: %s\n%s%s" % (exe, p.stdout, p.stderr))
            return None
    return bin_


class Client:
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

    def read_out(self, timeout=10.0):
        line = self.cmd("out", timeout)
        if not line.startswith("OUT "):
            return ""
        n = int(line[4:].strip())
        self.sock.settimeout(timeout)
        while len(self.buf) < n:
            chunk = self.sock.recv(4096)
            if not chunk:
                break
            self.buf += chunk
        raw, self.buf = self.buf[:n], self.buf[n:]
        return raw.decode(errors="replace")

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


def wait_text(c, marker, timeout, want=1):
    """Collect `out` until `want` occurrences of marker are seen (or timeout)."""
    t0 = time.time()
    text = ""
    seen = 0
    while time.time() - t0 < timeout:
        text += c.read_out(0.4)
        seen = text.count(marker)
        if seen >= want:
            break
        time.sleep(0.05)
    return text


def wait_for_port(port, timeout=20.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", port), 1).close()
            return True
        except OSError:
            time.sleep(0.05)
    return False


def log_text(path):
    try:
        with open(path, "rb") as fh:
            return fh.read().decode(errors="replace")
    except OSError:
        return ""


# ---- the guests -------------------------------------------------------------

GROW_SRC = """MODE EXPERT
MEM-SIZE 4096
INCLUDE "%(lib)s"

; The handler sees MP = the frame's length word, so the payload starts at
; MP+8: kind, status, then the resulting window - one 8-byte word each.
STRUCT MEMANS
  KIND AS UINT
  STATUS AS UINT
  FIELD AS UINT
END STRUCT

DIM ANS AS MEMANS REF ; view of the answer payload
DIM GOT AS INT ; 1 = a MEM answer arrived
DIM STS AS INT ; that answer's status
DIM WIN AS INT ; that answer's third field
DIM R AS INT ; result of the big-frame call

EXTERN REGMSG(ID AS INT, H AS INT) RETURNS INT
; Register the handler that collects the MEM answer.
; PARAM ID: message id
; PARAM H: handler function
; RETURN: 0

FUNCTION ONMEM(ID AS INT, MP AS INT) RETURNS INT
; collect one MEM answer
; PARAM ID: message id
; PARAM MP: message address: length at +0, body at +8
; RETURN: 0
BEGIN
    IF ID != MSG-MEM THEN GOTO OMDONE
    LET ANS = MP + 8
    LET STS = ANS.STATUS
    LET WIN = ANS.FIELD
    LET GOT = 1
OMDONE:
    RETURN 0
END

FUNCTION BIG() RETURNS INT
; a frame that cannot fit the initial 4 KB window: 750 words = 6000 bytes
; RETURN: T[0] + T[2999]
BEGIN
    DIM T[750] AS INT ; 6000 bytes of stack
    LET T[0] = 11
    LET T[749] = 22
    RETURN T[0] + T[749]
END

REGMSG(MSG-MEM, ONMEM)
%(grow)s
WAITG:
IF GOT = 0 THEN GOTO WAITG
HOST-PRINTLN("answer")
HOST-PRINTUNUM(STS)
HOST-PUTC(10)
HOST-PRINTUNUM(WIN)
HOST-PUTC(10)
LET R = BIG()
HOST-PRINTLN("big")
HOST-PRINTUNUM(R)
HOST-PUTC(10)
END
"""

# Without the request the same frame has nowhere to go: the window is 4 KB and
# nothing grows on demand any more.
NOGROW_SRC = """MODE ADVANCE
MEM-SIZE 4096

DIM R AS INT ; result of the big-frame call

FUNCTION BIG() RETURNS INT
; a frame that cannot fit the initial 4 KB window: 750 words = 6000 bytes
; RETURN: T[0] + T[2999]
BEGIN
    DIM T[750] AS INT ; 6000 bytes of stack
    LET T[0] = 11
    LET T[749] = 22
    RETURN T[0] + T[749]
END

PRINT "before\\n"
LET R = BIG()
PRINT "big\\n"
END
"""

# Three refusals in one run: a foreign dst_vm, a size that is not larger, and a
# size past the 0x8000 window. The block is staged by hand (kind, dst_vm, size -
# one 8-byte word each) so the wire layout is what is under test.
BAD_SRC = """MODE EXPERT
MEM-SIZE 4096
INCLUDE "%(lib)s"

; The handler sees MP = the frame's length word, so the payload starts at
; MP+8: kind, status, then the resulting window - one 8-byte word each.
STRUCT MEMANS
  KIND AS UINT
  STATUS AS UINT
  FIELD AS UINT
END STRUCT

DIM ANS AS MEMANS REF ; view of the answer payload
DIM GOT AS INT ; 1 = a MEM answer arrived
DIM STS AS INT ; that answer's status
DIM WIN AS INT ; that answer's third field
DIM R AS INT ; result of the big-frame call

EXTERN REGMSG(ID AS INT, H AS INT) RETURNS INT
; Register the handler that collects the MEM answer.
; PARAM ID: message id
; PARAM H: handler function
; RETURN: 0

FUNCTION ONMEM(ID AS INT, MP AS INT) RETURNS INT
; collect one MEM answer
; PARAM ID: message id
; PARAM MP: message address: length at +0, body at +8
; RETURN: 0
BEGIN
    IF ID != MSG-MEM THEN GOTO OMDONE
    LET ANS = MP + 8
    LET STS = ANS.STATUS
    LET WIN = ANS.FIELD
    LET GOT = 1
OMDONE:
    RETURN 0
END

FUNCTION ASK(DST AS INT, SIZE AS INT) RETURNS INT
; send one 24-byte GROW request and wait for its answer
; PARAM DST: dst_vm field
; PARAM SIZE: requested window size
; RETURN: 0
BEGIN
    LET GOT = 0
    HOST-SET64(0, MEM-GROW) ; GROW is 24 bytes: kind, dst_vm, size
    HOST-SET64(8, DST)
    HOST-SET64(16, SIZE)
    HOST-POST(MSG-MEM, 24)
AW:
    IF GOT = 0 THEN GOTO AW
    RETURN 0
END

REGMSG(MSG-MEM, ONMEM)
ASK(999, 16384)
HOST-PRINTLN("foreign")
HOST-PRINTUNUM(STS)
HOST-PUTC(10)
ASK(0, 4096)
HOST-PRINTLN("small")
HOST-PRINTUNUM(STS)
HOST-PUTC(10)
ASK(0, 1099511627777) ; one byte past DAVM_MEM_LIMIT (1 TB on a host tool)
HOST-PRINTLN("huge")
HOST-PRINTUNUM(STS)
HOST-PUTC(10)
HOST-PRINTLN("refusals done")
END
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--dasic", required=True)
    ap.add_argument("--dasm", required=True)
    ap.add_argument("--dlink", required=True)
    ap.add_argument("--runtime", required=True)
    ap.add_argument("--lib", required=True)
    ap.add_argument("--port", type=int, default=9431)
    args = ap.parse_args()

    workdir = tempfile.mkdtemp(prefix="memgrow.")
    logpath = os.path.join(workdir, "node.log")
    logfh = open(logpath, "wb")
    proc = subprocess.Popen([args.exe, "--port", str(args.port), "--max-vm", "8"],
                            stdout=logfh, stderr=subprocess.STDOUT)
    try:
        if not check(wait_for_port(args.port), "node listens on %d" % args.port):
            return 1
        c = Client(args.port)
        print("== MEM GROW (%s) ==" % args.exe)

        # ---- 1. the guest asks for 16 KB and then uses it --------------------
        grow = build_program(args.dasic, args.dasm, args.dlink, args.runtime,
                             workdir, "grow", GROW_SRC % {"lib": args.lib,
                                                          "grow": "HOST-MEM-GROW(16384)"})
        if not check(grow is not None, "built the GROW guest"):
            return 1
        sr = c.start_bin("grow.bin", grow, 1, debug=0)
        if not check("ids=" in sr, "started the GROW guest: %s" % sr):
            return 1
        vid = int(sr.split("ids=")[1].split(",")[0])
        text = wait_text(c, "big", 15)
        time.sleep(0.7)
        text += c.read_out(0.6)
        log = log_text(logpath)

        check("GROW: window 4096 -> 16384" in log,
              "the host resized the window (node log has 'GROW: window 4096 -> 16384')")
        check("size=16384 -> status 0 (mem 16384)" in log,
              "the GROW request was answered with status 0 and the new size")
        check("answer\n0\n16384" in text,
              "the guest read status 0 and window 16384 out of the answer")
        check("big\n33" in text,
              "a 6 KB stack frame ran after the resize (BIG() = 33)")
        check("[VM] stack full" not in log,
              "no stack fault anywhere in the GROW run")

        # ---- 2. without the request the same call stops the VM ---------------
        nogrow = build_program(args.dasic, args.dasm, args.dlink, args.runtime,
                               workdir, "nogrow", NOGROW_SRC)
        if not check(nogrow is not None, "built the no-GROW guest"):
            return 1
        sr = c.start_bin("nogrow.bin", nogrow, 1, debug=0)
        if not check("ids=" in sr, "started the no-GROW guest: %s" % sr):
            return 1
        c.cmd("select %s" % sr.split("ids=")[1].split(",")[0])
        text2 = wait_text(c, "before", 10)
        deadline = time.time() + 10
        log = ""
        # The guest's own PRINT is one message per character, so its output and
        # the VM's error text interleave in the same file ("bef[VM] SP ore\n
        # overflow (sub)"): match the tail of the message, never the whole line.
        while time.time() < deadline:
            log = log_text(logpath)
            if ("overflow (sub)" in log or "SP overflow" in log
                    or "stack full" in log):
                break
            time.sleep(0.1)
        stopped = ("overflow (sub)" in log or "SP overflow" in log
                   or "stack full" in log)
        check(stopped, "the un-grown VM stops at the 4 KB window instead of growing")
        if not stopped:
            sys.stderr.write("node log tail (no stack fault found):" + chr(10) + log[-1200:] + chr(10))
        check("before" in text2 and "big" not in text2,
              "it printed 'before' and never reached the line after the 6 KB call")

        # ---- 3. the refusals -------------------------------------------------
        bad = build_program(args.dasic, args.dasm, args.dlink, args.runtime,
                            workdir, "bad", BAD_SRC % {"lib": args.lib})
        if not check(bad is not None, "built the refusal guest"):
            return 1
        sr = c.start_bin("bad.bin", bad, 1, debug=0)
        if not check("ids=" in sr, "started the refusal guest: %s" % sr):
            return 1
        vid3 = int(sr.split("ids=")[1].split(",")[0])
        c.cmd("select %d" % vid3)
        text3 = wait_text(c, "refusals done", 15)
        check("foreign\n1" in text3, "a dst_vm other than 0/self is refused (status 1)")
        check("small\n7" in text3, "a size that is not larger is refused (status 7)")
        check("huge\n7" in text3, "a size past DAVM_MEM_LIMIT is refused (status 7)")
        log = log_text(logpath)
        check("GROW dst=999 size=16384 -> status 1" in log,
              "the node logged the foreign-dst refusal, not silence")
    finally:
        c = None
        try:
            proc.terminate()
            proc.wait(timeout=5)
        except Exception:
            proc.kill()
        logfh.close()
        print("node log: %s" % logpath)

    print("== %d passed, %d failed ==" % (PASS, FAIL))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
