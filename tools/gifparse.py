#!/usr/bin/env python3
"""Decode the GIF packet stream inside a PCSX2 GS dump.

The dump's records carry the raw bytes the EE/VIF sent to the GIF, so decoding
them gives the exact TEX0/TEX1/CLUT/FRAME/PRIM and image transfers of the frame
without needing the VRAM snapshot.

Usage:
  python tools/gifparse.py <dump> [options]
    --path N          only this path index (default: the one that parses)
    --writes          A+D register writes (TEX0, CLUT, FRAME, PRIM, ...)
    --images          host->local image transfers (TRXPOS/TRXREG/BITBLTBUF + payload)
    --tags            one line per GIF tag
    --stats           counts per packet kind (default if no other option)
    --limit N         stop after N printed lines (default 200)
    --filter REG      only writes containing a register name (e.g. TEX0)

Register decode follows the GS register map (see resources db-registers.md).
"""
import struct
import sys

import gsdump

# GIF A+D register indices we care about
REGS = {
    0x00: "PRIM", 0x01: "RGBAQ", 0x02: "ST", 0x03: "UV", 0x04: "XYZF2", 0x05: "XYZ2",
    0x06: "TEX0_1", 0x07: "TEX1_1", 0x08: "CLUT_1", 0x09: "SCANMSK",
    0x0E: "FOG", 0x0F: "NOP",
    0x14: "TEXA", 0x15: "FOGCOL", 0x17: "TEXFLUSH",
    0x18: "SCISSOR_1", 0x19: "ALPHA_1", 0x1A: "DIMX", 0x1B: "DTHE", 0x1C: "COLCLAMP",
    0x1D: "PABE", 0x1F: "TEX0_2", 0x20: "TEX1_2", 0x21: "CLUT_2",
    0x40: "XYOFFSET_1", 0x41: "XYOFFSET_2",
    0x42: "PRMODECONT", 0x43: "PRMODE", 0x44: "TEXCLUT",
    0x4C: "FRAME_1", 0x4D: "FRAME_2", 0x4E: "ZBUF_1", 0x4F: "ZBUF_2",
    0x50: "BITBLTBUF", 0x51: "TRXPOS", 0x52: "TRXREG", 0x53: "TRXDIR",
    0x54: "HWREG", 0x60: "SIGNAL", 0x61: "FINISH", 0x62: "LABEL",
}

FLG = {0: "PACKED", 1: "REGLIST", 2: "IMAGE", 3: "DISABLE"}


def tex0(v, name):
    return (f"{name} tbp0={v & 0x3FFF} tbw={(v >> 14) & 0x3F} psm={(v >> 20) & 0x3F} "
            f"tw={(v >> 26) & 0xF} th={(v >> 30) & 0xF} tcc={(v >> 34) & 1} tfx={(v >> 35) & 3} "
            f"cbp={(v >> 37) & 0x3FFF} cpsm={(v >> 51) & 0xF} csm={(v >> 55) & 1} csa={(v >> 56) & 0x1F} "
            f"cld={(v >> 61) & 7}")


def frame(v, name):
    return (f"{name} fbp={(v >> 0) & 0x1FF} fbw={(v >> 9) & 0x3F} psm={(v >> 15) & 0x3F} "
            f"fbmsk=0x{(v >> 32) & 0xFFFFFFFF:08X}")


def bitbltbuf(v):
    return (f"BITBLTBUF sbp={(v >> 0) & 0x3FFF} sbw={(v >> 16) & 0x3F} spsm={(v >> 24) & 0x3F} "
            f"dbp={(v >> 32) & 0x3FFF} dbw={(v >> 48) & 0x3F} dpsm={(v >> 56) & 0x3F}")


def trxpos(v):
    return (f"TRXPOS ssax={(v >> 0) & 0x7FF} ssay={(v >> 11) & 0x7FF} "
            f"dsax={(v >> 32) & 0x7FF} dsay={(v >> 43) & 0x7FF} dir={(v >> 59) & 3}")


def trxreg(v):
    return f"TRXREG rrw={v & 0xFFF} rrh={(v >> 32) & 0xFFF}"


