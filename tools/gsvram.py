#!/usr/bin/env python3
"""Render regions of a PS2 GS VRAM dump (4 MB, byte-addressed) to PNG.

Usage:
  python tools/gsvram.py ct32 <vram.bin> <fbp_page> <out.png> [w] [h]
  python tools/gsvram.py psm4 <vram.bin> <tbp0> <out.png> [w] [h] [--gray|--clut base256 csa]
  python tools/gsvram.py psm8 <vram.bin> <tbp0> <out.png> [w] [h] [--gray|--clut base256 csa]
  python tools/gsvram.py scan <vram.bin>            # non-zero bytes per 8 KB page

TBP0 is in 256-byte units (as in TEX0). 4-bit rows are w/2 bytes wide, 8-bit rows w bytes.
--clut takes CBP in 256-byte units and CSA (16-colour block index) for CSM1 palettes.
"""
import struct
import sys
import zlib

VRAM = 4 * 1024 * 1024


def write_png(path, width, height, rows):
    raw = bytearray()
    for row in rows:
        raw.append(0)
        raw += bytes(row)

    def chunk(kind, body):
        return (struct.pack(">I", len(body)) + kind + body
                + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    png += chunk(b"IEND", b"")
    open(path, "wb").write(png)


def load(path):
    data = open(path, "rb").read()
    if len(data) < VRAM:
        data = data + b"\x00" * (VRAM - len(data))
    return data


def clut_rgba(vram, cbp, csa, count=16):
    """CSM1 16-entry palette: entry i at cbp*256 + csa*16 + i (2 bytes each)."""
    base = (cbp & 0x3FFF) * 256 + (csa & 0xF) * 16
    out = []
    for i in range(count):
        v = struct.unpack_from("<H", vram, base + i * 2)[0]
        r = ((v >> 0) & 0x1F) << 3
        g = ((v >> 5) & 0x1F) << 3
        b = ((v >> 10) & 0x1F) << 3
        a = 255 if (v & 0x8000) else 0
        out.append((r, g, b) if a else (r // 4, g // 4, b // 4))
    return out


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    cmd = sys.argv[1]
    path = sys.argv[2]
    vram = load(path)

    if cmd == "pages":
        # Rank 8 KB pages by distinct 32-bit colour count: an image page has many,
        # a clear/constant page has one. --skip N shifts into a state blob.
        skip = 0
        if "--skip" in sys.argv:
            skip = int(sys.argv[sys.argv.index("--skip") + 1], 0)
        res = []
        for page in range(VRAM // 8192):
            base = skip + page * 8192
            chunk = vram[base:base + 8192]
            res.append((len({chunk[i:i + 4] for i in range(0, 8192, 4)}), page))
        res.sort(reverse=True)
        print("top pages by distinct colours:")
        for n, page in res[:20]:
            print(f"  page {page:5d} 0x{page*8192:06X} colours={n}")
        return 0

    if cmd == "raw":
        # Whole 4 MB as one CT32 image (1024x1024): an overview of VRAM.
        out = sys.argv[3]
        w = int(sys.argv[4]) if len(sys.argv) > 4 else 1024
        h = int(sys.argv[5]) if len(sys.argv) > 5 else len(vram) // (w * 4)
        rows, nz = [], 0
        for y in range(h):
            row = bytearray()
            off = y * w * 4
            line = vram[off:off + w * 4]
            for x in range(w):
                p = line[x * 4:x * 4 + 4] if len(line) >= (x + 1) * 4 else b"\0\0\0\0"
                if p[0] or p[1] or p[2]:
                    nz += 1
                row += bytes((p[0], p[1], p[2]))
            rows.append(row)
        write_png(out, w, h, rows)
        print(f"{out}: raw CT32 {w}x{h} non-black {nz}/{w*h}")
        return 0

    if cmd == "top":
        # Per-page colour census: catches framebuffers (few dominant colours) and
        # tells texture pages (many colours, sparse) apart without a viewer.
        pages = [int(v, 0) for v in sys.argv[3:]] if len(sys.argv) > 3 else range(VRAM // 8192)
        for page in pages:
            cnt = {}
            base = page * 8192
            for i in range(0, 8192, 4):
                w = vram[base + i:base + i + 4]
                cnt[w] = cnt.get(w, 0) + 1
            top = sorted(cnt.items(), key=lambda kv: -kv[1])[:4]
            desc = " ".join(f"{c.hex()}:{n}" for c, n in top)
            print(f"page {page:5d} 0x{base:06X} colours={len(cnt)} top {desc}")
        return 0

    if cmd == "scan":
        rows = []
        for page in range(0, VRAM // 8192):
            chunk = vram[page * 8192:(page + 1) * 8192]
            nz = sum(1 for b in chunk if b)
            if nz:
                rows.append((page, nz))
        print(f"{len(rows)} non-empty 8 KB pages of {VRAM // 8192}")
        # group consecutive pages
        groups = []
        for page, nz in rows:
            if groups and page == groups[-1][1] + 1:
                groups[-1][1] = page
                groups[-1][2] += nz
            else:
                groups.append([page, page, nz])
        for a, b, nz in groups:
            print(f"  pages {a:5d}..{b:5d}  bytes 0x{a*8192:06X}..0x{(b+1)*8192:06X}  nonzero={nz}")
        return 0

    if cmd == "ct32":
        page, out = int(sys.argv[3], 0), sys.argv[4]
        w = int(sys.argv[5]) if len(sys.argv) > 5 else 512
        h = int(sys.argv[6]) if len(sys.argv) > 6 else 448
        skip = 0
        if "--skip" in sys.argv:
            skip = int(sys.argv[sys.argv.index("--skip") + 1], 0)
        base = skip + page * 8192
        rows, nz = [], 0
        for y in range(h):
            off = base + y * w * 4
            row = bytearray()
            line = vram[off:off + w * 4]
            for x in range(w):
                p = line[x * 4:x * 4 + 4]
                r, g, b = p[0], p[1], p[2]
                if r or g or b:
                    nz += 1
                row += bytes((r, g, b))
            rows.append(row)
        write_png(out, w, h, rows)
        print(f"{out}: CT32 page {page} (0x{base:X}) {w}x{h} non-black {nz}/{w*h}")
        return 0

    if cmd in ("psm4", "psm8"):
        tbp0, out = int(sys.argv[3], 0), sys.argv[4]
        w = int(sys.argv[5]) if len(sys.argv) > 5 else 256
        h = int(sys.argv[6]) if len(sys.argv) > 6 else 128
        mode = sys.argv[7] if len(sys.argv) > 7 else "--gray"
        base = tbp0 * 256
        if mode == "--clut":
            cbp = int(sys.argv[8], 0)
            csa = int(sys.argv[9], 0)
            pal = clut_rgba(vram, cbp, csa)
        else:
            pal = [(i * 17, i * 17, i * 17) for i in range(16)]
        rows, nz = [], 0
        if cmd == "psm4":
            stride = w // 2
            for y in range(h):
                row = bytearray()
                off = base + y * stride
                for xb in range(stride):
                    byte = vram[off + xb]
                    for nib in (byte & 0xF, byte >> 4):
                        r, g, b = pal[nib]
                        if r or g or b:
                            nz += 1
                        row += bytes((r, g, b))
                rows.append(row)
        else:
            for y in range(h):
                row = bytearray()
                off = base + y * w
                for x in range(w):
                    idx = vram[off + x]
                    r, g, b = pal[idx & 0xF]
                    if r or g or b:
                        nz += 1
                    row += bytes((r, g, b))
                rows.append(row)
        write_png(out, w, h, rows)
        print(f"{out}: {cmd.upper()} tbp0={tbp0} (0x{base:X}) {w}x{h} {mode} non-black {nz}/{w*h}")
        return 0

    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
