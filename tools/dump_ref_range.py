#!/usr/bin/env python3
"""Dump an arbitrary EE RAM range from PCSX2's DebugServer to a file.

One connection, chunked reads, so it does not hit the "one request per
process" limit of ps2dbg.py.

Usage:
    python tools/dump_ref_range.py <addr> <len> <outfile>
"""
import json
import socket
import sys

HOST, PORT = "127.0.0.1", 21512


class Dbg:
    def __init__(self):
        self.s = socket.create_connection((HOST, PORT), timeout=15)
        self.s.settimeout(15)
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


def main():
    if len(sys.argv) < 4:
        raise SystemExit(__doc__)
    addr = int(sys.argv[1], 0)
    length = int(sys.argv[2], 0)
    out = sys.argv[3]

    d = Dbg()
    data = bytearray()
    while len(data) < length:
        chunk = min(1024, length - len(data))
        r = d.ok({"cmd": "read_memory", "cpu": "ee",
                  "address": addr + len(data), "length": chunk})
        piece = bytes.fromhex(r.get("hex", ""))
        if len(piece) != chunk:
            raise RuntimeError(f"short read at 0x{addr + len(data):08X}: "
                               f"got {len(piece)} of {chunk}")
        data += piece
    with open(out, "wb") as fh:
        fh.write(bytes(data))
    print(f"wrote {len(data)} bytes 0x{addr:08X}..0x{addr + length:08X} -> {out}")


if __name__ == "__main__":
    main()
