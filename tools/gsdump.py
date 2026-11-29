#!/usr/bin/env python3
"""Read a PCSX2 GS dump (.gs.zst / .gs.xz / .gs) and extract its ground truth.

Format (pcsx2/GS/GSDump.cpp AddHeader):
    u32 fake_crc = 0xFFFFFFFF
    u32 header_size                          (bytes covered by the header struct only)
    GSDumpHeader { state_version, state_size, serial_offset, serial_size, crc,
                   screenshot_width, screenshot_height, screenshot_offset, screenshot_size }
    char serial[serial_size]
    u32 screenshot[w*h]                      (RGBA8)
    u8 state[state_size]                     (GSState::Freeze blob - holds VRAM)
    GSPrivRegSet regs                        (16 pmode slots, 0x2000 bytes)
    then records:
        u8 0, u8 index, u32 size, u8 payload[size]     (transfer: index 0 = local->host? see GSDump)
        u8 2, u32 size                                  (ReadFIFO)
        u8 3, GSPrivRegSet regs, u8 1, u8 field         (VSync)
        u8 1, u8 ...                                    (???)

Usage:
  python tools/gsdump.py info   <dump>                    header + records summary
  python tools/gsdump.py state  <dump> <out.bin>           GS freeze blob
  python tools/gsdump.py vram   <dump> <out.bin> [bytes]   VRAM prefix (default 4 MB)
  python tools/gsdump.py shot   <dump> <out.png>           embedded screenshot
  python tools/gsdump.py records <dump> [--limit N]        record walk, sizes and indices
"""
import struct
import sys
import pathlib
import zlib

from compression import zstd

VRAM_SIZE = 4 * 1024 * 1024
SIZEOF_PRIVREGSET = 0x2000  # GSPrivRegSet: 16 pmode slots, see GSDump.h "[PMODE/0x2000]"


# GS register decoders shared by the dump readers.
def tex0_str(v, name="TEX0"):
    return (f"{name} tbp0={v & 0x3FFF} tbw={(v >> 14) & 0x3F} psm={(v >> 20) & 0x3F} "
            f"tw={(v >> 26) & 0xF} th={(v >> 30) & 0xF} tcc={(v >> 34) & 1} tfx={(v >> 35) & 3} "
            f"cbp={(v >> 37) & 0x3FFF} cpsm={(v >> 51) & 0xF} csm={(v >> 55) & 1} "
            f"csa={(v >> 56) & 0x1F} cld={(v >> 61) & 7}")


def frame_str(v, name="FRAME"):
    return (f"{name} fbp={(v >> 0) & 0x1FF} fbw={(v >> 9) & 0x3F} psm={(v >> 15) & 0x3F} "
            f"fbmsk=0x{(v >> 32) & 0xFFFFFFFF:08X}")


def bitbltbuf_str(v):
    return (f"BITBLTBUF sbp={(v >> 0) & 0x3FFF} sbw={(v >> 16) & 0x3F} spsm={(v >> 24) & 0x3F} "
            f"dbp={(v >> 32) & 0x3FFF} dbw={(v >> 48) & 0x3F} dpsm={(v >> 56) & 0x3F}")


def trxpos_str(v):
    return (f"TRXPOS ssax={(v >> 0) & 0x7FF} ssay={(v >> 11) & 0x7FF} "
            f"dsax={(v >> 32) & 0x7FF} dsay={(v >> 43) & 0x7FF} dir={(v >> 59) & 3}")


def trxreg_str(v):
    return f"TRXREG rrw={v & 0xFFF} rrh={(v >> 32) & 0xFFF}"



def load(path):
    raw = pathlib.Path(path).read_bytes()
    if raw[:4] == b"\x28\xb5\x2f\xfd":
        return zstd.decompress(raw)
    if raw[:6] == b"\xfd7zXZ\x00":
        import lzma
        return lzma.decompress(raw)
    return raw


