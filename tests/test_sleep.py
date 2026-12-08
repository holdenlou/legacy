#!/usr/bin/env python3
"""SLEEP message service test - runs against any DAVM cluster node.

The service is a delay request, not a VM-control feature: a guest sends
SEND(HOST, SLEEP, seconds) and then waits on its own (IDLE); the host counts the
seconds down and answers with an empty SLEEP_DONE. Nothing pauses the VM, so the
same DASIC program behaves the same on a CPU node and on the GPU node - this
script is node-agnostic and is run against both.

SLEEP is a runtime procedure: it returns nothing, and a VM has at most one sleep
outstanding (a repeat request replaces the pending one at the host). The programs
are plain DASIC; the only calls are to the runtime.

Scenarios
  1. SLEEP(1 second)     -> the VM stays RUNNING while it waits, and the answer
                            arrives about a second later, not sooner.
  2. SLEEP(0 seconds)    -> answered immediately (well under a second), and
                            using the call as a value is a compile error.
  3. two sleeps in a row -> the same VM sleeps twice; the single timer slot is
                            reused and each answer arrives in order.

Usage:
  test_sleep.py --exe <node exe> --dasic <dasic> --dasm <dasm> --dlink <dlink>
                --runtime <runtime.dasic|runtime.asm> [--port N]
"""

