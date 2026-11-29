#!/usr/bin/env python3
"""Render a PS2 GS VRAM dump region (CT32, 512-wide, fbw=8) to a PNG.

Usage: python tools/vram_page.py <vram.bin> <fbp_page> <out.png> [width] [height]

fbp_page is the FBP value the game used (page = 8192 bytes). CT32 pixels are
stored little-endian r,g,b,a, so the packed word is 0xAABBGGRR.
"""
import struct
import sys
import zlib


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
    open(path, "wb").write(png)


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 1
    path, page, out = sys.argv[1], int(sys.argv[2], 0), sys.argv[3]
    width = int(sys.argv[4]) if len(sys.argv) > 4 else 512
    height = int(sys.argv[5]) if len(sys.argv) > 5 else 448
    vram = open(path, "rb").read()
    base = page * 8192
    rows = []
    nonzero = 0
    for y in range(height):
        row = bytearray()
        off = base + y * width * 4
        line = vram[off:off + width * 4]
        if len(line) < width * 4:
            line = line + b"\x00" * (width * 4 - len(line))
        for x in range(width):
            p = line[x * 4:x * 4 + 4]
            r, g, b = p[0], p[1], p[2]
            if r or g or b:
                nonzero += 1
            row += bytes((r, g, b))
        rows.append(row)
    write_png(out, width, height, rows)
    print(f"{out}: {width}x{height} from page {page} (0x{base:X}), non-black {nonzero}/{width*height}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
