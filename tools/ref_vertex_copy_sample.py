#!/usr/bin/env python3
"""Sample every vertex copy in the sprite engine and classify what is being copied.

Breakpoint 0x0015C408 (`sqc2 $vf3, 0x20($v0)` in FUN_0015c3b0). At every hit the staged vertex
(ctx+0x1200) is still intact, so one 0x20-byte read classifies the vertex the bank is receiving:

    fixed : colour dword == 0x00000080 / 0x00000040   (GS-native bytes)
    float : colour dword has a 0x3F/0x3E exponent      (normalised floats)

The run waits until the guest has reached `--after-cycles` (default 2.95e9 ~ 10.0 s) before arming,
so the sampling window covers the logo-card draws instead of the boot.

Usage: python tools/ref_vertex_copy_sample.py [seconds] [afterCycles]
"""
import json
import socket
import struct
import sys
import time

HOST, PORT = "127.0.0.1", 21512
COPY_PC = 0x0015C408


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
        out = {}
        for r in d.get("GPR", {}).get("regs", []):
            out[r["name"]] = int(r["value"][-8:], 16)
        return out

    def read(self, addr, length):
        r = self.ok({"cmd": "read_memory", "cpu": "ee", "address": addr, "length": length})
        return bytes.fromhex(r.get("hex", ""))


def classify(stage):
    c0 = struct.unpack_from("<I", stage, 0x10)[0]
    exp = c0 & 0x7F800000
    if exp in (0x3F000000, 0x3E000000, 0x3F800000):
        return "float"
    if c0 in (0x00000080, 0x00000040, 0x00000020) or (c0 & 0xFF000000) == 0:
        return "fixed"
    return "other"


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 15.0
    after = int(sys.argv[2]) if len(sys.argv) > 2 else 2_950_000_000
    d = Dbg()
    print(f"waiting for cycles >= {after} ...", flush=True)
    while int(d.status().get("cycles", 0)) < after:
        time.sleep(0.2)
    st = d.status()
    print(f"armed at cycles={st.get('cycles')} pc={st.get('pc')}", flush=True)
    d.ok({"cmd": "set_breakpoint", "cpu": "ee", "address": COPY_PC, "temporary": False})
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    hits = 0
    counts = {"float": 0, "fixed": 0, "other": 0}
    first = {}
    try:
        while time.time() - t0 < seconds:
            st = d.status()
            if not st.get("paused"):
                time.sleep(0.01)
                continue
            g = d.gprs()
            hits += 1
            stage = d.read(0x70001200, 0x20)
            fam = classify(stage)
            counts[fam] += 1
            if fam not in first:
                first[fam] = (round(time.time() - t0, 2), g.get("ra", 0), stage)
                w = struct.unpack("<8I", stage)
                print(f"FIRST {fam}: t={first[fam][0]} ra=0x{first[fam][1]:08X} "
                      f"stage={' '.join('%08X' % x for x in w)}", flush=True)
            elif (hits % 200) == 0:
                w = struct.unpack("<8I", stage)
                print(f"  hit{hits:5d} t={time.time()-t0:6.2f} fam={fam} ra=0x{g.get('ra',0):08X} "
                      f"stage={' '.join('%08X' % x for x in w[:6])}", flush=True)
            d.ok({"cmd": "resume", "cpu": "ee"})
            time.sleep(0.002)
    finally:
        try:
            d.ok({"cmd": "remove_breakpoint", "cpu": "ee", "address": COPY_PC})
        except Exception:
            pass
        try:
            d.ok({"cmd": "resume", "cpu": "ee"})
        except Exception:
            pass
        print(f"done: {hits} copies, counts={counts}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
