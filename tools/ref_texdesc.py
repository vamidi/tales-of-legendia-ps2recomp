#!/usr/bin/env python3
"""Reference-side dump of the texture-descriptor binder (FUN_001593A0).

Break at 0x001593A0, print the request struct (a0) and the three descriptor
words the sentinel branch reads, then step over the call and dump the emitted
records at a1.  Resumes automatically.  Read-only.

Usage: python ref_texdesc.py <seconds>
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
        out = {}
        for r in d.get("GPR", {}).get("regs", []):
            out[r["name"]] = int(r["value"][-8:], 16)
        return out

    def raw(self, addr, length):
        r = self.ok({"cmd": "read_memory", "cpu": "ee", "address": addr, "length": length})
        return bytes.fromhex(r.get("hex", ""))

    def u32(self, addr):
        return int.from_bytes(self.raw(addr, 4), "little")

    def u16(self, addr):
        return int.from_bytes(self.raw(addr, 2), "little")


def hexdump(data, base):
    out = []
    for off in range(0, len(data), 16):
        row = data[off:off + 16]
        words = " ".join(f"{int.from_bytes(row[w:w + 4], 'little'):08X}" for w in range(0, len(row) - 3, 4))
        out.append(f"      +{off:04X} {row.hex(' '):<47} {words}")
    return out


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 30.0
    d = Dbg()
    bp = 0x001593A0
    d.ok({"cmd": "set_breakpoint", "cpu": "ee", "address": bp, "temporary": False})
    print(f"bp 0x{bp:08X}, window {seconds}s", flush=True)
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
            pc = g.get("pc", 0)
            a0, a1 = g.get("a0", 0), g.get("a1", 0)
            hits += 1
            print(f"#{hits:4d} t={time.time()-t0:7.2f}s pc=0x{pc:08X} a0=0x{a0:08X} a1=0x{a1:08X} "
                  f"v0=0x{g.get('v0',0):08X} ra=0x{g.get('ra',0):08X}", flush=True)
            if 0x00100000 <= a0 < 0x02000000 or 0x70000000 <= a0 < 0x70004000:
                p0, p1 = d.u32(a0), d.u32(a0 + 4)
                idx, fld = d.u16(a0 + 8), d.u16(a0 + 0xA)
                tail = d.raw(a0 + 0xC, 4).hex()
                print(f"      desc*={p0:08X} prev={p1:08X} idx=0x{idx:04X} fld=0x{fld:04X} tail={tail}", flush=True)
                for name, ptr in (("ptr0", p0), ("ptr1", p1)):
                    if 0x00100000 <= ptr < 0x02000000:
                        w = [d.u32(ptr + o) for o in (0, 4, 8)]
                        print(f"      {name}=0x{ptr:08X} -> {w[0]:08X} {w[1]:08X} {w[2]:08X}", flush=True)
                        for wv in w:
                            print(f"        {wv:08X} tbp0={wv & 0x3FFF:5d} tbw={(wv >> 14) & 0x3F:2d} "
                                  f"psm={(wv >> 20) & 0x3F:2d} tw={(wv >> 26) & 0xF:2d} th={(wv >> 30) & 0xF:2d}"
                                  f" | cbp={(wv >> 5) & 0x3FFF:5d}", flush=True)
            if 0x00100000 <= a1 < 0x02000000 or 0x20000000 <= a1 < 0x22000000:
                print("      before:", flush=True)
                for line in hexdump(d.raw(a1, 0x40), a1):
                    print(line, flush=True)
            d.ok({"cmd": "step_over", "cpu": "ee"})
            g2 = d.gprs()
            v0 = g2.get("v0", 0)
            print(f"      after: v0=0x{v0:08X} pc=0x{g2.get('pc',0):08X}", flush=True)
            if 0x00100000 <= a1 < 0x02000000 or 0x20000000 <= a1 < 0x22000000:
                n = min(max(v0 - a1, 0x10), 0xC0) if v0 > a1 else 0xC0
                for line in hexdump(d.raw(a1, n), a1):
                    print(line, flush=True)
            d.ok({"cmd": "resume", "cpu": "ee"})
            time.sleep(0.02)
    finally:
        try:
            d.ok({"cmd": "remove_breakpoint", "cpu": "ee", "address": bp})
        except Exception:
            pass
        print(f"done: {hits} hits", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
