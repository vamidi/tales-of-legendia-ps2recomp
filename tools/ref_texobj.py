#!/usr/bin/env python3
"""Dump the card's texture objects in the reference at the binder call.

Break at 0x001593A0; on the first hit whose descriptor pointer is non-zero and
inside RDRAM, dump the descriptor and the objects it points at.  Read-only.

Usage: python ref_texobj.py <seconds> [target_desc_hex]
"""
import json
import socket
import sys
import time

HOST, PORT = "127.0.0.1", 21512
BP = 0x001593A0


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

    def raw(self, addr, length):
        r = self.ok({"cmd": "read_memory", "cpu": "ee", "address": addr & 0x1FFFFFFF, "length": length})
        return bytes.fromhex(r.get("hex", ""))

    def u32(self, addr):
        return int.from_bytes(self.raw(addr, 4), "little")


def dump(d, addr, n, title):
    data = d.raw(addr, n)
    print(f"  --- {title} @0x{addr:08X} ({len(data)} bytes)", flush=True)
    for off in range(0, len(data), 16):
        row = data[off:off + 16]
        w = " ".join(f"{int.from_bytes(row[i:i + 4], 'little'):08X}" for i in range(0, 16, 4))
        print(f"      +{off:04X} {w}", flush=True)


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 20.0
    target = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0
    d = Dbg()
    d.ok({"cmd": "set_breakpoint", "cpu": "ee", "address": BP, "temporary": False})
    print(f"bp 0x{BP:08X} window {seconds}s target={target:#x}", flush=True)
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    hits = dumps = 0
    try:
        while time.time() - t0 < seconds:
            st = d.ok({"cmd": "status", "cpu": "ee"}).get("data", {})
            if not st.get("paused"):
                time.sleep(0.04)
                continue
            g = d.gprs()
            hits += 1
            a0 = g.get("a0", 0)
            ptr = d.u32(a0) if 0x00100000 <= a0 < 0x02000000 or 0x70000000 <= a0 < 0x70004000 else 0
            print(f"#{hits:3d} t={time.time()-t0:6.2f}s a0=0x{a0:08X} ptr=0x{ptr:08X}", flush=True)
            if ptr and (target == 0 or ptr == target):
                dumps += 1
                dump(d, a0, 0x10, "desc")
                dump(d, ptr, 0x100, "object0")
                p1 = d.u32(a0 + 4)
                if p1:
                    dump(d, p1, 0x100, "object_prev")
                for k in range(3):
                    p = d.u32(ptr + k * 4)
                    if 0x00100000 <= p < 0x02000000:
                        dump(d, p, 0x100, f"ptr{k}_obj")
                if dumps >= 1:
                    break
            d.ok({"cmd": "resume", "cpu": "ee"})
            time.sleep(0.01)
    finally:
        try:
            d.ok({"cmd": "remove_breakpoint", "cpu": "ee", "address": BP})
        except Exception:
            pass
        print(f"done: {hits} hits, {dumps} dumps", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
