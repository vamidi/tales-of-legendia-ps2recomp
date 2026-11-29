#!/usr/bin/env python3
"""Reference-side SPR flush probe for Tales of Legendia.

Breakpoints on 0x0015C4E8 (the sprite engine's SPR_FROM CHCR write inside
FUN_0015c3b0), and on every hit dumps the GS context words in the scratchpad
that decide what the sprite draw binds and submits:

    0x7000125C  ring buffer MADR
    0x700012E0  texture descriptor handle   (ctx+0x12e0)
    0x700012E4  descriptor "current" word
    0x700012E8  descriptor sentinel (0xffff selects the direct-handle path)
    0x700012F0  packet tag pointer
    0x700012F4  packet REGS pointer
    0x700012F8  packet flags
    0x700012FC  PRIM word
    0x70001300  texture/clamp word 0
    0x70001304  texture/clamp word 1

plus, when the descriptor handle is a valid RDRAM pointer, the four words it
points at (that is what FUN_001593a0 reads when the sentinel path is taken).

Usage: python tools/ref_gsspr.py [seconds] [maxHits]
"""
import json
import socket
import sys
import time

HOST, PORT = "127.0.0.1", 21512
FLUSH_PC = 0x0015C4E8
SPR_WORDS = (0x125C, 0x12E0, 0x12E4, 0x12E8, 0x12F0, 0x12F4, 0x12F8, 0x12FC, 0x1300, 0x1304)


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

    def status(self):
        return self.ok({"cmd": "status", "cpu": "ee"}).get("data", {})

    def gprs(self):
        d = self.ok({"cmd": "read_registers", "cpu": "ee", "category": 0}).get("data", {})
        out = {}
        for r in d.get("GPR", {}).get("regs", []):
            out[r["name"]] = int(r["value"][-8:], 16)
        return out

    def u32(self, addr):
        r = self.ok({"cmd": "read_memory", "cpu": "ee", "address": addr, "length": 4})
        return int.from_bytes(bytes.fromhex(r.get("hex", "00000000")), "little")


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 30.0
    max_hits = int(sys.argv[2]) if len(sys.argv) > 2 else 400
    d = Dbg()
    d.ok({"cmd": "set_breakpoint", "cpu": "ee", "address": FLUSH_PC, "temporary": False})
    print(f"breakpoint 0x{FLUSH_PC:08X} armed, window {seconds}s, max {max_hits} hits", flush=True)
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    hits = 0
    try:
        while time.time() - t0 < seconds and hits < max_hits:
            st = d.status()
            if not st.get("paused"):
                time.sleep(0.05)
                continue
            g = d.gprs()
            pc = g.get("pc", 0)
            hits += 1
            words = {off: d.u32(0x70000000 + off) for off in SPR_WORDS}
            extra = ""
            handle = words[0x12E0]
            if 0x00100000 <= handle < 0x02000000:
                vals = [d.u32(handle + 4 * i) for i in range(4)]
                extra = " desc=[" + " ".join(f"{v:08X}" for v in vals) + "]"
            print(f"#{hits:4d} t={time.time() - t0:6.2f}s pc=0x{pc:08X} "
                  f"madr=0x{words[0x125C]:08X} prim=0x{words[0x12FC]:08X} "
                  f"h=0x{words[0x12E0]:08X} e4=0x{words[0x12E4]:08X} e8=0x{words[0x12E8]:08X} "
                  f"f0=0x{words[0x12F0]:08X} f4=0x{words[0x12F4]:08X} f8=0x{words[0x12F8]:08X} "
                  f"300=0x{words[0x1300]:08X} 304=0x{words[0x1304]:08X}{extra}", flush=True)
            d.ok({"cmd": "resume", "cpu": "ee"})
            time.sleep(0.02)
    finally:
        try:
            d.ok({"cmd": "remove_breakpoint", "cpu": "ee", "address": FLUSH_PC})
        except Exception:
            pass
        print(f"done: {hits} hits", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
