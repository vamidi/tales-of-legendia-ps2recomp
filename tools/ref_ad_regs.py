import sys, struct
sys.path.insert(0, r'D:\Personal\C++\tales-of-legendia-ps2recomp\tools')
import gsdump, gifparse

NAMES = {
    0x00: 'PRIM', 0x01: 'RGBAQ', 0x02: 'ST', 0x03: 'UV', 0x04: 'XYZF2', 0x05: 'XYZ2',
    0x06: 'TEX0_1', 0x07: 'TEX0_2', 0x08: 'CLAMP_1', 0x09: 'CLAMP_2', 0x0A: 'FOG',
    0x0E: 'A+D', 0x0F: 'NOP',
    0x14: 'TEX1_1', 0x15: 'TEX1_2', 0x16: 'TEX2_1', 0x17: 'TEX2_2',
    0x18: 'XYOFFSET_1', 0x19: 'XYOFFSET_2', 0x1A: 'PRMODECONT', 0x1B: 'PRMODE',
    0x1C: 'TEXCLUT', 0x3B: 'TEXA', 0x3D: 'FOGCOL', 0x3F: 'TEXFLUSH',
    0x40: 'SCISSOR_1', 0x41: 'SCISSOR_2', 0x42: 'ALPHA_1', 0x43: 'ALPHA_2',
    0x47: 'TEST_1', 0x48: 'TEST_2',
    0x4C: 'FRAME_1', 0x4D: 'FRAME_2', 0x4E: 'ZBUF_1', 0x4F: 'ZBUF_2',
    0x50: 'BITBLTBUF', 0x51: 'TRXPOS', 0x52: 'TRXREG', 0x53: 'TRXDIR',
    0x59: 'DISPFB1', 0x5A: 'DISPLAY1', 0x5B: 'DISPFB2', 0x5C: 'DISPLAY2',
    0x60: 'SIGNAL', 0x61: 'FINISH',
}


def load_path3(path):
    d = gsdump.Dump(path)
    off = d.records_off
    out = {}
    while off < len(d.data):
        kind = d.data[off]
        if kind == 0:
            idx = d.data[off + 1]
            size = struct.unpack_from('<I', d.data, off + 2)[0]
            out.setdefault(idx, bytearray()).extend(d.data[off + 6:off + 6 + size])
            off += 6 + size
        elif kind == 2:
            off += 5
        elif kind == 3:
            off += 1 + gsdump.SIZEOF_PRIVREGSET + 2
        elif kind == 1:
            off += 2
        else:
            break
    return d, out


def main():
    path = sys.argv[1]
    want = set(int(x, 0) for x in sys.argv[2:]) if len(sys.argv) > 2 else {0x07}
    d, paths = load_path3(path)
    for idx, payload in paths.items():
        evs = list(gifparse.scan_ad(bytes(payload)))
        print(f'== path {idx}: {len(payload)} bytes, {len(evs)} A+D writes')
        last = {}
        shown = 0
        for off, value, reg in evs:
            if reg in want:
                nm = NAMES.get(reg, f'reg{reg:02X}')
                extra = ''
                if reg in (0x06, 0x07):
                    extra = gifparse.tex0(value, '')
                elif reg in (0x4C, 0x4D):
                    extra = gifparse.frame(value, '')
                elif reg == 0x50:
                    extra = gifparse.bitbltbuf(value)
                elif reg in (0x1C, 0x08, 0x09):
                    extra = (f'cbp={value & 0x3FFF} cpsm={(value >> 15) & 0xF} '
                             f'csm={(value >> 19) & 1} csa={(value >> 20) & 0x1F} cld={(value >> 30) & 7}')
                print(f'  +0x{off:06X} {nm:9s} 0x{value:016X} {extra}')
                shown += 1
                if shown > 60:
                    print('  ...')
                    break


if __name__ == '__main__':
    main()
