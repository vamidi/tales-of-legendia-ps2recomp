import sys, struct
sys.path.insert(0, r'D:\Personal\C++\tales-of-legendia-ps2recomp\tools')
import gsdump, gifparse

REGS = gifparse.REGS
TEX0_1, TEX0_2 = 0x06, 0x07
PRIM, RGBAQ, ST, UV, XYZF2, XYZ2 = 0x00, 0x01, 0x02, 0x03, 0x04, 0x05


def main():
    path = sys.argv[1]
    n = int(sys.argv[2]) if len(sys.argv) > 2 else 160
    d = gsdump.Dump(path)
    off = d.records_off
    payload = bytearray()
    while off < len(d.data):
        kind = d.data[off]
        if kind == 0:
            idx = d.data[off + 1]
            size = struct.unpack_from('<I', d.data, off + 2)[0]
            if idx == 3:
                payload.extend(d.data[off + 6:off + 6 + size])
            off += 6 + size
        elif kind == 2:
            size = struct.unpack_from('<I', d.data, off + 1)[0]
            off += 5
        elif kind == 3:
            off += 1 + gsdump.SIZEOF_PRIVREGSET + 2
        elif kind == 1:
            off += 2
        else:
            break
    evs = list(gifparse.scan_ad(bytes(payload)))
    print(f'== A+D writes: {len(evs)} (last {n})')
    for off2, value, reg in evs[-n:]:
        name = REGS.get(reg, f'reg{reg:02X}')
        extra = ''
        if reg == 0x06:
            extra = gifparse.tex0(value, 'TEX0_1')
        elif reg == 0x07:
            extra = gifparse.tex0(value, 'TEX0_2')
        elif reg == PRIM:
            extra = (f'type={value & 7} tme={(value >> 4) & 1} abe={(value >> 6) & 1} '
                     f'fst={(value >> 8) & 1} ctxt={(value >> 9) & 1} fix={(value >> 10) & 1}')
        elif reg == RGBAQ:
            extra = (f'rgba=({value & 0xFF},{(value >> 32) & 0xFF},{(value >> 16) & 0xFF},'
                     f'{(value >> 24) & 0xFF})')
        elif reg in (XYZ2, XYZF2):
            x = value & 0xFFFF
            y = (value >> 32) & 0xFFFF
            extra = f'x={x / 16.0:.1f} y={y / 16.0:.1f} kick={(value >> 47) & 1}'
        elif reg == UV:
            extra = f'u={value & 0x3FFF} v={(value >> 32) & 0x3FFF}'
        print(f'  +0x{off2:06X} {name:9s} 0x{value:016X} {extra}')


if __name__ == '__main__':
    main()
