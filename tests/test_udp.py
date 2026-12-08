#!/usr/bin/env python3
"""UDP host service (x86linux): SEND / LISTEN / REQUEST-RESPONSE end to end.

Every message is id 10 with one 12-byte header:
  type u8 | status u8 | reqid u16 | port u16 | addr[4] | len u16

  type 0 SEND          -> type 1 SEND_RESULT (reqid 0)
  type 2 LISTEN        -> type 3 LISTEN_RESULT
  datagram arrives     -> type 4 RECEIVED
  type 5 REQUEST       -> type 1 SEND_RESULT (ACK with the assigned reqid)
                       -> type 6 RESPONSE with the same reqid

A REQUEST leaves the host as "reqid u16 | data"; the echo server here replies
"reqid u16 | PONG:data". The client VM never listens: the host receive thread
maps the reqid back to the VM and posts a RESPONSE message.

Usage:
  test_udp.py --exe build/davm --dasm ../../dasm/build/dasm
              --dlink ../../dasm/build/dlink [--debug-port N]
"""

import argparse
import os
import socket
import subprocess
import sys
import tempfile
import threading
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


def build(dasm, dlink, workdir, name, asm_text):
    asm = os.path.join(workdir, name + ".asm")
    obj = os.path.join(workdir, name + ".obj")
    bin_ = os.path.join(workdir, name + ".bin")
    with open(asm, "w", encoding="ascii", newline="\n") as fh:
        fh.write(asm_text)
    for exe, args in ((dasm, [asm, "-o", obj]), (dlink, [obj, "-o", bin_])):
        p = subprocess.run([exe] + args, capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        if p.returncode != 0:
            print("build step failed: %s\n%s%s" % (exe, p.stdout, p.stderr))
            return None
    return bin_


def byte_rows(data, per_line=16):
    out = []
    for i in range(0, len(data), per_line):
        out.append("    .byte " + " ".join("0x%02X" % b for b in data[i:i + per_line]))
    return "\n".join(out)


def udp_header(type_, port=0, addr=(0, 0, 0, 0), dlen=0, status=0, reqid=0):
    return (bytes([type_, status]) + reqid.to_bytes(2, "little")
            + port.to_bytes(2, "little") + bytes(addr)
            + dlen.to_bytes(2, "little"))


def send_asm(send_port, payload=b"PING-UDP"):
    block = (b"\x01\x00" b"\x0A\x00"
             + (12 + len(payload)).to_bytes(2, "little")
             + udp_header(0, send_port, (127, 0, 0, 1), len(payload))
             + payload)
    return """
    LDI A, sb
    SEND
.wait:
    LD A, got
    LDI B, 1
    CMP A, B
    JNZ .wait
    HALT

res:
    ; PUSH D/B shifts the body (D+14 with the CALL alone) to D+18.
    PUSH D
    PUSH B
    LDI B, 10
    CMP A, B
    JNZ .ret
    LDSP D
    MOV A, D
    LDI B, 18
    ADD A, B
    LDBX B, A          ; type
    LDI A, 1
    CMP B, A
    JNZ .ret
    MOV A, D
    LDI B, 19
    ADD A, B
    LDBX B, A          ; status
    LDI A, 0
    CMP B, A
    JNZ .ret
    LDI B, 1
    ST B, got
.ret:
    POP B
    POP D
    RET

    SECTION INTERRUPT
INTHANDLER0:
    CALL res
    IRET
    ENDSECTION

    .data
sb:
%s
got:
    .byte 0
""" % byte_rows(block)


def listen_asm(port, once):
    if once:
        prologue = """
    LDI A, lb
    SEND
    LDI A, lb
    SEND
.poll:
    LD A, got
    LDI B, 1
    CMP A, B
    JNZ .poll
.done:
    HALT
"""
    else:
        prologue = """
    LDI A, lb
    SEND
    LDI A, lb
    SEND
.poll:
    JMP .poll
"""
    return """
%s

rx:
    PUSH D
    PUSH C
    PUSH B
    LDI B, 10
    CMP A, B
    JNZ .ret
    LDSP D
    MOV A, D
    LDI B, 20
    ADD A, B
    LDBX B, A          ; type
    LDI A, 4
    CMP B, A
    JNZ .ret
    MOV A, D
    LDI B, 18
    ADD A, B
    LDX C, A           ; message length (12 + data)
    LDI A, 12
    SUB C, A
    CMP C, 0
    JZ .send
    STB C, out_len
    MOV A, D
    LDI B, 32          ; data starts after the 12-byte header
    ADD A, B
    LDI B, out_data
.copy:
    LDBX D, A
    STBX B, D
    ADD A, 1
    ADD B, 1
    SUB C, 1
    CMP C, 0
    JNZ .copy
.send:
    LDI A, out_blk
    SEND
    LDI A, 1
    ST A, got
.ret:
    POP B
    POP C
    POP D
    RET

    SECTION INTERRUPT
INTHANDLER0:
    CALL rx
    IRET
    ENDSECTION

    .data
lb:
    .byte 0x01 0x00          ; target Host
    .byte 0x0A 0x00          ; msg 10
    .byte 0x12 0x00          ; len = 6 + 12
    .byte 0x02 0x00          ; type LISTEN, status 0
    .byte 0x00 0x00          ; reqid
    .byte 0x%02X 0x%02X      ; port
    .byte 0x00 0x00 0x00 0x00 ; addr
    .byte 0x00 0x00          ; data length
out_blk:
    .byte 0x01 0x00
    .byte 0x02 0x00
out_len:
    .byte 0x00 0x00
out_data:
%s
got:
    .byte 0
""" % (prologue, port & 0xFF, port >> 8, byte_rows(bytes(256)))


def big_rx_asm(port, expect):
    first = 0
    last = (expect - 1) & 0xFF
    lb = (b"\x01\x00" b"\x0A\x00" b"\x12\x00" b"\x02\x00"
          + b"\x00\x00" + port.to_bytes(2, "little") + b"\x00" * 6)

    def pblock(text):
        return (b"\x01\x00" b"\x02\x00" + len(text).to_bytes(2, "little") + text)

    return """
    LDI A, lb
    SEND
.poll:
    JMP .poll

rx:
    PUSH D
    PUSH C
    PUSH B
    LDI B, 10
    CMP A, B
    JNZ .ret
    LDSP D
    MOV A, D
    LDI B, 20
    ADD A, B
    LDBX B, A
    LDI A, 4
    CMP B, A
    JNZ .ret
    MOV A, D
    LDI B, 18
    ADD A, B
    LDX C, A
    LDI A, 12
    SUB C, A
    LDI A, %d
    CMP C, A
    JNZ .bad
    MOV A, D
    LDI B, 32
    ADD A, B
    LDBX B, A
    LDI A, %d
    CMP B, A
    JNZ .bad
    MOV A, D
    LDI B, %d
    ADD A, B
    LDBX B, A
    LDI A, %d
    CMP B, A
    JNZ .bad
    LDI A, okblk
    SEND
    JMP .ret
.bad:
    LDI A, badblk
    SEND
.ret:
    POP B
    POP C
    POP D
    RET

    SECTION INTERRUPT
INTHANDLER0:
    CALL rx
    IRET
    ENDSECTION

    .data
lb:
%s
okblk:
%s
badblk:
%s
""" % (expect, first, 32 + expect - 1, last, byte_rows(lb),
       byte_rows(pblock(b"BIG%d\n" % expect)), byte_rows(pblock(b"BADLEN\n")))


def rpc_asm(server_port, payload):
    n = len(payload)
    req = (b"\x01\x00" b"\x0A\x00" + (12 + n).to_bytes(2, "little")
           + udp_header(5, server_port, (127, 0, 0, 1), n) + payload)
    tim = b"TIMEOUT\n"
    timblk = b"\x01\x00" b"\x02\x00" + len(tim).to_bytes(2, "little") + tim
    return """
    LDI A, req
    SEND
.wait:
    LD A, got
    LDI B, 1
    CMP A, B
    JNZ .wait
    HALT

rx:
    PUSH D
    PUSH C
    PUSH B
    LDI B, 10
    CMP A, B
    JNZ .ret
    LDSP D
    MOV A, D
    LDI B, 20
    ADD A, B
    LDBX B, A          ; type
    LDI A, 1
    CMP B, A
    JNZ .chk6
    MOV A, D
    LDI B, 22
    ADD A, B
    LDX C, A           ; ACK reqid
    ST C, ackid
    JMP .ret
.chk6:
    LDI A, 6
    CMP B, A
    JNZ .ret
    MOV A, D
    LDI B, 22
    ADD A, B
    LDX C, A           ; response reqid
    ; The response can interrupt the ACK handler before ackid is stored; with
    ; one request in flight, adopt the id when ackid is still 0.
    LD A, ackid
    CMP C, A
    JZ .match
    LD A, ackid
    CMP A, 0
    JNZ .ret
.match:
    ST C, ackid
    MOV A, D
    LDI B, 21
    ADD A, B
    LDBX B, A          ; status
    LDI A, 0
    CMP B, A
    JNZ .timeout
    MOV A, D
    LDI B, 30
    ADD A, B
    LDX C, A           ; data length
    CMP C, 0
    JZ .sendok
    LDI B, ok_len
    STX B, C
    MOV A, D
    LDI B, 32
    ADD A, B
    LDI B, ok_data
.copy:
    LDBX D, A
    STBX B, D
    ADD A, 1
    ADD B, 1
    SUB C, 1
    CMP C, 0
    JNZ .copy
.sendok:
    LDI A, okblk
    SEND
    LDI A, 1
    ST A, got
    JMP .ret
.timeout:
    LDI A, timblk
    SEND
    LDI A, 1
    ST A, got
.ret:
    POP B
    POP C
    POP D
    RET

    SECTION INTERRUPT
INTHANDLER0:
    CALL rx
    IRET
    ENDSECTION

    .data
req:
%s
okblk:
    .byte 0x01 0x00 0x02 0x00
ok_len:
    .byte 0x00 0x00
ok_data:
%s
timblk:
%s
ackid:
    .byte 0
got:
    .byte 0
""" % (byte_rows(req), byte_rows(bytes(1024)), byte_rows(timblk))


SPIN_ASM = """
.spin:
    JMP .spin
"""


class EchoServer(threading.Thread):
    def __init__(self, reply=True):
        super().__init__(daemon=True)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.reply = reply
        self.done = False
        self.seen = []

    def run(self):
        while not self.done:
            try:
                data, addr = self.sock.recvfrom(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if len(data) < 2:
                continue
            self.seen.append(data)
            if self.reply:
                try:
                    self.sock.sendto(data[:2] + b"PONG:" + data[2:], addr)
                except OSError:
                    pass

    def stop(self):
        self.done = True
        self.join(timeout=2)
        self.sock.close()


def pick_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def read(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            return fh.read()
    except OSError:
        return ""


def wait_for(path, needle, timeout=8.0):
    end = time.time() + timeout
    while time.time() < end:
        if needle in read(path):
            return True
        time.sleep(0.05)
    return False


def wait_count(path, needle, count, timeout=8.0):
    end = time.time() + timeout
    while time.time() < end:
        if read(path).count(needle) >= count:
            return True
        time.sleep(0.05)
    return False


class Node:
    def __init__(self, exe, workdir, tag, bins, debug_port=None, env_extra=None):
        self.out = os.path.join(workdir, tag + ".out")
        self.err = os.path.join(workdir, tag + ".err")
        args = [exe]
        if debug_port:
            args += ["--debug-port", str(debug_port)]
        args += bins
        env = dict(os.environ)
        if env_extra:
            env.update(env_extra)
        self.fo = open(self.out, "wb")
        self.fe = open(self.err, "wb")
        self.proc = subprocess.Popen(args, stdout=self.fo, stderr=self.fe, env=env)
        self.out_path = self.out
        self.err_path = self.err

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)
        self.fo.close()
        self.fe.close()

    def wait_exit(self, timeout=8.0):
        try:
            return self.proc.wait(timeout=timeout) == 0
        except subprocess.TimeoutExpired:
            return False


class DebugClient:
    def __init__(self, port, timeout=5.0):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout)
        self.buf = b""
        self.line()

    def line(self, timeout=5.0):
        self.sock.settimeout(timeout)
        while b"\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                return ""
            self.buf += chunk
        raw, self.buf = self.buf.split(b"\n", 1)
        return raw.decode(errors="replace").rstrip("\r")

    def cmd(self, text, timeout=5.0):
        self.sock.sendall(text.encode() + b"\n")
        return self.line(timeout)

    def close(self):
        self.sock.close()


def free_debug_port(start):
    for p in range(start, start + 60):
        s = socket.socket()
        try:
            s.bind(("127.0.0.1", p))
            s.close()
            return p
        except OSError:
            s.close()
    return start


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--dasm", required=True)
    ap.add_argument("--dlink", required=True)
    ap.add_argument("--debug-port", type=int, default=8790)
    args = ap.parse_args()

    tmp = tempfile.mkdtemp(prefix="dvudp-")
    exe = os.path.abspath(args.exe)
    dasm = os.path.abspath(args.dasm)
    dlink = os.path.abspath(args.dlink)
    dbg_base = free_debug_port(args.debug_port)

    spin = build(dasm, dlink, tmp, "spin", SPIN_ASM)
    if not spin:
        print("cannot build the spin guest")
        return 1

    # ---- 1. SEND ---------------------------------------------------------
    rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx.bind(("127.0.0.1", 0))
    rx.settimeout(8.0)
    dst_port = rx.getsockname()[1]
    sendbin = build(dasm, dlink, tmp, "send", send_asm(dst_port))
    node = Node(exe, tmp, "send", [sendbin], dbg_base)
    try:
        data, addr = rx.recvfrom(2048)
        check(data == b"PING-UDP", "SEND delivers the exact payload (%r)" % data)
        check(node.wait_exit(8.0), "the guest got SEND_RESULT (status 0) and halted")
        err = read(node.err_path)
        check("[udp] send vm=" in err and "len=8 ok" in err,
              "the host reports the send with its byte length")
    except socket.timeout:
        check(False, "SEND: no datagram within 8 s")
    finally:
        node.stop()
        rx.close()

    # ---- 1b. largest plain SEND payload ----------------------------------
    big_payload = bytes([i & 0xFF for i in range(1012)])
    rx2 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx2.bind(("127.0.0.1", 0))
    rx2.settimeout(8.0)
    big_port = rx2.getsockname()[1]
    bigsend = build(dasm, dlink, tmp, "sendbig", send_asm(big_port, big_payload))
    node = Node(exe, tmp, "sendbig", [bigsend], free_debug_port(dbg_base + 20))
    try:
        data, addr = rx2.recvfrom(2048)
        check(data == big_payload, "a 1012-byte SEND payload arrives byte for byte")
        check(node.wait_exit(8.0), "the big sender got SEND_RESULT and halted")
        check("len=1012 ok" in read(node.err_path),
              "the host reports the 1012-byte send")
    except socket.timeout:
        check(False, "1012-byte SEND: no datagram within 8 s")
    finally:
        node.stop()
        rx2.close()

    # ---- 2. LISTEN -------------------------------------------------------
    lport = pick_port()
    listen = build(dasm, dlink, tmp, "listen", listen_asm(lport, once=False))
    node = Node(exe, tmp, "listen", ["%s@1" % listen, "%s@1" % spin], dbg_base + 1)
    try:
        check(wait_for(node.err_path, "[udp] listen vm=256 port=%d status=0" % lport),
              "LISTEN binds port %d" % lport)
        check(wait_count(node.err_path, "port=%d status=0" % lport, 2),
              "a repeated listen from the same VM is idempotent")
        tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        tx.bind(("127.0.0.1", 0))
        sport = tx.getsockname()[1]
        tx.sendto(b"HELLO-UDP", ("127.0.0.1", lport))
        tx.close()
        check(wait_for(node.out_path, "HELLO-UDP"),
              "the VM receives the datagram bytes intact")
        check(wait_for(node.err_path, "[udp] rx vm=256 from=127.0.0.1:%d len=9" % sport),
              "RECEIVED carries source IP, source port and length")
    finally:
        node.stop()

    # ---- 2b. largest datagram to a VM ------------------------------------
    pg = pick_port()
    bigl = build(dasm, dlink, tmp, "biglisten", big_rx_asm(pg, len(big_payload)))
    node = Node(exe, tmp, "biglisten", ["%s@1" % bigl, "%s@1" % spin],
                free_debug_port(dbg_base + 21))
    try:
        check(wait_for(node.err_path, "[udp] listen vm=256 port=%d status=0" % pg),
              "the large-payload listener is up")
        t = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        t.sendto(big_payload, ("127.0.0.1", pg))
        t.close()
        check(wait_for(node.out_path, "BIG1012"),
              "the VM receives the whole 1012-byte payload (length and both ends)")
        check(wait_for(node.err_path, "len=1012"),
              "the host reports the big datagram with len=1012")
    finally:
        node.stop()

    # ---- 3. REQUEST / RESPONSE -------------------------------------------
    echo = EchoServer()
    echo.start()
    rpc = build(dasm, dlink, tmp, "rpc", rpc_asm(echo.port, b"PING"))
    node = Node(exe, tmp, "rpc", [rpc], free_debug_port(dbg_base + 22))
    try:
        check(wait_for(node.out_path, "PONG:PING"),
              "REQUEST/RESPONSE: the client received the server's answer")
        check(node.wait_exit(8.0), "the RPC client halted after the answer")
        err = read(node.err_path)
        check("rpc vm=256 id=" in err and "response vm=256 id=" in err,
              "the host assigned a request id and delivered the response")
        check(echo.seen and echo.seen[0][2:] == b"PING",
              "the server saw reqid | PING")
    finally:
        node.stop()
        echo.stop()

    # ---- 3b. two VMs, two outstanding requests ---------------------------
    echo2 = EchoServer()
    echo2.start()
    r1 = build(dasm, dlink, tmp, "rpc1", rpc_asm(echo2.port, b"ONE"))
    r2 = build(dasm, dlink, tmp, "rpc2", rpc_asm(echo2.port, b"TWO"))
    node = Node(exe, tmp, "rpc2vms", ["%s@1" % r1, "%s@1" % r2],
                free_debug_port(dbg_base + 23))
    try:
        check(wait_for(node.out_path, "PONG:ONE")
              and wait_for(node.out_path, "PONG:TWO"),
              "two VMs each get the response for their own request id")
    finally:
        node.stop()
        echo2.stop()

    # ---- 3c. silent server -> timeout ------------------------------------
    silent = EchoServer(reply=False)
    silent.start()
    rpc = build(dasm, dlink, tmp, "rpcto", rpc_asm(silent.port, b"LOST"))
    node = Node(exe, tmp, "rpcto", [rpc], free_debug_port(dbg_base + 24),
                env_extra={"DAVM_UDP_RPC_TIMEOUT_MS": "800"})
    try:
        check(wait_for(node.out_path, "TIMEOUT", 6.0),
              "an unanswered request becomes a RESPONSE with status 5")
        check(wait_for(node.err_path, "timeout", 6.0),
              "the host logs the expired request")
    finally:
        node.stop()
        silent.stop()

    # ---- 4. two VMs, two listener ports ----------------------------------
    pa, pb = pick_port(), pick_port()
    la = build(dasm, dlink, tmp, "la", listen_asm(pa, once=False))
    lb = build(dasm, dlink, tmp, "lb", listen_asm(pb, once=False))
    node = Node(exe, tmp, "two", ["%s@1" % la, "%s@1" % lb], dbg_base + 2)
    try:
        check(wait_for(node.err_path, "port=%d status=0" % pa)
              and wait_for(node.err_path, "port=%d status=0" % pb),
              "two VMs listen on two different ports")
        t = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        t.sendto(b"ONE-A", ("127.0.0.1", pa))
        t.sendto(b"TWO-B", ("127.0.0.1", pb))
        t.close()
        check(wait_for(node.out_path, "ONE-A") and wait_for(node.out_path, "TWO-B"),
              "both payloads reach their own VM")
        check(wait_for(node.err_path, "rx vm=256") and wait_for(node.err_path, "rx vm=257"),
              "the host tags each packet with the VM that registered the port")
    finally:
        node.stop()

    # ---- 5. duplicate listener port --------------------------------------
    pc = pick_port()
    l1 = build(dasm, dlink, tmp, "l1", listen_asm(pc, once=False))
    l2 = build(dasm, dlink, tmp, "l2", listen_asm(pc, once=False))
    node = Node(exe, tmp, "dup", ["%s@1" % l1, "%s@1" % l2], dbg_base + 3)
    try:
        check(wait_for(node.err_path, "port=%d status=0" % pc),
              "one VM owns port %d" % pc)
        owner = None
        end = time.time() + 6.0
        while time.time() < end and owner is None:
            err = read(node.err_path)
            if ("listen vm=256 port=%d status=6" % pc) in err:
                owner = 257
            elif ("listen vm=257 port=%d status=6" % pc) in err:
                owner = 256
            else:
                time.sleep(0.05)
        check(owner is not None,
              "a second VM gets status 6 (port in use) for the same port")
        t = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        t.sendto(b"ONLY-FIRST", ("127.0.0.1", pc))
        t.close()
        check(wait_for(node.out_path, "ONLY-FIRST"), "the port still delivers to its owner")
        time.sleep(0.5)
        check(read(node.out_path).count("ONLY-FIRST") == 1,
              "the refused listener never receives the packet")
    finally:
        node.stop()

    # ---- 6. VM halt releases the host socket -----------------------------
    pd = pick_port()
    once = build(dasm, dlink, tmp, "once", listen_asm(pd, once=True))
    node = Node(exe, tmp, "exit", ["%s@1" % once, "%s@1" % spin], dbg_base + 4)
    try:
        check(wait_for(node.err_path, "port=%d status=0" % pd), "listener VM is running")
        t = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        t.sendto(b"BYE", ("127.0.0.1", pd))
        t.close()
        check(wait_for(node.out_path, "BYE"), "the one-shot listener got its packet")
        check(wait_for(node.err_path, "exit code=", 8.0), "the listener VM halted")
        freed = False
        end = time.time() + 3.0
        while time.time() < end:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            try:
                s.bind(("0.0.0.0", pd))
                freed = True
                s.close()
                break
            except OSError:
                s.close()
                time.sleep(0.1)
        check(freed, "the host closed the listener socket when the VM exited")
    finally:
        node.stop()

    # ---- 7. oversized datagram dropped -----------------------------------
    pe = pick_port()
    big = build(dasm, dlink, tmp, "big", listen_asm(pe, once=False))
    node = Node(exe, tmp, "big", ["%s@1" % big, "%s@1" % spin], dbg_base + 5)
    try:
        check(wait_for(node.err_path, "port=%d status=0" % pe), "big-packet listener is up")
        t = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        t.sendto(b"X" * 1200, ("127.0.0.1", pe))
        check(wait_for(node.err_path, "dropped: 1200 > 1012"),
              "a datagram over the 1012-byte UDP cap is refused whole")
        t.sendto(b"STILL", ("127.0.0.1", pe))
        t.close()
        check(wait_for(node.out_path, "STILL"), "the listener still works after the drop")
    finally:
        node.stop()

    # ---- 8. migration refuses to carry a host socket ---------------------
    pf = pick_port()
    mig = build(dasm, dlink, tmp, "mig", listen_asm(pf, once=False))
    node = Node(exe, tmp, "mig", ["%s@1" % mig, "%s@1" % spin], dbg_base + 6)
    try:
        check(wait_for(node.err_path, "port=%d status=0" % pf), "migration-test listener is up")
        client = DebugClient(dbg_base + 6)
        reply = client.cmd("migrate_out 256 %s" % os.path.join(tmp, "mig.img"), 8.0)
        check(reply.startswith("error:") and "UDP listen socket" in reply,
              "migrate_out refuses a VM holding a UDP listener: %s" % reply)
        client.close()
    except OSError as e:
        check(False, "debugger connect failed: %s" % e)
    finally:
        node.stop()

    print("\nPASS %d  FAIL %d" % (PASS, FAIL))
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
