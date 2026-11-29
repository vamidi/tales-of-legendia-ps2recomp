#!/usr/bin/env python3
"""Who writes VU0 data memory (0x11004000) in PCSX2?

The dense build now executes the sprite VU0 transform at 0x15CCB0, but its inputs (vf1..vf11, loaded by
0x15CB70 with `vlqi`) come from VU0 data memory, which is all zeros in the port. PCSX2 holds real data
there, so something uploads it. This probe watches 0x11004000..0x11004040 for writes and records the
writer PC, the caller, and the destination contents.

Usage: python tools/ref_vu0mem_writer.py [seconds] [maxRecords]
"""
import json
import socket
import struct
import sys
import time

HOST, PORT = "127.0.0.1", 21512
LO, HI = 0x11004000, 0x11004040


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


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 45.0
    max_records = int(sys.argv[2]) if len(sys.argv) > 2 else 60
    after = int(sys.argv[3]) if len(sys.argv) > 3 else 0
    d = Dbg()
    if after > 0:
        print(f"waiting for cycles >= {after} ...", flush=True)
        while int(d.status().get("cycles", 0)) < after:
            time.sleep(0.2)
    d.ok({"cmd": "set_memcheck", "cpu": "ee", "address": LO, "end": HI, "type": "write",
          "action": "break"})
    print(f"watching writes 0x{LO:08X}-0x{HI:08X} for {seconds}s", flush=True)
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    hits = 0
    records = 0
    seen = set()
    # 0x8000E118 is the EE kernel's VU0 memory clear loop (a0=0x11000000, zeros). It runs constantly and
    # is not the producer we are looking for, so only its first hit is reported.
    KERNEL_CLEAR = 0x8000E118
    clear_hits = 0
    try:
        while time.time() - t0 < seconds and records < max_records:
            st = d.status()
            if not st.get("paused"):
                time.sleep(0.02)
                continue
            g = d.gprs()
            hits += 1
            pc = g.get("pc", 0)
            ra = g.get("ra", 0)
            if pc == KERNEL_CLEAR:
                clear_hits += 1
                if clear_hits == 1:
                    print(f"(kernel VU0 clear loop seen at pc=0x{pc:08X}; further hits suppressed)",
                          flush=True)
                d.ok({"cmd": "resume", "cpu": "ee"})
                time.sleep(0.002)
                continue
            key = (pc, g.get("a0", 0) & 0xFFFFF000)
            word = d.read(LO, 16)
            if key not in seen or (hits % 20) == 0:
                seen.add(key)
                records += 1
                vals = struct.unpack("<4I", word)
                print(f"#{records:3d} hit{hits:5d} t={time.time()-t0:6.2f} pc=0x{pc:08X} "
                      f"ra=0x{ra:08X} a0=0x{g.get('a0',0):08X} a1=0x{g.get('a1',0):08X} "
                      f"a2=0x{g.get('a2',0):08X} a3=0x{g.get('a3',0):08X} | "
                      f"[0x11004000]={' '.join('%08X' % v for v in vals)}", flush=True)
            d.ok({"cmd": "resume", "cpu": "ee"})
            time.sleep(0.002)
    finally:
        try:
            d.ok({"cmd": "remove_memcheck", "cpu": "ee", "address": LO, "end": HI})
        except Exception:
            pass
        try:
            d.ok({"cmd": "resume", "cpu": "ee"})
        except Exception:
            pass
        print(f"done: {records} records from {hits} hits ({clear_hits} were the kernel VU0 clear)",
              flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