class Dump:
    def __init__(self, path):
        self.data = load(path)
        d = self.data
        assert d[:4] == b"\xff\xff\xff\xff", "unexpected GS dump magic"
        (self.header_size,) = struct.unpack_from("<I", d, 4)
        (self.state_version, self.state_size, self.serial_off, self.serial_size,
         self.crc, self.shot_w, self.shot_h, self.shot_off, self.shot_size) = \
            struct.unpack_from("<9I", d, 8)
        self.serial = d[8 + self.serial_off:8 + self.serial_off + self.serial_size].decode("latin1")
        self.shot_off = 8 + self.shot_off
        # The header struct starts after fake_crc+header_size (8 bytes); header_size counts
        # from the struct itself, so the state begins at 8+header_size.
        self.state_off = 8 + self.header_size
        self.state = d[self.state_off:self.state_off + self.state_size]
        self.regs_off = self.state_off + self.state_size
        self.records_off = self.regs_off + SIZEOF_PRIVREGSET

    def freeze(self):
        """Decode the GSState::Freeze blob (state version 9) and report the registers."""
        s = self.state
        (ver,) = struct.unpack_from("<I", s, 0)
        names = ["PRIM", "PRMODECONT", "TEXCLUT", "SCANMSK", "TEXA", "FOGCOL", "DIMX", "DTHE",
                 "COLCLAMP", "PABE", "BITBLTBUF", "TRXDIR", "TRXPOS", "TRXREG", "TRXREG2"]
        glob = {}
        off = 4
        for n in names:
            glob[n] = struct.unpack_from("<Q", s, off)[0]
            off += 8
        ctx = []
        keys = ["XYOFFSET", "TEX0", "TEX1", "CLAMP", "MIPTBP1", "MIPTBP2", "SCISSOR", "ALPHA",
                "TEST", "FBA", "FRAME", "ZBUF"]
        for c in range(2):
            d = {}
            for k in keys:
                d[k] = struct.unpack_from("<Q", s, off)[0]
                off += 8
            ctx.append(d)
        rgbaq = struct.unpack_from("<Q", s, off)[0]; off += 8
        st = struct.unpack_from("<Q", s, off)[0]; off += 8
        uv = struct.unpack_from("<I", s, off)[0]; off += 4
        fog = struct.unpack_from("<I", s, off)[0]; off += 4
        xyz = struct.unpack_from("<Q", s, off)[0]; off += 8
        off += 8  # obsolete GIFReg
        vram_off = off + 69
        print(f"state version={ver} global: TRXDIR={glob['TRXDIR'] & 3} {bitbltbuf_str(glob['BITBLTBUF'])} "
              f"{trxpos_str(glob['TRXPOS'])} {trxreg_str(glob['TRXREG'])}")
        for i, c in enumerate(ctx):
            print(f"  ctx{i + 1}: {frame_str(c['FRAME'], 'FRAME')} | {tex0_str(c['TEX0'], 'TEX0')}")
            cl = c["TEX0"]
            print(f"          CLUT_? cbp={(cl >> 37) & 0x3FFF} cpsm={(cl >> 51) & 0xF} "
                  f"csm={(cl >> 55) & 1} csa={(cl >> 56) & 0x1F} cl={(cl >> 61) & 7}  "
                  f"TEST=0x{c['TEST']:016X} ALPHA=0x{c['ALPHA']:016X} "
                  f"XYOFFSET=0x{c['XYOFFSET']:016X} SCISSOR=0x{c['SCISSOR']:016X}")
        print(f"  vertex: rgbaq=0x{rgbaq:016X} st=0x{st:016X} uv=0x{uv:08X} xyz=0x{xyz:016X}")
        print(f"  VRAM at state+{vram_off} (0x{vram_off:X}), size {len(s) - vram_off}")
        return vram_off

    def info(self):
        print(f"serial={self.serial!r} crc=0x{self.crc:08X} state_version={self.state_version}")
        print(f"header={self.header_size} shot={self.shot_w}x{self.shot_h}@{self.shot_off} "
              f"state={self.state_size}@{self.state_off} records@{self.records_off} "
              f"total={len(self.data)}")

    def records(self, limit=40):
        d = self.data
        off = self.records_off
        n = 0
        kinds = {}
        sizes = []
        while off < len(d) and n < limit:
            kind = d[off]
            if kind == 0:
                idx = d[off + 1]
                (size,) = struct.unpack_from("<I", d, off + 2)
                kinds[(kind, idx)] = kinds.get((kind, idx), 0) + 1
                sizes.append(size)
                print(f"  @0x{off:08X} transfer index={idx} size={size}")
                off += 6 + size
            elif kind == 2:
                (size,) = struct.unpack_from("<I", d, off + 1)
                kinds[(kind,)] = kinds.get((kind,), 0) + 1
                print(f"  @0x{off:08X} readfifo size={size}")
                off += 5
            elif kind == 3:
                kinds[(kind,)] = kinds.get((kind,), 0) + 1
                off += 1 + SIZEOF_PRIVREGSET
                if d[off] == 1:
                    print(f"  @0x{off:08X} vsync field={d[off + 1]}")
                    off += 2
            elif kind == 1:
                kinds[(kind,)] = kinds.get((kind,), 0) + 1
                off += 2
            else:
                print(f"  @0x{off:08X} UNKNOWN kind={kind} ({d[off:off+16].hex()})")
                break
            n += 1
        print("kinds:", {k: v for k, v in kinds.items()})

    def screenshot_png(self, out):
        w, h = self.shot_w, self.shot_h
        raw = self.data[self.shot_off:self.shot_off + w * h * 4]
        rows = []
        for y in range(h):
            row = bytearray()
            for x in range(w):
                p = raw[(y * w + x) * 4:(y * w + x) * 4 + 4]
                row += bytes((p[0], p[1], p[2]))
            rows.append(bytes(row))
        write_png(out, w, h, rows)
        print(f"{out}: screenshot {w}x{h}")


def write_png(path, width, height, rows):
    raw = bytearray()
    for row in rows:
        raw.append(0)
        raw += row

    def chunk(kind, body):
        return (struct.pack(">I", len(body)) + kind + body
                + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    png += chunk(b"IEND", b"")
    pathlib.Path(path).write_bytes(png)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 1
    cmd, path = sys.argv[1], sys.argv[2]
    d = Dump(path)
    if cmd == "info":
        d.info()
        d.records(limit=int(sys.argv[4]) if len(sys.argv) > 4 else 40)
    elif cmd == "records":
        d.info()
        d.records(limit=int(sys.argv[3]) if len(sys.argv) > 3 else 400)
    elif cmd == "state":
        pathlib.Path(sys.argv[3]).write_bytes(d.state)
        print(f"wrote {len(d.state)} state bytes to {sys.argv[3]}")
    elif cmd == "vram":
        n = int(sys.argv[4]) if len(sys.argv) > 4 else VRAM_SIZE
        pathlib.Path(sys.argv[3]).write_bytes(d.state[:n])
        print(f"wrote {min(n, len(d.state))} VRAM bytes to {sys.argv[3]}")
    elif cmd == "shot":
        d.screenshot_png(sys.argv[3])
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
