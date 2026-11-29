#!/usr/bin/env python3
"""Dump a request struct at a guest function entry (reference side).

Usage: python ref_struct.py <seconds> <pc> [len] [maxhits]
"""
import json
import socket
import sys
import time

HOST, PORT = "127.0.0.1", 21512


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
                raise RuntimeError("closed")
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
        return {r["name"]: int(r["value"][-8:], 16) for r in d.get("GPR", {}).get("regs", [])}

    def raw(self, addr, length):
        r = self.ok({"cmd": "read_memory", "cpu": "ee", "address": addr & 0x1FFFFFFF, "length": length})
        return bytes.fromhex(r.get("hex", ""))


def main():
    seconds = float(sys.argv[1])
    pc = int(sys.argv[2], 0)
    length = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x40
    maxhits = int(sys.argv[4]) if len(sys.argv) > 4 else 12
    d = Dbg()
    d.ok({"cmd": "set_breakpoint", "cpu": "ee", "address": pc, "temporary": False})
    print(f"bp 0x{pc:08X} len 0x{length:X} window {seconds}s", flush=True)
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    hits = 0
    try:
        while time.time() - t0 < seconds and hits < maxhits:
            st = d.ok({"cmd": "status", "cpu": "ee"}).get("data", {})
            if not st.get("paused"):
                time.sleep(0.04)
                continue
            g = d.gprs()
            a0 = g.get("a0", 0)
            hits += 1
            print(f"#{hits} t={time.time()-t0:.2f}s a0=0x{a0:08X} a1=0x{g.get('a1',0):08X} "
                  f"a2=0x{g.get('a2',0):08X} a3=0x{g.get('a3',0):08X} ra=0x{g.get('ra',0):08X}", flush=True)
            if 0x00100000 <= a0 < 0x02000000:
                data = d.raw(a0, length)
                for off in range(0, len(data), 16):
                    row = data[off:off + 16]
                    w = " ".join(f"{int.from_bytes(row[i:i + 4], 'little'):08X}" for i in range(0, 16, 4))
                    print(f"      +{off:03X} {w}", flush=True)
            d.ok({"cmd": "resume", "cpu": "ee"})
            time.sleep(0.01)
    finally:
        try:
            d.ok({"cmd": "remove_breakpoint", "cpu": "ee", "address": pc})
        except Exception:
            pass
        print(f"done: {hits} hits", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
