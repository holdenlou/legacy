#!/usr/bin/env python3
"""A sleeping guest migrates at its wake-up safe point.

SLEEP() is a non-migratable region (SET_NON_MIGRATABLE ... SET_MIGRATABLE), so a
pause arriving during a sleep is only recorded: the VM keeps running and parks
right after the wake-up was consumed. The image therefore never carries host
resources - the destination just continues. Checks:

  1. a pause inside SLEEP is deferred, then parks at the safe point;
  2. the image has no resource block and the destination prints DONE once;
  3. the source never answers the sleep for a VM it gave away;
  4. if the migration is abandoned, the source still prints its own DONE;
  5. a VM without a sleep migrates like before.

Usage:
  test_migrate_sleep.py --exe <node exe> --dasic .. --dasm .. --dlink ..
                        --runtime .. [--port-base N]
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
    src = os.path.join(workdir, name + ".dasic")
    asm = os.path.join(workdir, name + ".asm")
    obj = os.path.join(workdir, name + ".obj")
    rt = os.path.join(workdir, "runtime.obj")
    bin_ = os.path.join(workdir, name + ".bin")
    with open(src, "w", encoding="ascii", newline="\n") as fh:
        fh.write(source)
    steps = ((dasm, [runtime_asm, "-o", rt]), (dasic, [src, asm]),
             (dasm, [asm, "-o", obj]), (dlink, [obj, rt, "-o", bin_]))
    for exe, args in steps:
        p = subprocess.run([exe] + args, capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        if p.returncode != 0:
            print("build step failed: %s\n%s%s" % (exe, p.stdout, p.stderr))
            return None
    return bin_


# Three-second sleep, then report; afterwards park in a long sleep so the VM
# does not spin. Only "DONE" matters to the checks.
SOURCE = ('MODE ADVANCE\n'
          'EXTERN SLEEP(SECS AS INT) RETURNS VOID\n'
          ';summary: sleep\n'
          ';PARAM SECS: seconds to wait\n'
          'PRINT "START\\n"\n'
          'SLEEP(3)\n'
          'PRINT "DONE\\n"\n'
          'SLEEP(30)\n'
          'END\n')

# No host resources: a plain compute loop.
PLAIN = ('MODE ADVANCE\n'
         'DIM I ;delay counter\n'
         'AGAIN:\n'
         'LET I = I + 1\n'
         'IF I < 40000 THEN GOTO AGAIN\n'
         'PRINT "TICK\\n"\n'
         'LET I = 0\n'
         'GOTO AGAIN\n'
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

    def vms(self):
        """The 'vms' listing: lines until the blank terminator."""
        self.sock.sendall(b"vms\n")
        out = []
        while True:
            ln = self.line()
            if ln == "":
                return "\n".join(out)
            out.append(ln)

    def read_exact(self, n, timeout=20.0):
        self.sock.settimeout(timeout)
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                break
            self.buf += chunk
        raw, self.buf = self.buf[:n], self.buf[n:]
        return raw

    def start_bin(self, name, path, count=1, debug=0):
        data = open(path, "rb").read()
        ack = self.cmd("start %s %d %d %d" % (name, count, debug, len(data)))
        if ack != "OK":
            return ack
        self.sock.sendall(data)
        return self.line()

    def export_raw(self, vm_id):
        hdr = self.cmd("migrate_out_raw %d" % vm_id, 20)
        parts = hdr.split()
        if len(parts) != 3 or parts[0] != "MIGRATE-OUT":
            print("    export header: %r" % hdr)
            return None
        return self.read_exact(int(parts[2]))

    def import_raw(self, payload):
        self.sock.sendall(("migrate_in_raw %d\n" % len(payload)).encode())
        self.sock.sendall(payload)
        return self.line(20.0)

    def read_out(self, timeout=10.0):
        line = self.cmd("out", timeout)
        if not line.startswith("OUT "):
            return ""
        n = int(line[4:].strip())
        return self.read_exact(n).decode(errors="replace")

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def wait_port(port, timeout=20.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", port), 1).close()
            return True
        except OSError:
            time.sleep(0.05)
    return False


def collect(c, seconds):
    t0 = time.time()
    text = ""
    while time.time() - t0 < seconds:
        text += c.read_out(0.4)
        time.sleep(0.05)
    return text


def trailer_extra(payload):
    """Bytes after the fixed image trailer (yielded + run state).

    A paused VM owns no host resources any more (a sleeping guest can only be
    parked after its wake-up), so a well-formed image ends right there.
    """
    if len(payload) < 12 or payload[:4] != b"DVMG":
        return -1
    bin_size = int.from_bytes(payload[8:12], "little")
    img = 12 + bin_size
    mem_size = int.from_bytes(payload[img + 18:img + 22], "little")
    return len(payload) - (img + 1102 + mem_size)


def wait_state(c, vm_id, want, timeout=10.0):
    end = time.time() + timeout
    while time.time() < end:
        for line in c.vms().splitlines():
            parts = line.split()
            if parts and parts[0] == ("%d:" % vm_id) and parts[-1] == want:
                return True
        time.sleep(0.05)
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--dasic", required=True)
    ap.add_argument("--dasm", required=True)
    ap.add_argument("--dlink", required=True)
    ap.add_argument("--runtime", required=True)
    ap.add_argument("--port-base", type=int, default=9450)
    args = ap.parse_args()

    workdir = tempfile.mkdtemp(prefix="migsleep.")
    logs = []
    procs = []
    try:
        for i in (0, 1):
            log = open(os.path.join(workdir, "node%d.log" % i), "wb")
            logs.append(log)
            procs.append(subprocess.Popen(
                [args.exe, "--port", str(args.port_base + i), "--max-vm", "8"],
                stdout=log, stderr=subprocess.STDOUT))
        if not check(wait_port(args.port_base) and wait_port(args.port_base + 1),
                     "both nodes listen"):
            return 1
        a = Client(args.port_base)
        b = Client(args.port_base + 1)

        sb = build_program(args.dasic, args.dasm, args.dlink, args.runtime,
                           workdir, "sleepy", SOURCE)
        pb = build_program(args.dasic, args.dasm, args.dlink, args.runtime,
                           workdir, "plain", PLAIN)
        if not check(sb is not None and pb is not None, "built the test programs"):
            return 1

        # ---- 1+2: a sleep in progress, migrated; exactly one DONE ------------
        sr = a.start_bin("sleepy.bin", sb, 1, 0)
        check("ids=" in sr, "source VM started: %s" % sr)
        aid = int(sr.split("ids=")[1].split(",")[0])
        a.cmd("select %d" % aid)
        time.sleep(0.6)
        start = collect(a, 0.5)
        check("START" in start, "guest is running before the pause")
        check(a.cmd("pause", 5) in ("paused", "pause requested"),
              "a pause inside SLEEP is only requested")
        check(wait_state(a, aid, "paused", 8.0),
              "it parks at the wake-up safe point")
        img = a.export_raw(aid)
        check(img is not None and len(img) > 100, "exported (%d bytes)" % (len(img or b"")))
        check(trailer_extra(img or b"") == 4,
              "the image carries no resource block (%d trailing bytes)" % trailer_extra(img or b""))
        rm = a.cmd("remove %d" % aid)
        check("remov" in rm.lower(), "source VM removed (commit): %s" % rm)

        reply = b.import_raw(img)
        check(reply.startswith("MIGRATE-IN "), "imported on B: %s" % reply)
        bid = int(reply.split()[1]) if reply.startswith("MIGRATE-IN ") else -1
        if bid > 0:
            b.cmd("select %d" % bid)
            check(b.cmd("resume", 5) in ("running", "resumed"),
                  "destination VM resumed")
            got = collect(b, 6.0)
            check(got.count("DONE") == 1,
                  "destination printed DONE once (%d): %r" % (got.count("DONE"), got[-40:]))

        # The source's timer was released with the VM: nothing to answer there.
        check(a.cmd("vms").find("%d:" % aid) < 0, "source no longer lists the VM")
        check("DONE" not in collect(a, 1.0), "source printed no DONE")
        if bid > 0:
            b.cmd("remove %d" % bid)

        # ---- 3: migration abandoned -> the source's timer still fires --------
        sr = a.start_bin("sleepy2.bin", sb, 1, 0)
        aid2 = int(sr.split("ids=")[1].split(",")[0])
        a.cmd("select %d" % aid2)
        time.sleep(0.6)
        collect(a, 0.3)
        check(a.cmd("pause", 5) in ("paused", "pause requested"),
              "second VM: pause requested mid-sleep")
        check(wait_state(a, aid2, "paused", 8.0),
              "second VM parked at its safe point")
        img2 = a.export_raw(aid2)
        check(img2 is not None, "exported the second VM")
        check(a.cmd("resume", 5) in ("running", "resumed"),
              "migration abandoned: source resumed")
        got = collect(a, 4.5)
        check(got.count("DONE") == 1,
              "source still delivers its sleep DONE (%d)" % got.count("DONE"))
        check("DONE" not in collect(b, 0.6), "destination saw nothing (never imported)")
        a.cmd("remove %d" % aid2)

        # ---- a halted VM drops its timers ------------------------------------
        sr = a.start_bin("sleepy3.bin", sb, 1, 0)
        aid4 = int(sr.split("ids=")[1].split(",")[0])
        a.cmd("select %d" % aid4)
        time.sleep(0.6)
        collect(a, 0.2)
        h = a.cmd("halt", 5)
        check(h == "halted", "halted mid-sleep (%r)" % h)
        got = collect(a, 4.5)
        check("DONE" not in got, "a halted VM never answers its old sleep")
        check(a.cmd("restart %d" % aid4, 8).startswith("STARTED"),
              "halted VM started again from its image")
        got = collect(a, 1.0)
        check("START" in got, "the fresh run prints START")
        got = collect(a, 3.5)
        check(got.count("DONE") == 1, "the fresh run sleeps and prints DONE once")
        a.cmd("remove %d" % aid4)

        # ---- 4: a VM without resources migrates as before --------------------
        sr = a.start_bin("plain.bin", pb, 1, 0)
        aid3 = int(sr.split("ids=")[1].split(",")[0])
        a.cmd("select %d" % aid3)
        time.sleep(0.4)
        collect(a, 0.3)
        check(a.cmd("pause", 5) == "paused", "plain VM paused")
        img3 = a.export_raw(aid3)
        check(trailer_extra(img3 or b"") == 4,
              "plain image carries no resource block (%d trailing bytes)" % trailer_extra(img3 or b""))
        rm = a.cmd("remove %d" % aid3)
        check("remov" in rm.lower(), "plain source removed: %s" % rm)
        reply = b.import_raw(img3)
        check(reply.startswith("MIGRATE-IN "), "plain VM imported: %s" % reply)
        bid3 = int(reply.split()[1]) if reply.startswith("MIGRATE-IN ") else -1
        if bid3 > 0:
            b.cmd("select %d" % bid3)
            b.cmd("resume", 5)
            got = collect(b, 1.5)
            check("TICK" in got, "plain guest keeps running on the destination")
            b.cmd("remove %d" % bid3)
    finally:
        for p in procs:
            p.kill()
        for log in logs:
            log.close()

    print("\n== %d passed, %d failed ==" % (PASS, FAIL))
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
