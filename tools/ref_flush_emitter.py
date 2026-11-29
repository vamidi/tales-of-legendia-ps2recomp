#!/usr/bin/env python3
"""Attribute every sprite flush to the emitter that produced it, in PCSX2.

Breakpoint on 0x0015C390 (the epilogue of FUN_0015c2a0, after the SPR_FROM transfer, where
s1 = MADR, s0 = QWC, s3 = bank are still live). At that stop the call stack still holds the
emitter's return address, because neither frame has been unwound yet:

    sp0 = sp                          (FUN_0015c2a0, frame 0x60, ra saved at sp0+0x50)
    flush caller ra   = u32(sp0 + 0x50)   -> 0x1603A4 (inside FUN_00160390)
    sp1 = sp0 + 0x60                      (FUN_00160390, frame 0x20, ra saved at sp1+0x10)
    emitter ra        = u32(sp0 + 0x70)   -> 0x23Axxx / 0x1C9xxx / 0x23Bxxx ...

and the bank at s3 shows which vertex format the batch uses:
    float family  : colour dwords 0x3Fxxxxxx   (normalised floats, from FUN_0023A780 / FUN_0023B800)
    fixed family  : colour dwords 0x00000080   (GS-native bytes / 12.4, from FUN_001c8f50 / 0x1c9410)

Usage: python tools/ref_flush_emitter.py [seconds] [maxRecords]
"""
import json
import os
import socket
import struct
import sys
import time

HOST, PORT = "127.0.0.1", 21512
FLUSH_EPILOGUE = 0x0015C390
OUT_DIR = os.path.join("logs", "ref199")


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

    def u32(self, addr):
        return struct.unpack("<I", self.read(addr, 4))[0]


def classify(bank):
    """float family if the first vertex's colour dwords look like small floats."""
    c0 = struct.unpack_from("<I", bank, 0x10)[0]
    return "float" if (c0 & 0x7F800000) == 0x3F000000 or (c0 & 0x7F800000) == 0x3E000000 else "fixed"


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 45.0
    max_records = int(sys.argv[2]) if len(sys.argv) > 2 else 400
    os.makedirs(OUT_DIR, exist_ok=True)
    out_path = os.path.join(OUT_DIR, "flushes.jsonl")
    d = Dbg()
    d.ok({"cmd": "set_breakpoint", "cpu": "ee", "address": FLUSH_EPILOGUE, "temporary": False})
    print(f"flush breakpoint 0x{FLUSH_EPILOGUE:08X} armed for {seconds}s", flush=True)
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    hits = 0
    records = 0
    last_key = None
    try:
        with open(out_path, "w", encoding="utf-8") as fh:
            while time.time() - t0 < seconds and records < max_records:
                st = d.status()
                if not st.get("paused"):
                    time.sleep(0.02)
                    continue
                g = d.gprs()
                hits += 1
                sp = g.get("sp", 0)
                madr = g.get("s1", 0) & 0x0FFFFFFF
                qwc = g.get("s0", 0)
                bank_ptr = g.get("s3", 0)
                flush_ra = d.u32(sp + 0x50) if sp + 0x54 < 0x02000000 else 0
                emitter_ra = d.u32(sp + 0x70) if sp + 0x74 < 0x02000000 else 0
                bank_addr = 0x70000000 + (bank_ptr & 0x3FFF)
                bank = d.read(bank_addr, 0x30)
                fam = classify(bank)
                ctx = d.read(0x70001250, 0x10)
                idx, count, count2, madr_ctx = struct.unpack("<4I", ctx)
                key = (emitter_ra, fam, qwc)
                if key != last_key or (hits % 20) == 0:
                    last_key = key
                    records += 1
                    words = struct.unpack("<12I", bank)
                    rec = {
                        "record": records, "hit": hits,
                        "t": round(time.time() - t0, 2),
                        "emitter_ra": emitter_ra, "flush_ra": flush_ra,
                        "family": fam, "qwc": qwc, "madr": madr,
                        "bank_ptr": bank_ptr & 0x3FFF,
                        "bank_index": idx, "bank_count": count,
                        "bank0": words,
                    }
                    fh.write(json.dumps(rec) + "\n")
                    fh.flush()
                    print(f"#{records:3d} hit{hits:5d} t={rec['t']:6.2f} emitter=0x{emitter_ra:08X} "
                          f"fam={fam:5s} qwc={qwc:3d} madr=0x{madr:08X} idx={idx} n={count} | "
                          f"bank0={' '.join('%08X' % w for w in words[:8])}", flush=True)
                d.ok({"cmd": "resume", "cpu": "ee"})
                time.sleep(0.005)
    finally:
        try:
            d.ok({"cmd": "remove_breakpoint", "cpu": "ee", "address": FLUSH_EPILOGUE})
        except Exception:
            pass
        try:
            d.ok({"cmd": "resume", "cpu": "ee"})
        except Exception:
            pass
        print(f"done: {records} records from {hits} flushes -> {out_path}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