def iter_packets(payload, path):
    """Yield ('tag', tagdict) / ('reg', loop, regidx, value) / ('image', bytes)."""
    off = 0
    n = len(payload)
    while off + 16 <= n:
        t = int.from_bytes(payload[off:off + 16], "little")
        nloop = t & 0x7FFF
        eop = (t >> 15) & 1
        pre = (t >> 46) & 1
        prim = (t >> 47) & 0x7FF
        flg = (t >> 58) & 3
        nreg = (t >> 60) & 0xF
        regs = t >> 64
        off += 16
        tag = dict(nloop=nloop, eop=eop, pre=pre, prim=prim, flg=flg, nreg=nreg, regs=regs, at=off - 16)
        yield ("tag", tag)
        if flg == 0:  # PACKED
            desc = [(regs >> (4 * i)) & 0xF for i in range(nreg)]
            for loop in range(nloop):
                for i, r in enumerate(desc):
                    if off + 4 > n:
                        return
                    val = int.from_bytes(payload[off:off + 4], "little")
                    off += 4
                    yield ("reg", loop, r, val)
        elif flg == 1:  # REGLIST
            order = [i for i in range(16) if (regs >> i) & 1]
            for loop in range(nloop):
                for r in order:
                    if off + 16 > n:
                        return
                    val = int.from_bytes(payload[off:off + 16], "little")
                    off += 16
                    yield ("reg", loop, r, val)
        elif flg == 2:  # IMAGE
            for loop in range(nloop):
                if off + 0x50 > n:
                    return
                yield ("image", payload[off:off + 0x50])
                off += 0x50
        else:
            return
        if flg != 2 and eop and nloop == 0:
            break


def autosync(payload, max_off=0x200):
    """Find the offset at which a long, self-consistent GIF packet run starts."""
    best = (0, 0)
    for start in range(0, max_off):
        off = start
        tags = 0
        regs = 0
        while off + 16 <= len(payload) and tags < 4000:
            t = int.from_bytes(payload[off:off + 16], "little")
            nloop = t & 0x7FFF
            flg = (t >> 58) & 3
            nreg = (t >> 60) & 0xF
            if flg == 3 or nloop > 2048 or (flg != 0 and nreg == 0):
                break
            off += 16
            if flg == 0:
                if nreg == 0:
                    break
                need = nloop * nreg * 4
            elif flg == 1:
                need = nloop * bin((t >> 64) & 0xFFFF).count("1") * 16
            else:
                need = nloop * 0x50
            if off + need > len(payload):
                break
            off += need
            tags += 1
            regs += nloop
        if tags > best[0]:
            best = (tags, start, regs)
    return best


