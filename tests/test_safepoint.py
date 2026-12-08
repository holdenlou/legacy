import os, socket, subprocess, sys, time

EXE  = os.environ.get("SP_EXE", "/home/david/davm-imp/x86linux/build/davm-cluster-server")
DASM = os.environ.get("SP_DASM", "/home/david/dasm/build/dasm")
DLNK = os.environ.get("SP_DLINK", "/home/david/dasm/build/dlink")
BASE = int(os.environ.get("SP_PORT", "19700"))
OUT  = os.environ.get("SP_OUT", "/tmp/sp")
os.makedirs(OUT, exist_ok=True)

g_pass = g_fail = 0
def check(name, ok):
    global g_pass, g_fail
    if ok: g_pass += 1; print("PASS:", name, flush=True)
    else:  g_fail += 1; print("FAIL:", name, flush=True)

def build(tag, src):
    asm = os.path.join(OUT, tag + ".asm"); obj = os.path.join(OUT, tag + ".obj")
    binf = os.path.join(OUT, tag + ".bin")
    open(asm, "w").write(src)
    for cmd in ([DASM, asm, "-o", obj], [DLNK, obj, "-o", binf]):
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    return open(binf, "rb").read()

class Node:
    def __init__(self, port, tag):
        self.log = open(os.path.join(OUT, tag + ".log"), "wb")
        self.p = subprocess.Popen([EXE, "--port", str(port), "--max-vm", "8"],
                                  stdout=self.log, stderr=subprocess.STDOUT)
        self.s = None
        for _ in range(600):
            try:
                self.s = socket.create_connection(("127.0.0.1", port), 0.5); break
            except OSError: time.sleep(0.05)
        assert self.s, tag
        self.s.settimeout(20)
        self.f = self.s.makefile("rwb", buffering=0)
        self.line()
    def line(self, t=20):
        self.s.settimeout(t)
        return self.f.readline().decode(errors="replace").rstrip("\r\n")
    def cmd(self, c, t=20):
        self.s.sendall(c.encode() + b"\n"); return self.line(t)
    def rx(self, n):
        b = b""
        while len(b) < n: b += self.s.recv(n - len(b))
        return b
    def vms(self, t=10):
        self.s.sendall(b"vms\n")
        out = []
        self.s.settimeout(t)
        while True:
            ln = self.f.readline().decode(errors="replace").rstrip("\r\n")
            if ln == "": break
            out.append(ln)
        return out
    def state(self, vid, t=10):
        for ln in self.vms(t):
            parts = ln.split()
            if parts and parts[0] == ("%d:" % vid): return parts[-1]
        return None
    def out(self):
        h = self.cmd("out", 5)
        return self.rx(int(h[4:])) if h.startswith("OUT ") else b""
    def stop(self):
        try: self.p.kill()
        except Exception: pass

SPIN = """
start:
    LDI A, 1
spin:
    INC A
    JMP spin
"""

DEFER = """
start:
    SET_NON_MIGRATABLE
    LDI B, 200
outer:
    LDI D, 65535
inner:
    DEC D
    JNZ inner
    DEC B
    JNZ outer
    SET_MIGRATABLE
spin:
    INC A
    JMP spin
"""

def start(node, bin, name="guest.bin"):
    line = node.cmd("start %s 1 0 %d" % (name, len(bin)))
    node.s.sendall(bin)
    ack = node.line(20)
    vid = int(ack.split("ids=")[1].split(",")[0])
    node.cmd("select %d" % vid)
    return vid

def main():
    a = Node(BASE, "sp_a")
    b = Node(BASE + 1, "sp_b")
    try:
        # 1. default state is migratable: pause lands at once
        bin_spin = build("spin", SPIN)
        v = start(a, bin_spin, "spin.bin")
        time.sleep(0.15)
        r = a.cmd("pause", 10)
        check("1a pause on a migratable VM answers %r" % r, r in ("paused", "pause requested"))
        check("1b it is paused immediately", a.state(v) == "paused")

        # 2. SET_NON_MIGRATABLE defers the pause; SET_MIGRATABLE parks it
        bin_defer = build("defer", DEFER)
        v = start(a, bin_defer, "defer.bin")
        time.sleep(0.15)
        r = a.cmd("pause", 10)
        check("2a pause during a non-migratable region is only requested (%r)" % r, r == "pause requested")
        time.sleep(0.4)
        check("2b the VM keeps running while !migratable", a.state(v) == "running")
        parked = False
        for _ in range(1200):   # the GPU executes this loop ~5x slower than the CPU
            if a.state(v) == "paused": parked = True; break
            time.sleep(0.05)
        check("2c it parks at SET_MIGRATABLE", parked)

        # 3. no pending pause: SET_MIGRATABLE just continues
        v = start(a, bin_defer, "defer.bin")
        time.sleep(2.5)
        check("3  no pending pause: the VM is still running", a.state(v) == "running")

        # 4. SLEEP: non-migratable while waiting, parks after sleep-done
        sleep_bin = open(os.environ.get("SP_SLEEP_BIN", "/tmp/hp/hs2.bin"), "rb").read()
        v = start(a, sleep_bin, "sleep.bin")
        got = b""
        for _ in range(100):
            got += a.out()
            if got.count(b"\n") >= 2: break
            time.sleep(0.03)
        r = a.cmd("pause", 10)
        check("4a pause inside SLEEP is deferred (%r)" % r, r == "pause requested")
        time.sleep(0.3)
        check("4b the sleeper keeps running", a.state(v) == "running")
        parked = False
        for _ in range(100):
            if a.state(v) == "paused": parked = True; break
            time.sleep(0.05)
        check("4c it parks after sleep-done + SET_MIGRATABLE", parked)

        # 5. a non-migratable VM cannot be snapshotted
        v = start(a, sleep_bin, "sleep.bin")
        time.sleep(0.3)
        a.out()
        hdr = a.cmd("migrate_out_raw %d" % v, 10)
        check("5  migration is refused inside SLEEP (%r)" % hdr, hdr.startswith("error:"))

        # 6. a paused VM still migrates and resumes after the move
        v = start(a, sleep_bin, "sleep.bin")
        time.sleep(0.3)
        a.out()
        a.cmd("pause", 10)
        for _ in range(100):
            if a.state(v) == "paused": break
            time.sleep(0.05)
        check("6a the sleeper parked after the wake-up", a.state(v) == "paused")
        hdr = a.cmd("migrate_out_raw %d" % v, 20)
        check("6b the paused VM still exports", hdr.startswith("MIGRATE-OUT"))
        n = int(hdr.split()[2]); img = a.rx(n)
        b.s.sendall(("migrate_in_raw %d\n" % len(img)).encode()); b.s.sendall(img)
        rep = b.line(20)
        check("6c the import answers (%r)" % rep, rep.startswith("MIGRATE-IN"))
        nid = int(rep.split()[1])
        b.cmd("select %d" % nid)
        check("6d the imported VM is paused", b.state(nid) == "paused")
        b.cmd("resume")
        q = b""
        t0 = time.time()
        while time.time() - t0 < 5 and b"\n" not in q:
            q += b.out(); time.sleep(0.03)
        nums = [x for x in q.split(b"\n") if x.strip().isdigit()]
        check("6e it prints the next line after resume (%r)" % nums[:1], len(nums) > 0)
    finally:
        a.stop(); b.stop()
    print("\n== %d passed, %d failed ==" % (g_pass, g_fail), flush=True)
    return 0 if g_fail == 0 else 1

sys.exit(main())
