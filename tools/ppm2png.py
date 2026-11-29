#!/usr/bin/env python3
"""Convert a binary P6 PPM to PNG (stdlib only).

Usage: python tools/ppm2png.py <in.ppm> <out.png>
"""
import struct
import sys
import zlib


def write_png(path, width, height, rgb):
    raw = bytearray()
    stride = width * 3
    for y in range(height):
        raw.append(0)
        raw += rgb[y * stride:(y + 1) * stride]

    def chunk(kind, body):
        return (struct.pack(">I", len(body)) + kind + body +
                struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    png += chunk(b"IEND", b"")
    open(path, "wb").write(png)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    data = open(src, "rb").read()
    if not data.startswith(b"P6"):
        raise SystemExit("not a binary PPM (P6)")
    # Parse the three header fields (magic, dimensions, maxval), skipping comments.
    fields = []
    i = 2
    while len(fields) < 3:
        while i < len(data) and data[i:i + 1].isspace():
            i += 1
        if data[i:i + 1] == b"#":
            while data[i:i + 1] not in (b"\n", b""):
                i += 1
            continue
        start = i
        while i < len(data) and not data[i:i + 1].isspace():
            i += 1
        fields.append(int(data[start:i]))
    i += 1
    width, height, _maxval = fields
    write_png(dst, width, height, data[i:])
    nonblack = sum(1 for p in range(0, width * height * 3, 3)
                   if data[i + p] or data[i + p + 1] or data[i + p + 2])
    print(f"{dst}: {width}x{height} non-black {nonblack}/{width * height}")


if __name__ == "__main__":
    main()
