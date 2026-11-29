#!/usr/bin/env python3
"""Search EE RDRAM for a byte pattern through the PCSX2 DebugServer.

Usage: python ps2search.py <hex-pattern> [start] [end] [chunk]
Prints every hit address.  Pattern uses hex bytes, ?? wildcard pairs allowed.
"""
import json
import socket
import sys

HOST, PORT = "127.0.0.1", 21512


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
                raise RuntimeError("closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode())

    def read(self, addr, length):
        r = self.cmd({"cmd": "read_memory", "cpu": "ee", "address": addr, "length": length})
        if not r.get("ok"):
            raise RuntimeError(r.get("error"))
        return bytes.fromhex(r.get("hex", ""))


def parse_pattern(text):
    parts = text.replace(" ", "")
    out = []
    for i in range(0, len(parts), 2):
        p = parts[i:i + 2]
        out.append(None if p == "??" else int(p, 16))
    return out


def main():
    pat = parse_pattern(sys.argv[1])
    start = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0x00100000
    end = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x02000000
    chunk = int(sys.argv[4], 0) if len(sys.argv) > 4 else 0x4000
    d = Dbg()
    hits = []
    addr = start
    carry = b""
    while addr < end:
        n = min(chunk, end - addr)
        data = carry + d.read(addr, n)
        base = addr - len(carry)
        limit = len(data) - len(pat)
        for i in range(0, limit + 1):
            ok = True
            for k, b in enumerate(pat):
                if b is not None and data[i + k] != b:
                    ok = False
                    break
            if ok:
                hits.append(base + i)
        carry = data[-(len(pat) - 1):] if len(pat) > 1 else b""
        addr += n
    for h in hits:
        print(f'HIT 0x{h:08X}')
    print(f'done: {len(hits)} hits in 0x{start:X}..0x{end:X}')


if __name__ == '__main__':
    main()
