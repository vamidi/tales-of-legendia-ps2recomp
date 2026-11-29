#!/usr/bin/env python3
"""Capture the sprite payload producer in PCSX2.

FUN_0015c2a0 (0x15C2A0..0x15C3B0) is the sprite engine's flush:

    s4 = ctx (0x70000000, the GS context lives in the scratchpad)
    s2 = ctx->+0x1254            vertex count in the current bank
    s0 = s2 * 3                  QWC in qwords  (= count * 48 bytes)
    s1 = ctx->+0x125C            MADR: the ring buffer position BEFORE the advance
    s3 = ctx + ctx->+0x1250*0x900  the vertex bank in the scratchpad
    call *(ctx+0x1248)(bankIndex)                  packet begin
    call *(ctx+0x124C)(s3, s3+count*48, ctx+0x1230) packet body
    ctx->+0x125C = s1 + s0*16    ring advances
    wait CHCR.100 clear
    SPR_FROM: SADR = s3 & 0x0FFFFFFF, MADR = s1 & 0x0FFFFFFF, QWC = s0, CHCR = 0x100

0x15C390 is the epilogue, reached only AFTER the transfer completed, and s1/s0/s3
are still live there. So a breakpoint on it captures the post-DMA ring contents
together with the scratchpad source in one stop.

Writes per hit:
  logs/ref199/h<NNN>_spr.bin    scratchpad 0x70000000..0x70001400 (5 KB)
  logs/ref199/h<NNN>_ring.bin   RDRAM at MADR (0x200 bytes)
and one JSON line per hit in logs/ref199/hits.jsonl plus a stdout summary.

Usage: python tools/ref_spr_payload.py [seconds] [maxHits]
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
SPR_BYTES = 0x1400
RING_BYTES = 0x200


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


def u32(buf, off):
    return struct.unpack_from("<I", buf, off)[0]


def u64(buf, off):
    return struct.unpack_from("<Q", buf, off)[0]


def as_floats(buf, off, count):
    return [round(v, 4) for v in struct.unpack_from("<%df" % count, buf, off)]


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 40.0
    max_hits = int(sys.argv[2]) if len(sys.argv) > 2 else 120
    os.makedirs(OUT_DIR, exist_ok=True)
    hits_path = os.path.join(OUT_DIR, "hits.jsonl")
    d = Dbg()
    d.ok({"cmd": "set_breakpoint", "cpu": "ee", "address": FLUSH_EPILOGUE, "temporary": False})
    print(f"breakpoint 0x{FLUSH_EPILOGUE:08X} armed, window {seconds}s, max {max_hits} recorded hits", flush=True)
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    hits = 0
    recorded = 0
    seen = set()
    try:
        with open(hits_path, "w", encoding="utf-8") as hits_file:
            while time.time() - t0 < seconds and recorded < max_hits:
                st = d.status()
                if not st.get("paused"):
                    time.sleep(0.02)
                    continue
                g = d.gprs()
                hits += 1
                s1 = g.get("s1", 0)          # MADR (ring position before the advance)
                s0 = g.get("s0", 0)          # QWC in qwords
                s3 = g.get("s3", 0)          # scratchpad bank pointer
                madr = s1 & 0x0FFFFFFF
                scratch = d.read(0x70000000, SPR_BYTES)
                # Sample: every new (qwc,bank,prim,madr) shape is always captured - that is what names a
                # phase change - plus a periodic slice of the common class so the timeline is covered.
                prim_now = u32(scratch, 0x12FC)
                shape = (s0, s3 & 0x3FFF, prim_now, madr)
                interesting = shape not in seen
                if interesting:
                    seen.add(shape)
                if interesting or (hits % 40) == 0:
                    recorded += 1
                    ring = d.read(madr, RING_BYTES)
                    with open(os.path.join(OUT_DIR, f"h{recorded:03d}_spr.bin"), "wb") as f:
                        f.write(scratch)
                    with open(os.path.join(OUT_DIR, f"h{recorded:03d}_ring.bin"), "wb") as f:
                        f.write(ring)
                    ctx = {off: u32(scratch, off) for off in
                           (0x1230, 0x1234, 0x1248, 0x124C, 0x1250, 0x1254, 0x1258, 0x125C,
                            0x12E0, 0x12E4, 0x12E8, 0x12F0, 0x12F4, 0x12F8, 0x12FC, 0x1300, 0x1304)}
                    bank_off = s3 & 0x3FFF
                    v0 = [u64(scratch, bank_off + q * 8) for q in range(6)]
                    v1 = [u64(scratch, bank_off + 0x30 + q * 8) for q in range(6)]
                    ring0 = [u64(ring, q * 8) for q in range(6)]
                    rec = {
                        "record": recorded,
                        "hit": hits,
                        "t": round(time.time() - t0, 2),
                        "pc": g.get("pc", 0),
                        "ra": g.get("ra", 0),
                        "s0_qwc": s0,
                        "s1_madr": madr,
                        "s3_bank": s3,
                        "ctx": ctx,
                        "spr_v0": v0,
                        "spr_v1": v1,
                        "ring_q": ring0,
                        "spr_v0_f": as_floats(scratch, bank_off, 6),
                        "spr_v1_f": as_floats(scratch, bank_off + 0x30, 6),
                    }
                    hits_file.write(json.dumps(rec) + "\n")
                    hits_file.flush()
                    print(f"#{recorded:3d} (hit {hits:4d}) t={rec['t']:6.2f}s madr=0x{madr:08X} qwc={s0:3d} "
                          f"bank=0x{s3 & 0x3FFF:04X} n={ctx[0x1254]} prim=0x{ctx[0x12FC]:08X} "
                          f"ring0={ring0[0]:016X} ring1={ring0[1]:016X} sprf={rec['spr_v0_f']}", flush=True)
                d.ok({"cmd": "resume", "cpu": "ee"})
                time.sleep(0.01)
    finally:
        try:
            d.ok({"cmd": "remove_breakpoint", "cpu": "ee", "address": FLUSH_EPILOGUE})
        except Exception:
            pass
        try:
            d.ok({"cmd": "resume", "cpu": "ee"})
        except Exception:
            pass
        print(f"done: {recorded} records from {hits} hits -> {hits_path}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
