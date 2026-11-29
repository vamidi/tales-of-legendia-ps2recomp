#!/usr/bin/env python3
"""Dump the VU0 state the sprite transform actually consumes, in PCSX2.

Breakpoint 0x0015C390 (flush epilogue, after FUN_0015c2a0 ran the transform at 0x15CCB0). Reads:
  - VU0 vector float registers VF1..VF11 (category 4) - the matrix columns and scale/offset vectors
  - VU0 data memory 0x11004000..0x11004080
  - the vertex bank (s3) first vertex

Usage: python tools/ref_flush_vu0.py [seconds] [maxRecords] [afterCycles]
"""
import json
import socket
import struct
import sys
import time

HOST, PORT = "127.0.0.1", 21512
FLUSH = 0x0015C390


class Dbg:
    def __init__(self):
        self.s = socket.create_connection((HOST, PORT), timeout=10)
        self.s.settimeout(15)
        self.buf = b""

    def cmd(self, req):
        self.s.sendall((json.dumps(req) + "\n").encode())
        while b"\n" not in self.buf:
            chunk = self.s.recv(1 << 20)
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

    def status(self):
        return self.ok({"cmd": "status", "cpu": "ee"}).get("data", {})

    def gprs(self):
        d = self.ok({"cmd": "read_registers", "cpu": "ee", "category": 0}).get("data", {})
        return {r["name"]: int(r["value"], 16) for r in d.get("GPR", {}).get("regs", [])}

    def vu0f(self):
        d = self.ok({"cmd": "read_registers", "cpu": "ee", "category": 4}).get("data", {})
        out = {}
        for key in ("VU0F", "VU0"):
            if key in d:
                for r in d[key].get("regs", []):
                    out[r["name"].upper()] = r["value"]
        return out

    def read(self, addr, length):
        r = self.ok({"cmd": "read_memory", "cpu": "ee", "address": addr, "length": length})
        return bytes.fromhex(r.get("hex", ""))


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 30.0
    max_records = int(sys.argv[2]) if len(sys.argv) > 2 else 6
    after = int(sys.argv[3]) if len(sys.argv) > 3 else 0
    d = Dbg()
    if after:
        while int(d.status().get("cycles", 0)) < after:
            time.sleep(0.2)
    d.ok({"cmd": "set_breakpoint", "cpu": "ee", "address": FLUSH, "temporary": False})
    print(f"flush breakpoint armed; keys: {list((d.vu0f() or {}).keys())[:8]}", flush=True)
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    n = 0
    try:
        while time.time() - t0 < seconds and n < max_records:
            st = d.status()
            if not st.get("paused"):
                time.sleep(0.01)
                continue
            g = d.gprs()
            n += 1
            qwc = g.get("s0", 0)
            bank = 0x70000000 + (g.get("s3", 0) & 0x3FFF)
            mem = d.read(0x11004000, 0x40)
            vf = d.vu0f()
            print(f"--- flush #{n} t={time.time()-t0:.2f}s qwc={qwc} madr=0x{g.get('s1',0)&0x0FFFFFFF:08X}",
                  flush=True)
            for r in range(1, 12):
                for name in (f"VF{r}", f"vf{r}", f"VU0F{r}"):
                    if name in vf:
                        print(f"    {name} = {vf[name]}", flush=True)
                        break
            print("    vu0mem[0..0x40] =", " ".join(f"{w:08X}" for w in struct.unpack("<16I", mem)),
                  flush=True)
            b = d.read(bank, 0x30)
            print("    bank v0 =", " ".join(f"{w:08X}" for w in struct.unpack("<12I", b)), flush=True)
            d.ok({"cmd": "resume", "cpu": "ee"})
            time.sleep(0.01)
    finally:
        try:
            d.ok({"cmd": "remove_breakpoint", "cpu": "ee", "address": FLUSH})
        except Exception:
            pass
        try:
            d.ok({"cmd": "resume", "cpu": "ee"})
        except Exception:
            pass
        print(f"done: {n} flushes", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