def scan_ad(payload, stride=16):
    """Yield (value, regid) for the A+D stream this engine emits.

    The game's sprite engine writes GIF A+D packets: each 128-bit entry is
    {u64 value, u64 descriptor} and the descriptor's low 8 bits are the GS
    register id (the rest is zero). Tag quads fail the descriptor test, so a
    plain 16-byte stride recovers the register writes in order without having
    to model the tag's NREG/NLOOP packing (which PCSX2 does not use here).
    """
    for off in range(0, len(payload) - 15, stride):
        value = int.from_bytes(payload[off:off + 8], "little")
        desc = int.from_bytes(payload[off + 8:off + 16], "little")
        if desc >> 8 != 0:
            continue
        yield off, value, desc & 0xFF


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__)
        return 1
    path_arg = None
    if "--path" in args:
        path_arg = int(args[args.index("--path") + 1])
    limit = int(args[args.index("--limit") + 1]) if "--limit" in args else 200
    want_writes = "--writes" in args or "--tags" in args or "--filter" in args
    want_images = "--images" in args or "--tags" in args
    want_tags = "--tags" in args
    filt = args[args.index("--filter") + 1] if "--filter" in args else None
    dump = gsdump.Dump(args[0])

    # collect payloads per path
    d = dump.data
    off = dump.records_off
    paths = {}
    reads = 0
    while off < len(d):
        kind = d[off]
        if kind == 0:
            idx = d[off + 1]
            (size,) = struct.unpack_from("<I", d, off + 2)
            paths.setdefault(idx, bytearray()).extend(d[off + 6:off + 6 + size])
            off += 6 + size
        elif kind == 2:
            (size,) = struct.unpack_from("<I", d, off + 1)
            reads += size
            off += 5
        elif kind == 3:
            off += 1 + gsdump.SIZEOF_PRIVREGSET
            if d[off] == 1:
                off += 2
        elif kind == 1:
            off += 2
        else:
            print(f"unknown record {kind} at 0x{off:X}")
            break
    if "--ad" in args:
        only = args[args.index("--ad") + 1].split(",") if args.index("--ad") + 1 < len(args) else None
        lim = limit
        shown = 0
        for idx, payload in paths.items():
            print(f"== path {idx} A+D stream ({len(payload)} bytes)")
            for off, value, reg in scan_ad(bytes(payload)):
                name = REGS.get(reg, f"reg0x{reg:02X}")
                if only and not any(o in name for o in only):
                    continue
                if name.startswith("TEX0"):
                    s = tex0(value, name)
                elif name.startswith("FRAME"):
                    s = frame(value, name)
                elif name == "BITBLTBUF":
                    s = bitbltbuf(value)
                elif name == "TRXPOS":
                    s = trxpos(value)
                elif name == "TRXREG":
                    s = trxreg(value)
                elif name == "TRXDIR":
                    s = f"TRXDIR xdir={value & 3}"
                elif name.startswith("CLUT"):
                    s = (f"{name} cbp={(value >> 0) & 0x3FFF} cpsm={(value >> 15) & 0xF} "
                         f"csm={(value >> 19) & 1} csa={(value >> 20) & 0x1F} cld={(value >> 30) & 7}")
                else:
                    s = f"{name} 0x{value:016X}"
                print(f"  @+0x{off:06X} raw={value:016X} {s}")
                shown += 1
                if shown >= lim:
                    return 0
        return 0

    print(f"paths: {[(k, len(v)) for k, v in paths.items()]} readfifo={reads}")

    if "--autosync" in args:
        for k, v in paths.items():
            print(f"autosync path {k}: {autosync(bytes(v))} (tags, start, loops)")
        return 0

    cands = [path_arg] if path_arg is not None else [k for k, v in paths.items() if len(v) > 16]
    for idx in cands:
        payload = bytes(paths.get(idx, b""))
        if not payload:
            continue
        # quick sanity: first tag's flg must be 0..2
        flg0 = (int.from_bytes(payload[8:16], "little") >> 26) & 3
        print(f"== path {idx}: {len(payload)} bytes, first tag flg={FLG.get(flg0, flg0)}")
        if flg0 > 2 and path_arg is None:
            continue
        counts = {}
        printed = 0
        trx = {}
        for ev in iter_packets(payload, idx):
            if ev[0] == "tag":
                tg = ev[1]
                counts[("tag", FLG.get(tg["flg"]))] = counts.get(("tag", FLG.get(tg["flg"])), 0) + 1
                if want_tags and printed < limit:
                    print(f"  tag @+0x{tg['at']:06X} {FLG.get(tg['flg'])} nloop={tg['nloop']} "
                          f"nreg={tg['nreg']} prim=0x{tg['prim']:03X} regs=0x{tg['regs']:016X}")
                    printed += 1
                continue
            if ev[0] == "reg":
                _, loop, r, val = ev
                name = REGS.get(r, f"reg0x{r:02X}")
                if name in ("TEX0_1", "TEX0_2"):
                    counts[name] = counts.get(name, 0) + 1
                    if want_writes and printed < limit and (not filt or filt in name):
                        print(f"    {tex0(val, name)} (loop {loop})")
                        printed += 1
                elif name in ("FRAME_1", "FRAME_2"):
                    counts[name] = counts.get(name, 0) + 1
                    if want_writes and printed < limit and (not filt or filt in name):
                        print(f"    {frame(val, name)} (loop {loop})")
                        printed += 1
                elif name in ("CLUT_1", "CLUT_2"):
                    counts["CLUT"] = counts.get("CLUT", 0) + 1
                    if want_writes and printed < limit and (not filt or filt in name):
                        print(f"    {name} cbp={(val >> 0) & 0x3FFF} cpsm={(val >> 15) & 0xF} "
                              f"csm={(val >> 19) & 1} csa={(val >> 20) & 0x1F} cld={(val >> 30) & 7}")
                        printed += 1
                elif name in ("BITBLTBUF", "TRXPOS", "TRXREG", "TRXDIR"):
                    trx[name] = val
                    if want_writes and printed < limit and (not filt or filt in name):
                        s = {"BITBLTBUF": lambda v: bitbltbuf(v), "TRXPOS": lambda v: trxpos(v),
                             "TRXREG": lambda v: trxreg(v),
                             "TRXDIR": lambda v: f"TRXDIR xdir={v & 3}"}[name](val)
                        print(f"    {s}")
                        printed += 1
                else:
                    counts[name] = counts.get(name, 0) + 1
                continue
            if ev[0] == "image":
                counts["image"] = counts.get("image", 0) + 1
                if want_images and printed < limit:
                    data = ev[1]
                    nz = sum(1 for b in data if b)
                    print(f"    IMAGE 80B {bitbltbuf(trx.get('BITBLTBUF', 0))} "
                          f"{trxpos(trx.get('TRXPOS', 0))} {trxreg(trx.get('TRXREG', 0))} "
                          f"nonzero={nz} head={data[:8].hex()}")
                    printed += 1
        if not (want_writes or want_images or want_tags):
            print("  counts:", {k[1] if isinstance(k, tuple) else k: v for k, v in sorted(counts.items(), key=lambda kv: -kv[1])})
        elif printed >= limit:
            print(f"  (limit {limit} reached)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
