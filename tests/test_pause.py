#!/usr/bin/env python3
"""Pause a running VM - including one that is asleep in SLEEP or started debug=0.

The cluster manager sends exactly these commands: `select <id>`, `pause`,
`vms`, `resume`, `halt`. A pause must really stop the guest, not just set a host
flag:

  1. a debug=0 VM (the usual `start ... 0` path) stops at its next checkpoint
     even though it did not enable the debug hooks;
  2. a guest blocked in davm_idle() (SLEEP / INPUT) wakes up for the pause
     instead of staying asleep until its next message - the answer must be back
     long before a 3-second SLEEP would have finished;
  3. while paused the guest produces no output and does not send SLEEP requests;
  4. `resume` puts it back to work and the output continues;
  5. `halt` parks it first and leaves it in the table as halted;
  6. `remove` deletes it (a sleeping or parked VM must not leak its thread);
  7. `pause` sent on the same connection while a blocking `c` is outstanding
     (the IDE's Pause button) is served while the VM is still running.

Usage:
  test_pause.py --exe <node exe> --dasic <dasic> --dasm <dasm> --dlink <dlink>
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
    dasic_src = os.path.join(workdir, name + ".dasic")
    asm = os.path.join(workdir, name + ".asm")
    obj = os.path.join(workdir, name + ".obj")
    rt_obj = os.path.join(workdir, "runtime.obj")
    bin_ = os.path.join(workdir, name + ".bin")

    with open(dasic_src, "w", encoding="ascii", newline="\n") as fh:
        fh.write(source)

    # Assemble the runtime every run: a cached runtime.obj goes stale as soon as
    # the runtime gains an entry point, and the link then fails confusingly.
    steps = ((dasm, [runtime_asm, "-o", rt_obj]),
             (dasic, [dasic_src, asm]),
             (dasm, [asm, "-o", obj]),
             (dlink, [obj, rt_obj, "-o", bin_]))
    for exe, args in steps:
        p = subprocess.run([exe] + args, capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        if p.returncode != 0:
            print("build step failed: %s\n%s%s" % (exe, p.stdout, p.stderr))
            return None
    return bin_


SLEEP_DECL = ('EXTERN SLEEP(SECS AS INT) RETURNS VOID\n'
              ';summary: wait N seconds in the host timer service\n'
              ';PARAM SECS: whole seconds to wait\n')


def tick_source(seconds, marker):
    """Print `marker`, then SLEEP; loop forever."""
    return ('MODE ADVANCE\n' + SLEEP_DECL +
            'AGAIN:\n'
            'PRINT "%s\\n"\n'
            'SLEEP(%d)\n'
            'GOTO AGAIN\n'
            'END\n' % (marker, seconds))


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

    def read_out(self, timeout=10.0):
        """`out`: header line + raw captured output since this cursor."""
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


def wait_output(c, marker, timeout):
    """Poll `out` until marker appears; return (count, elapsed) or (0, None)."""
    t0 = time.time()
    seen = 0
    while time.time() - t0 < timeout:
        seen += c.read_out(1.0).count(marker)
        if seen:
            return seen, time.time() - t0
        time.sleep(0.05)
    return seen, None


def collect_output(c, seconds):
    """Collect VM output for `seconds` and return it (single reader cursor)."""
    t0 = time.time()
    text = ""
    while time.time() - t0 < seconds:
        text += c.read_out(0.5)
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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True, help="the cluster node under test")
    ap.add_argument("--dasic", required=True)
    ap.add_argument("--dasm", required=True)
    ap.add_argument("--dlink", required=True)
    ap.add_argument("--runtime", required=True, help="runtime.asm (SLEEP lives there)")
    ap.add_argument("--port", type=int, default=9411)
    args = ap.parse_args()

    workdir = tempfile.mkdtemp(prefix="pausetest.")
    logpath = os.path.join(workdir, "node.log")
    logfh = open(logpath, "wb")
    proc = subprocess.Popen([args.exe, "--port", str(args.port), "--max-vm", "16"],
                            stdout=logfh, stderr=subprocess.STDOUT)
    try:
        if not wait_for_port(args.port):
            print("FAIL: node did not listen on %d" % args.port)
            return 1
        c = Client(args.port)
        print("== pause a running VM (%s) ==" % args.exe)

        tick = build_program(args.dasic, args.dasm, args.dlink, args.runtime,
                             workdir, "tick", tick_source(1, "TICK"))
        slow = build_program(args.dasic, args.dasm, args.dlink, args.runtime,
                             workdir, "slow", tick_source(3, "SLOW"))
        if not check(tick is not None and slow is not None, "built the tick programs"):
            return 1

        # ---- 1. debug=0 VM, ordinary run ------------------------------------
        sr = c.start_bin("tick.bin", tick, 1, debug=0)
        check("ids=" in sr, "started a debug=0 VM: %s" % sr)
        vid = int(sr.split("ids=")[1].split(",")[0])
        c.cmd("select %d" % vid)
        n, dt = wait_output(c, "TICK", 5.0)
        check(n >= 1, "the VM runs before the pause (first TICK in %s)"
              % ("%.2fs" % dt if dt is not None else "timeout"))

        t0 = time.time()
        reply = c.cmd("pause", 5)
        dt = time.time() - t0
        check(reply == "paused", "pause answers after the VM really stopped: %r" % reply)
        check(dt < 0.5, "pause took effect at once (%.3fs)" % dt)
        st = c.cmd("vm %d" % vid)
        check(st.endswith(" paused"), "the node reports the VM as paused: %s" % st)
        regs = c.cmd("regs")
        check(regs.startswith("PC=0x"), "registers readable after pause: %s" % regs)

        collect_output(c, 0.3)     # drain what the guest sent before it parked
        paused_text = collect_output(c, 2.5)
        check(paused_text.count("TICK") == 0,
              "a paused VM produces no output for 2.5s (%d TICK)" % paused_text.count("TICK"))

        check(c.cmd("resume") == "running", "resume answers at once")
        n2, dt2 = wait_output(c, "TICK", 3.0)
        check(n2 >= 1, "output continues after resume (%.2fs)"
              % (dt2 if dt2 is not None else -1))

        # ---- 2. pause while the guest is inside a 3-second SLEEP ------------
        sr = c.start_bin("slow.bin", slow, 1, debug=0)
        check("ids=" in sr, "started the 3-second-sleep VM: %s" % sr)
        sid = int(sr.split("ids=")[1].split(",")[0])
        c.cmd("select %d" % sid)
        n, dt = wait_output(c, "SLOW", 5.0)
        check(n >= 1, "the slow VM printed and went to sleep")
        t0 = time.time()
        reply = c.cmd("pause", 5)
        dt = time.time() - t0
        check(reply == "paused",
              "pause wakes a guest asleep in SLEEP(3) and stops it: %r" % reply)
        check(dt < 0.5, "the SLEEP did not delay the pause (%.3fs, not 3s)" % dt)
        collect_output(c, 0.3)
        slow_text = collect_output(c, 2.0)
        check(slow_text.count("SLOW") == 0,
              "the sleeping VM stays quiet while paused (%d SLOW)" % slow_text.count("SLOW"))

        # ---- 3. halt and remove ---------------------------------------------
        check(c.cmd("halt", 5) == "halted", "halt accepts a paused VM")
        st = c.cmd("vm %d" % sid)
        check(st.endswith(" halted"), "the halted VM stays in the table: %s" % st)
        check(c.cmd("regs") == "halted", "regs says halted")
        rm = c.cmd("remove %d" % sid, 5)
        check(rm.startswith("REMOVED %d" % sid), "remove deletes the VM: %s" % rm)
        check(c.cmd("vm %d" % sid).startswith("error:"), "the VM is gone after remove")

        # ---- 4. pause while a blocking `c` is outstanding (the IDE's path) --
        # The IDE sends `pause` on the SAME connection after `c`, which the
        # server answers only when the VM stops. The line must be served while
        # the VM is still running, or the pause arrives after the stop it was
        # meant to cause (i.e. never, for a guest without breakpoints).
        cwait = build_program(args.dasic, args.dasm, args.dlink, args.runtime,
                              workdir, "cwait", tick_source(1, "CWAIT"))
        if check(cwait is not None, "built the program for the c+pause check"):
            sr = c.start_bin("cwait.bin", cwait, 1, debug=1)   # parks at entry
            check("ids=" in sr, "started a debug=1 VM: %s" % sr)
            wid = int(sr.split("ids=")[1].split(",")[0])
            c.cmd("select %d" % wid)
            c.sock.sendall(b"c\n")     # reply only when the VM stops
            time.sleep(0.4)
            t0 = time.time()
            c.sock.sendall(b"pause\n")
            r1 = c.line(5.0)
            r2 = c.line(5.0)
            check(r1 == "paused",
                  "pause sent behind a running c is served: %r" % r1)
            check(time.time() - t0 < 0.5,
                  "and it did not wait for the VM to stop on its own (%.3fs)"
                  % (time.time() - t0))
            check(r2.startswith("PC=0x"),
                  "the c command still answers with the parked state: %r" % r2)
            check(c.cmd("vm %d" % wid).endswith(" paused"),
                  "the VM is really paused after the c+pause pair")
            collect_output(c, 0.3)
            cw_text = collect_output(c, 1.5)
            check(cw_text.count("CWAIT") == 0,
                  "no output while paused after the c+pause pair (%d CWAIT)"
                  % cw_text.count("CWAIT"))
            check(c.cmd("resume") == "running", "resume after the c+pause pair")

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
