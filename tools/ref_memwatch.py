#!/usr/bin/env python3
"""Reference memcheck probe: catch a write inside an address range.

Usage: python ref_memwatch.py <seconds> <start> <end> [read|write|readwrite]
Prints the writer PC, registers and a small disassembly when it fires.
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
        return {r["name"]: int(r["value"][-8:], 16) for r in d.get("GPR", {}).get("regs", [])}


def main():
    seconds = float(sys.argv[1])
    start = int(sys.argv[2], 0)
    end = int(sys.argv[3], 0)
    kind = sys.argv[4] if len(sys.argv) > 4 else "write"
    d = Dbg()
    d.ok({"cmd": "set_memcheck", "cpu": "ee", "address": start, "end": end, "type": kind})
    print(f"memcheck {kind} 0x{start:08X}..0x{end:08X} for {seconds}s", flush=True)
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    hits = 0
    try:
        while time.time() - t0 < seconds:
            st = d.ok({"cmd": "status", "cpu": "ee"}).get("data", {})
            if not st.get("paused"):
                time.sleep(0.05)
                continue
            g = d.gprs()
            hits += 1
            print(f"HIT #{hits} t={time.time()-t0:.2f}s pc=0x{g.get('pc',0):08X} "
                  f"ra=0x{g.get('ra',0):08X} a0=0x{g.get('a0',0):08X} a1=0x{g.get('a1',0):08X} "
                  f"a2=0x{g.get('a2',0):08X} a3=0x{g.get('a3',0):08X} sp=0x{g.get('sp',0):08X}", flush=True)
            try:
                dis = d.ok({"cmd": "disassemble", "cpu": "ee", "address": g.get("pc", 0) - 16, "count": 6})
                print(json.dumps(dis.get("data", {}), indent=1)[:1500], flush=True)
            except Exception as exc:
                print("disasm failed:", exc, flush=True)
            if hits >= 3:
                break
            d.ok({"cmd": "resume", "cpu": "ee"})
            time.sleep(0.02)
    finally:
        try:
            d.ok({"cmd": "remove_memcheck", "cpu": "ee", "address": start, "end": end})
        except Exception:
            pass
        print(f"done: {hits} hits", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
