#!/usr/bin/env python3
"""Reference side: which PC writes the fade TCB's state field (+0x1F0 = 0x4079A0 + 0x1F0 = 0x407B90)?

Arms a write memcheck on 0x407B90..0x407B94 (EE), runs, and on each hit prints the PC plus the value that is
there, the fade loader's mode word (0x63D894) and the TCB's +0x1AC/+0x1B4. The port reaches state 3 in this
field at iteration 64 (session 203.20); if the reference never writes 3 here, the writer's PC names the
function the port diverges in.

Usage: python tools/ref_state_writer.py [seconds] [maxHits]
"""
import json
import socket
import sys
import time

HOST, PORT = "127.0.0.1", 21512
STATE = 0x00407B90
STATE_END = 0x00407B94
TCB = 0x004079A0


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
        return {r["name"]: int(r["value"], 16) for r in d.get("GPR", {}).get("regs", [])}

    def read(self, addr, length):
        r = self.ok({"cmd": "read_memory", "cpu": "ee", "address": addr, "length": length})
        return bytes.fromhex(r.get("hex", ""))


def u32(b, off=0):
    return int.from_bytes(b[off:off + 4], "little") if len(b) >= off + 4 else -1


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 60.0
    max_hits = int(sys.argv[2]) if len(sys.argv) > 2 else 40
    d = Dbg()
    d.ok({"cmd": "set_memcheck", "cpu": "ee", "address": STATE, "end": STATE_END,
          "type": "write", "action": "break"})
    print(f"memcheck armed on 0x{STATE:08X}..0x{STATE_END:08X} (write)", flush=True)
    d.ok({"cmd": "resume", "cpu": "ee"})
    t0 = time.time()
    n = 0
    try:
        while time.time() - t0 < seconds and n < max_hits:
            st = d.status()
            if not st.get("paused"):
                time.sleep(0.01)
                continue
            pc = int(st.get("pc", "0x0"), 16)
            g = d.gprs()
            b = d.read(STATE, 4)
            mode = d.read(0x0063D894, 4)
            tcb = d.read(TCB + 0x1A8, 16)
            n += 1
            print(f"t={time.time()-t0:6.2f} pc=0x{pc:08X} state={u32(b)} mode={u32(mode)} "
                  f"+1A8=0x{u32(tcb):08X} +1AC={u32(tcb,4)} +1B4=0x{u32(tcb,8):08X} "
                  f"ra=0x{g.get('ra',0):08X} s0=0x{g.get('s0',0):08X} a0=0x{g.get('a0',0):08X} sp=0x{g.get('sp',0):08X}", flush=True)
            d.ok({"cmd": "resume", "cpu": "ee"})
            time.sleep(0.005)
    finally:
        try:
            d.ok({"cmd": "remove_memcheck", "cpu": "ee", "address": STATE, "end": STATE_END})
        except Exception:
            pass
        try:
            d.ok({"cmd": "resume", "cpu": "ee"})
        except Exception:
            pass
        print(f"done: {n} hits", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