import argparse
import os
import socket
import subprocess
import sys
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

    # Build the runtime EVERY run. A runtime.obj left behind by an earlier run
    # was silently reused, and the link then failed on an undefined symbol once
    # the runtime had changed - the classic stale artefact trap, so do not cache
    # it. The runtime is DASIC source now; a prebuilt .asm is accepted too.
    if runtime_asm.endswith(".dasic"):
        rt_asm = os.path.join(workdir, "runtime.asm")
        p = subprocess.run([dasic, runtime_asm, rt_asm], capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        if p.returncode != 0:
            print("runtime compile failed:\n%s%s" % (p.stdout, p.stderr))
            return None
    else:
        rt_asm = runtime_asm
    p = subprocess.run([dasm, rt_asm, "-o", rt_obj], capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if p.returncode != 0:
        print("runtime assembly failed:\n%s%s" % (p.stdout, p.stderr))
        return None

    steps = ((dasic, [dasic_src, asm]),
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
              ';delay N seconds in the host timer service, then continue\n'
              ';PARAM SECS: whole seconds to wait\n')


def sleep_once_source(seconds, marker):
    """A plain DASIC procedure call to the runtime - no inline ASM.

    SLEEP lives in runtime.dasic, which every program links; EXTERN is the
    language's declaration for a function defined outside this file, and the
    call itself is an ordinary statement (SLEEP has no return value).
    """
    return ('MODE STANDARD\n' + SLEEP_DECL +
            '; ask the host for a delay, then wait for the answer\n'
            'SLEEP(%d)\n'
            'PRINT "%s\\n"\n'
            'END\n' % (seconds, marker))


def sleep_returns_source():
    """The call must not be usable as a value: SLEEP returns nothing."""
    return ('MODE STANDARD\n'
            'DIM R AS INT ;SLEEP has no return value, so this must not compile\n' + SLEEP_DECL +
            'LET R = SLEEP(0)\n'
            'PRINT "SLEEP0BAD\\n"\n'
            'END\n')


def sleep_twice_source():
    """Two sleeps in a row from one VM: the single timer slot is reused."""
    return ('MODE STANDARD\n' + SLEEP_DECL +
            'SLEEP(1)\n'
            'PRINT "S1OK\\n"\n'
            'SLEEP(1)\n'
            'PRINT "S2OK\\n"\n'
            'END\n')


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


def wait_for_marker(logpath, marker, timeout):
    """Poll the node log for marker; return the elapsed seconds, or None."""
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            with open(logpath, encoding="utf-8", errors="replace") as fh:
                if marker in fh.read():
                    return time.time() - t0
        except OSError:
            pass
        time.sleep(0.05)
    return None


def wait_for_port(port, timeout=20.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            with socket.create_connection(("127.0.0.1", port), 1):
                return True
        except OSError:
            time.sleep(0.1)
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True, help="the cluster node under test")
    ap.add_argument("--dasic", required=True)
    ap.add_argument("--dasm", required=True)
    ap.add_argument("--dlink", required=True)
    ap.add_argument("--runtime", required=True, help="runtime.dasic or a prebuilt runtime.asm (SLEEP lives there)")
    ap.add_argument("--port", type=int, default=9401)
    args = ap.parse_args()

    workdir = os.path.join(os.environ.get("TMPDIR", "/tmp"), "davm_sleep_test")
    os.makedirs(workdir, exist_ok=True)
    # Two files, not one: a node's stdout is the VM output stream and its stderr
    # carries the node's own log lines. Merging them interleaves the node's
    # per-message logging with the PRINT chars (the marker arrives chopped up), so
    # the markers are looked for in the VM output stream only.
    logpath = os.path.join(workdir, "node.out")
    errpath = os.path.join(workdir, "node.err")
    logfh = open(logpath, "w", encoding="utf-8", errors="replace")
    errfh = open(errpath, "w", encoding="utf-8", errors="replace")

    print("== SLEEP service (%s) ==" % args.exe, flush=True)
    proc = subprocess.Popen([args.exe, "--port", str(args.port), "--max-vm", "16"],
                            stdout=logfh, stderr=errfh)
    if not wait_for_port(args.port):
        check(False, "node listens on port %d" % args.port)
        proc.terminate()
        return 1
    check(True, "node listens on port %d" % args.port)

    c = Client(args.port)
    build = lambda name, src: build_program(args.dasic, args.dasm, args.dlink,
                                            args.runtime, workdir, name, src)

    # --- 1. one second, and the VM must stay running while it waits ----------
    b1 = build("sleep1", sleep_once_source(1, "SLEEP1OK"))
    if not check(b1 is not None, "built the 1-second program"):
        proc.terminate()
        return 1
    sr = c.start_bin("sleep1.bin", b1, 1, debug=0)
    check("ids=" in sr, "started the 1-second VM: %s" % sr)
    first_id = int(sr.split("ids=")[1].split()[0]) if "ids=" in sr else 0

    # while the VM waits in IDLE it is still a running VM: no pause, no halt
    state_line = c.cmd("vm %d" % first_id) if first_id else ""
    check("paused" not in state_line and "halted" not in state_line,
          "the waiting VM was not paused or halted (%s)" % state_line[:70])

    dt = wait_for_marker(logpath, "SLEEP1OK", 5.0)
    check(dt is not None, "the 1-second timer was answered (marker printed)")
    check(dt is not None and dt >= 0.9,
          "the answer waited for the second (%.2fs)" % (dt if dt is not None else -1))
    check(dt is not None and dt <= 3.0,
          "and it did not take much longer than a second (%.2fs)"
          % (dt if dt is not None else -1))

    # --- 2. zero seconds: answered at once; the call has no value ------------
    b0 = build("sleep0", sleep_once_source(0, "SLEEP0OK"))
    if check(b0 is not None, "built the 0-second program"):
        sr = c.start_bin("sleep0.bin", b0, 1, debug=0)
        check("ids=" in sr, "started the 0-second VM: %s" % sr)
        dt0 = wait_for_marker(logpath, "SLEEP0OK", 3.0)
        check(dt0 is not None and dt0 < 0.6,
              "seconds=0 was answered immediately (%.2fs)"
              % (dt0 if dt0 is not None else -1))
    bbad = build("sleepbad", sleep_returns_source())
    check(bbad is None, "using SLEEP as a value is a compile error (it returns nothing)")

    # --- 3. two sleeps in a row: one timer slot, reused ----------------------
    b2 = build("sleep2", sleep_twice_source())
    if check(b2 is not None, "built the two-sleep program"):
        sr = c.start_bin("sleep2.bin", b2, 1, debug=0)
        check("ids=" in sr, "started the two-sleep VM: %s" % sr)
        t0 = time.time()
        t_first = wait_for_marker(logpath, "S1OK", 5.0)
        t_after_first = time.time()
        t_second = wait_for_marker(logpath, "S2OK", 5.0)
        check(t_first is not None and t_second is not None,
              "both sleeps of one VM were answered (first=%s second=%s)"
              % (t_first, t_second))
        if t_first is not None and t_second is not None:
            first_at = t0 + t_first
            second_at = t_after_first + t_second
            check(0.8 <= t_first <= 3.0,
                  "the first sleep lasted its second (%.2fs)" % t_first)
            check(second_at - first_at >= 0.6,
                  "the second sleep was counted on its own (%.2fs after)"
                  % (second_at - first_at))

    # the node must still work afterwards: the timer thread must not have wedged
    # the host service or the control connection
    check(c.cmd("vms").startswith("2"), "the control connection still answers after the timers")
    c.close()

    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
    logfh.close()
    errfh.close()

    print("\n== %d passed, %d failed ==" % (PASS, FAIL), flush=True)
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
