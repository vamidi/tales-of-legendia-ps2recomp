#!/usr/bin/env python3
"""Reference-side dump of the GIF records emitted by FUN_001593A0.

Break at 0x00160094 (right after the `jal FUN_001593A0`), where a1 = first
record and v0 = one-past-last.  Dump the records and decode both possible
A+D orientations.  Read-only; resumes automatically.

Usage: python ref_packet.py <seconds> [maxhits]
"""
import json
import socket
import sys
import time

HOST, PORT = "127.0.0.1", 21512
BP = 0x00160094


class Dbg:
    def __init__(self):
        self.s = socket.create_connection((HOST, PORT), timeout=10)
        self.s.settimeout(10)
        self.buf = b""

    def cmd(self, req):
        self.s.sendall((json.dumps(req) + "\n").encode())
        while b"\n" not in self.buf:
            chunk = self.s.recv(1 << 16)
            if not chunk:
                raise RuntimeError("debug server closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode())

    def ok(self, req):
        r = self.cmd(req)
        if not r.get("ok"):
            raise RuntimeError(f"{req.get('cmd')}: {r.get('error')}")
        return r

    def gprs(self):
        d = self.ok({"cmd": "read_registers", "cpu": "ee", "category": 0}).get("data", {})
        out = {}
        for r in d.get("GPR", {}).get("regs", []):
            out[r["name"]] = int(r["value"][-8:], 16)
        return out

    def raw(self, addr, length):
        r = self.ok({"cmd": "read_memory", "cpu": "ee", "address": addr, "length": length})
        return bytes.fromhex(r.get("hex", ""))

    def u32(self, addr):
        return int.from_bytes(self.raw(addr, 4), "little")


def tex0(v):
    return (f"tbp0={v & 0x3FFF:5d} tbw={(v >> 14) & 0x3F:2d} psm={(v >> 20) & 0x3F:2d} "
            f"tw={(v >> 26) & 0xF:2d} th={(v >> 30) & 0xF:2d} tcc={(v >> 34) & 1} "
            f"cbp={(v >> 37) & 0x3FFF:5d}")


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 30.0
    maxhits = int(sys.argv[2]) if len(sys.argv) > 2 else 40
    d = Dbg()
    d.ok({"cmd": "set_breakpoint", "cpu": "ee", "address": BP, "temporary": False})
    print(f"bp 0x{BP:08X}, window {seconds}s", flush=True)
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    hits = 0
    try:
        while time.time() - t0 < seconds:
            st = d.ok({"cmd": "status", "cpu": "ee"}).get("data", {})
            if not st.get("paused"):
                time.sleep(0.04)
                continue
            g = d.gprs()
            hits += 1
            a1, v0, gp = g.get("a1", 0), g.get("v0", 0), g.get("gp", 0)
            n = v0 - a1 if a1 <= v0 <= a1 + 0x200 else 0
            cnt = d.u32((gp - 0x7B80) & 0xFFFFFFFF) if gp else 0
            print(f"#{hits:4d} t={time.time()-t0:7.2f}s a1=0x{a1:08X} v0=0x{v0:08X} "
                  f"n={n:#x} count={cnt + 0x10} ra=0x{g.get('ra',0):08X}", flush=True)
            if 0 < n <= 0x200:
                data = d.raw(a1, n)
                for off in range(0, n, 16):
                    rec = data[off:off + 16]
                    w = [int.from_bytes(rec[i:i + 4], "little") for i in range(0, 16, 4)]
                    q0 = int.from_bytes(rec[0:8], "little")
                    q1 = int.from_bytes(rec[8:16], "little")
                    print(f"      +{off:03X} {rec.hex(' ')}", flush=True)
                    print(f"           w0={w[0]:08X} w1={w[1]:08X} w2={w[2]:08X} w3={w[3]:08X}"
                          f" | q0={q0:016X} q1={q1:016X}", flush=True)
                    # A+D: value=q0, reg desc=q1 low byte
                    print(f"           AD v=q0 reg=0x{q1 & 0xFF:02X} -> {tex0(q0)}"
                          f"   | alt v=q1 reg=0x{q0 & 0xFF:02X} -> {tex0(q1)}", flush=True)
            if hits >= maxhits:
                break
            d.ok({"cmd": "resume", "cpu": "ee"})
            time.sleep(0.01)
    finally:
        try:
            d.ok({"cmd": "remove_breakpoint", "cpu": "ee", "address": BP})
        except Exception:
            pass
        print(f"done: {hits} hits", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
