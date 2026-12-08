#!/usr/bin/env python3
"""Does a DASIC "hello world" really run on a cluster node?

Works for any node kind - the x86linux CPU server and the intel_gpu server speak
the same protocol, so the same script proves both:

  build (optional)  dasic EX.dasic -> EX.asm, dasm -> obj, dasm runtime.asm,
                    dlink both -> EX.bin
  start             <node exe> --port N --max-vm 8
  upload            `start hello.bin 1 0 <size>` + OK + raw bin bytes
  verify            the PRINT text the VM sends (SEND) is routed by the
                    host and appears on the node's stdout

Usage (local, full toolchain):
  python hello_check.py --exe <node exe> --dasic <dasic> --dasm <dasm> \\
      --dlink <dlink> --source <hello.dasic> --runtime <runtime.asm>
Usage (remote node without a toolchain - feed an already built bin):
  python hello_check.py --exe <node exe> --bin <hello.bin>
"""
import argparse
import os
import socket
import subprocess
import sys
import tempfile
import time


def run(cmd):
    p = subprocess.run(cmd, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if p.returncode != 0:
        print("FAIL: command failed: %s\n%s%s" % (" ".join(cmd), p.stdout, p.stderr))
        sys.exit(2)


def build_bin(a, workdir):
    asm = os.path.join(workdir, "hello.asm")
    obj = os.path.join(workdir, "hello.obj")
    robj = os.path.join(workdir, "runtime.obj")
    binp = os.path.join(workdir, "hello.bin")
    run([a.dasic, a.source, asm])
    run([a.dasm, asm, "-o", obj])
    run([a.dasm, a.runtime, "-o", robj])
    run([a.dlink, obj, robj, "-o", binp])
    return binp


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True, help="cluster node executable")
    ap.add_argument("--port", type=int, default=9421)
    ap.add_argument("--timeout", type=float, default=30.0)
    ap.add_argument("--bin", help="use this bin instead of building one")
    ap.add_argument("--expect", default="Hello, world",
                    help="payload that must appear in the node output")
    ap.add_argument("--dasic"); ap.add_argument("--dasm")
    ap.add_argument("--dlink"); ap.add_argument("--source"); ap.add_argument("--runtime")
    a = ap.parse_args()

    workdir = tempfile.mkdtemp(prefix="hello-check")
    binp = a.bin if a.bin else build_bin(a, workdir)
    img = open(binp, "rb").read()
    print("bin : %s (%d bytes)" % (binp, len(img)))

    logpath = os.path.join(workdir, "node.log")
    log = open(logpath, "wb")
    proc = subprocess.Popen([a.exe, "--port", str(a.port), "--max-vm", "8"],
                            stdout=log, stderr=subprocess.STDOUT)
    text = ""
    try:
        time.sleep(1.5)
        s = socket.create_connection(("127.0.0.1", a.port), 10)
        s.settimeout(a.timeout)
        print("banner : %s" % s.recv(300).decode("utf-8", "replace").strip()[:70])
        s.sendall(("start hello.bin 1 0 %d\n" % len(img)).encode())
        print("ack    : %s" % s.recv(64).decode("utf-8", "replace").strip())
        s.sendall(img)
        print("started: %s" % s.recv(128).decode("utf-8", "replace").strip())

        deadline = time.time() + a.timeout
        while time.time() < deadline:
            time.sleep(0.5)
            log.flush()
            with open(logpath, "rb") as fh:
                text = fh.read().decode("utf-8", "replace")
            if a.expect in text:
                break
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=5)
        except Exception:
            pass
        log.close()

    print("--- node output (tail) ---")
    print(text.strip()[-600:])
    print("--- verdict ---")
    ok = a.expect in text
    print("PASS: the node ran the DASIC program and the PRINT payload arrived: %r"
          % a.expect if ok else
          "FAIL: the PRINT payload %r never appeared in the node output" % a.expect)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
