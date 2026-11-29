#!/usr/bin/env python3
"""Find who writes the sprite vertex staging slot and the vertex bank, in PCSX2.

Session 199 established, at the logo-card flush (`FUN_0015c2a0` epilogue 0x15C390):

    ctx+0x1200  staged vertex   FLOATS   u=1.0 v=1.0  rgba 0.502f  x=344.0 y=-177.0 z=64.0
    bank 0x0000 accumulated     FIXED    0x7538 = 1877.5, 0x7A68 = 1956.5, z = 0x3F8
    ring at MADR                == bank

so a float -> 12.4-fixed / float -> colour-byte conversion happens between the staging slot and
the bank. FUN_00156660 is only `*(ctx+0x1210) = *(a1)`, and FUN_0015C3B0 copies a1 verbatim, so the
conversion must be in whatever writes ctx+0x1220 (staging) or the bank.

This probe watches both ranges for writes and, on every hit, dumps:
    ctx+0x1200..0x1230   (staging vertex)
    ctx+0x0000..0x0030   (bank 0, first vertex)
    PC / RA / the 12 dwords being staged

Usage: python tools/ref_vertex_writer.py [seconds] [maxRecords]
"""
import json
import os
import socket
import struct
import sys
import time

HOST, PORT = "127.0.0.1", 21512
STAGE_LO, STAGE_HI = 0x70001220, 0x70001230
BANK_LO, BANK_HI = 0x70000020, 0x70000030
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


def words(buf, off, n):
    return struct.unpack_from("<%dI" % n, buf, off)


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 40.0
    max_records = int(sys.argv[2]) if len(sys.argv) > 2 else 60
    os.makedirs(OUT_DIR, exist_ok=True)
    out_path = os.path.join(OUT_DIR, "writers.jsonl")
    d = Dbg()
    d.ok({"cmd": "set_memcheck", "cpu": "ee", "address": STAGE_LO, "end": STAGE_HI,
          "type": "write", "action": "break"})
    d.ok({"cmd": "set_memcheck", "cpu": "ee", "address": BANK_LO, "end": BANK_HI,
          "type": "write", "action": "break"})
    print(f"watching writes 0x{STAGE_LO:X}-0x{STAGE_HI:X} and 0x{BANK_LO:X}-0x{BANK_HI:X} "
          f"for {seconds}s", flush=True)
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    hits = 0
    records = 0
    try:
        with open(out_path, "w", encoding="utf-8") as fh:
            while time.time() - t0 < seconds and records < max_records:
                st = d.status()
                if not st.get("paused"):
                    time.sleep(0.02)
                    continue
                g = d.gprs()
                hits += 1
                pc = g.get("pc", 0)
                # Only game code matters here. With -fastboot the first seconds are full of kernel
                # (0x8000xxxx) stores that hit the same scratchpad range and would exhaust any cap.
                in_game = 0x00100000 <= pc < 0x00800000
                stage = d.read(0x70001200, 0x30)
                bank = d.read(0x70000000, 0x30)
                staging = words(stage, 0, 12)
                bankv = words(bank, 0, 12)
                interesting = in_game and ((records < 24) or (hits % 25 == 0))
                if interesting:
                    records += 1
                    rec = {
                        "record": records, "hit": hits, "t": round(time.time() - t0, 2),
                        "pc": pc, "ra": g.get("ra", 0), "sp": g.get("sp", 0),
                        "a0": g.get("a0", 0), "a1": g.get("a1", 0), "a2": g.get("a2", 0),
                        "a3": g.get("a3", 0),
                        "staging": staging, "bank0": bankv,
                        "staging_f": list(struct.unpack_from("<4f", stage, 0x20)),
                        "bank0_xyz": bankv[8:11],
                    }
                    fh.write(json.dumps(rec) + "\n")
                    fh.flush()
                    print(f"#{records:3d} hit{hits:5d} t={rec['t']:6.2f} pc=0x{pc:08X} "
                          f"ra=0x{rec['ra']:08X} a1=0x{rec['a1']:08X} | "
                          f"stage.xyz={rec['staging_f'][:3]} | bank.xyz="
                          f"{['%08X' % v for v in bankv[8:11]]}", flush=True)
                d.ok({"cmd": "resume", "cpu": "ee"})
                time.sleep(0.01)
    finally:
        for lo, hi in ((STAGE_LO, STAGE_HI), (BANK_LO, BANK_HI)):
            try:
                d.ok({"cmd": "remove_memcheck", "cpu": "ee", "address": lo, "end": hi})
            except Exception:
                pass
        try:
            d.ok({"cmd": "resume", "cpu": "ee"})
        except Exception:
            pass
        print(f"done: {records} records from {hits} hits -> {out_path}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
