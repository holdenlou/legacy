#!/usr/bin/env python3
"""Start (restart) and stop a VM on a cluster node - the manager's two actions.

`start <id>` is NOT the upload command: it runs an existing, HALTED VM again
from the image the node retained for it. The VM keeps its id and name; its
registers, PC, SP, flags, memory and heap are back at the initial state, and no
message or sleep timer from the previous run reaches it.

  1. a running VM cannot be started again ("not halted");
  2. a paused VM cannot either;
  3. after `halt` the VM reports halted and produces no more output;
  4. `start` runs it from the beginning again (the boot marker is printed a
     second time, which only happens if the image was loaded afresh);
  5. `stop` again and start again, to prove the state is reusable;
  6. `remove` still deletes it.

Usage:
  test_start.py --exe <node exe> --dasic <dasic> --dasm <dasm> --dlink <dlink>
                --runtime <runtime.asm> [--port N]
"""

import argparse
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
    rt = os.path.join(workdir, "runtime.obj")
    bin_ = os.path.join(workdir, name + ".bin")
    with open(src, "w", encoding="ascii", newline="\n") as fh:
        fh.write(source)
    steps = ((dasm, [runtime_asm, "-o", rt]),
             (dasic, [src, asm]),
             (dasm, [asm, "-o", obj]),
             (dlink, [obj, rt, "-o", bin_]))
    for exe, args in steps:
        p = subprocess.run([exe] + args, capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        if p.returncode != 0:
            print("build step failed: %s\n%s%s" % (exe, p.stdout, p.stderr))
            return None
    return bin_


# One boot marker, then a busy loop: the marker is only printed when the image
# starts from its first instruction, so a second marker proves a real start.
SOURCE = ('MODE ADVANCE\n'
          'DIM I ;loop counter\n'
          'PRINT "BOOT\\n"\n'
          'LOOP:\n'
          'LET I = I + 1\n'
          'GOTO LOOP\n'
          'END\n')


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


def wait_marks(c, marker, want, timeout):
    """Wait until `want` occurrences of marker have been seen; returns count."""
    t0 = time.time()
    seen = 0
    while time.time() - t0 < timeout:
        seen += c.read_out(0.5).count(marker)
        if seen >= want:
            break
        time.sleep(0.05)
    return seen


def wait_output_stops(c, seconds=1.5):
    """Collect output for a while and return how many BOOT markers arrived."""
    t0 = time.time()
    text = ""
    while time.time() - t0 < seconds:
        text += c.read_out(0.4)
        time.sleep(0.05)
    return text.count("BOOT")


def wait_for_port(port, timeout=20.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", port), 1).close()
            return True
        except OSError:
            time.sleep(0.05)
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--dasic", required=True)
    ap.add_argument("--dasm", required=True)
    ap.add_argument("--dlink", required=True)
    ap.add_argument("--runtime", required=True)
    ap.add_argument("--port", type=int, default=9421)
    args = ap.parse_args()

    workdir = tempfile.mkdtemp(prefix="starttest.")
    logpath = os.path.join(workdir, "node.log")
    logfh = open(logpath, "wb")
    proc = subprocess.Popen([args.exe, "--port", str(args.port), "--max-vm", "8"],
                            stdout=logfh, stderr=subprocess.STDOUT)
    try:
        if not check(wait_for_port(args.port), "node listens on %d" % args.port):
            return 1
        c = Client(args.port)
        print("== start/stop (%s) ==" % args.exe)

        b = build_program(args.dasic, args.dasm, args.dlink, args.runtime,
                          workdir, "boot", SOURCE)
        if not check(b is not None, "built the boot-marker program"):
            return 1

        sr = c.start_bin("boot.bin", b, 1, debug=0)
        check("ids=" in sr, "started the VM: %s" % sr)
        vid = int(sr.split("ids=")[1].split(",")[0])
        c.cmd("select %d" % vid)
        check(wait_marks(c, "BOOT", 1, 5) >= 1, "the VM booted once")

        # ---- 1. start is refused while the VM is running ---------------------
        reply = c.cmd("restart", 5)
        check(reply.startswith("error:") and "halt" in reply,
              "start on a running VM is refused: %r" % reply)

        # ---- 2. or while it is paused ---------------------------------------
        check(c.cmd("pause", 5) == "paused", "paused the VM")
        reply = c.cmd("restart", 5)
        check(reply.startswith("error:") and "halt" in reply,
              "start on a paused VM is refused: %r" % reply)
        check(c.cmd("resume") == "running", "resumed it")

        # ---- 3. stop (halt): no more output, state halted --------------------
        check(c.cmd("halt", 5) == "halted", "stop (halt) accepted")
        check(c.cmd("vm %d" % vid).endswith(" halted"), "the VM reports halted")
        check(c.cmd("regs") == "halted", "regs answers halted")
        check(wait_output_stops(c) == 0, "a halted VM produces no output")

        # ---- 4. start: same id, runs from the beginning ----------------------
        reply = c.cmd("restart", 5)
        check(reply == "STARTED %d" % vid, "start accepts the halted VM: %r" % reply)
        check(c.cmd("vm %d" % vid).endswith(" running"), "the VM runs again")
        check(wait_marks(c, "BOOT", 1, 5) >= 1,
              "it booted again (the image was loaded afresh)")

        # ---- 5. stop and start once more (state is reusable) -----------------
        check(c.cmd("halt", 5) == "halted", "stop again")
        reply = c.cmd("restart", 5)
        check(reply == "STARTED %d" % vid, "start again: %r" % reply)
        check(wait_marks(c, "BOOT", 1, 5) >= 1, "the third run booted")

        # ---- 6. remove ------------------------------------------------------
        check(c.cmd("halt", 5) == "halted", "stop before remove")
        rm = c.cmd("remove %d" % vid, 5)
        check(rm.startswith("REMOVED %d" % vid), "remove deletes the VM: %s" % rm)
        check(c.cmd("vm %d" % vid).startswith("error:"), "the VM is gone")
        c.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        logfh.close()

    print("\n== %d passed, %d failed ==" % (PASS, FAIL), flush=True)
    if FAIL == 0:
        shutil.rmtree(workdir, ignore_errors=True)
    else:
        print("node log kept in %s" % logpath)
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
