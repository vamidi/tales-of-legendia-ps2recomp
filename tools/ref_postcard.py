#!/usr/bin/env python3
"""Capture the emitted sprite GIF A+D records at a chosen guest time (reference side).

Break at 0x00160094 (after FUN_001593A0) and decode the A+D stream that
FUN_00160040 builds.  Logs TEX0/FRAME/BITBLT writes for the first post-card
scene so they can be compared with the port's [mcopy]/[texbind] lines.

Usage: ref_postcard.py <target_cycles> [maxhits] [outfile]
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

    def raw(self, addr, length):
        r = self.ok({"cmd": "read_memory", "cpu": "ee", "address": addr, "length": length})
        return bytes.fromhex(r.get("hex", ""))


def tex0(v):
    return (f" tbp0={v & 0x3FFF:5d} tbw={(v >> 14) & 0x3F:2d} psm={(v >> 20) & 0x3F:2d} "
            f"tw={(v >> 26) & 0xF:2d} th={(v >> 30) & 0xF:2d} tcc={(v >> 34) & 1} "
            f"cbp={(v >> 37) & 0x3FFF:5d} cpsm={(v >> 51) & 0xF} csa={(v >> 56) & 0x1F}")


def frame(v):
    return (f" fbp={v & 0x1FF:3d} fbw={(v >> 9) & 0x3F:2d} psm={(v >> 15) & 0x3F:2d}")


def main():
    target = int(sys.argv[1], 0) if len(sys.argv) > 1 else 6_200_000_000
    maxhits = int(sys.argv[2]) if len(sys.argv) > 2 else 250
    outpath = sys.argv[3] if len(sys.argv) > 3 else "logs/ref_postcard.txt"
    d = Dbg()
    last = None
    while True:
        st = d.status()
        if not st.get("alive"):
            raise SystemExit("reference not alive")
        cyc = int(st.get("cycles", 0))
        if cyc >= target:
            break
        if last != cyc // 200_000_000:
            last = cyc // 200_000_000
            print(f"waiting: cycles={cyc} ({cyc / 294912000.0:.2f}s) pc={st.get('pc')}", flush=True)
        time.sleep(0.05)

    out = open(outpath, "w", encoding="utf-8")
    out.write(f"start cycles={cyc} guest={cyc / 294912000.0:.3f}s\n")
    d.ok({"cmd": "set_breakpoint", "cpu": "ee", "address": BP, "temporary": False})
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    hits = 0
    try:
        while hits < maxhits and time.time() - t0 < 30.0:
            st = d.status()
            if not st.get("paused"):
                time.sleep(0.02)
                continue
            g = d.gprs()
            hits += 1
            a0, a1, v0, ra = g.get("a0", 0), g.get("a1", 0), g.get("v0", 0), g.get("ra", 0)
            cyc = int(st.get("cycles", 0))
            out.write(f"#{hits:4d} guest={cyc / 294912000.0:8.3f}s a0=0x{a0:08X} a1=0x{a1:08X} "
                      f"v0=0x{v0:08X} ra=0x{ra:08X}\n")
            n = v0 - a1 if a1 <= v0 <= a1 + 0x1000 else 0
            if 0 < n <= 0x1000:
                data = d.raw(a1, n)
                for off in range(0, n, 16):
                    value = int.from_bytes(data[off:off + 8], "little")
                    desc = int.from_bytes(data[off + 8:off + 16], "little")
                    if desc >> 8 != 0:
                        continue
                    reg = desc & 0xFF
                    if reg in (0x06, 0x07, 0x4C, 0x4D, 0x50, 0x51, 0x52, 0x53):
                        extra = ""
                        if reg in (0x06, 0x07):
                            extra = tex0(value)
                        elif reg in (0x4C, 0x4D):
                            extra = frame(value)
                        out.write(f"    +{off:04X} reg=0x{reg:02X} value=0x{value:016X}{extra}\n")
            out.flush()
            d.ok({"cmd": "resume", "cpu": "ee"})
            time.sleep(0.005)
    finally:
        try:
            d.ok({"cmd": "remove_breakpoint", "cpu": "ee", "address": BP})
        except Exception:
            pass
        out.write(f"done: {hits} hits\n")
        out.close()
        print(f"done: {hits} hits -> {outpath}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
