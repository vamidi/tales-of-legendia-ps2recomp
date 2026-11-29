#!/usr/bin/env python3
"""Reference side: who calls 0x151C80 (the entry whose stores the 5 s establish burst belongs to)?

Break at 0x00151C80, print $ra / $s0 / $a0 per hit. The port calls this four times in 240 s (rAs
0x164F1C, 0x1653BC, 0x1652E8 x2); the reference re-runs the burst every ~5 s, so its caller list names the
outermost function the port stops reaching.

Usage: python tools/ref_caller.py [seconds] [maxHits]
"""
import json
import socket
import sys
import time

HOST, PORT = "127.0.0.1", 21512
TARGET = 0x001652E8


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


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 40.0
    max_hits = int(sys.argv[2]) if len(sys.argv) > 2 else 40
    d = Dbg()
    d.ok({"cmd": "set_breakpoint", "cpu": "ee", "address": TARGET, "temporary": False})
    print(f"breakpoint armed at 0x{TARGET:08X}", flush=True)
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    n = 0
    try:
        while time.time() - t0 < seconds and n < max_hits:
            st = d.status()
            if not st.get("paused"):
                time.sleep(0.01)
                continue
            g = d.gprs()
            n += 1
            print(f"t={time.time()-t0:6.2f} ra=0x{g.get('ra',0):08X} s0=0x{g.get('s0',0):08X} "
                  f"a0=0x{g.get('a0',0):08X} sp=0x{g.get('sp',0):08X}", flush=True)
            d.ok({"cmd": "resume", "cpu": "ee"})
            time.sleep(0.005)
    finally:
        try:
            d.ok({"cmd": "remove_breakpoint", "cpu": "ee", "address": TARGET})
        except Exception:
            pass
        try:
            d.ok({"cmd": "resume", "cpu": "ee"})
        except Exception:
            pass
        print(f"done: {n} hits", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
