import sys, struct
sys.path.insert(0, r'D:\Personal\C++\tales-of-legendia-ps2recomp\tools')
import gsdump, gifparse

NAMES = {0x00:'PRIM',0x01:'RGBAQ',0x02:'ST',0x03:'UV',0x04:'XYZF2',0x05:'XYZ2',
         0x06:'TEX0_1',0x07:'TEX0_2',0x08:'CLAMP_1',0x09:'CLAMP_2',0x0A:'FOG',0x0E:'A+D',
         0x14:'TEX1_1',0x15:'TEX1_2',0x16:'TEX2_1',0x17:'TEX2_2',0x18:'XYOFFSET_1',0x19:'XYOFFSET_2',
         0x1A:'PRMODECONT',0x1B:'PRMODE',0x1C:'TEXCLUT',0x3B:'TEXA',0x3D:'FOGCOL',0x3F:'TEXFLUSH',
         0x40:'SCISSOR_1',0x41:'SCISSOR_2',0x42:'ALPHA_1',0x43:'ALPHA_2',0x47:'TEST_1',0x48:'TEST_2',
         0x4C:'FRAME_1',0x4D:'FRAME_2',0x59:'DISPFB1',0x5A:'DISPLAY1',0x5B:'DISPFB2',0x5C:'DISPLAY2'}


def load(path):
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
    return out


dump = sys.argv[1]
lo = int(sys.argv[2], 0)
hi = int(sys.argv[3], 0)
for idx, payload in load(dump).items():
    for off, value, reg in gifparse.scan_ad(bytes(payload)):
        if off < lo or off > hi:
            continue
        name = NAMES.get(reg, f'reg{reg:02X}')
        extra = ''
        if reg in (0x06, 0x07):
            extra = gifparse.tex0(value, '')
        elif reg == 0x00:
            extra = (f'type={value & 7} tme={(value >> 4) & 1} abe={(value >> 6) & 1} '
                     f'fst={(value >> 8) & 1} ctxt={(value >> 9) & 1}')
        elif reg == 0x01:
            extra = f'rgba={value & 0xFF},{(value >> 8) & 0xFF},{(value >> 16) & 0xFF},{(value >> 24) & 0xFF}'
        elif reg in (0x04, 0x05):
            extra = f'x={(value & 0xFFFF) / 16.0:.1f} y={((value >> 32) & 0xFFFF) / 16.0:.1f}'
        elif reg == 0x03:
            extra = f'u={value & 0x3FFF} v={(value >> 32) & 0x3FFF}'
        elif reg in (0x18, 0x19):
            extra = f'ofx={(value & 0xFFFF) / 16.0:.1f} ofy={((value >> 32) & 0xFFFF) / 16.0:.1f}'
        print(f'  +0x{off:06X} {name:9s} 0x{value:016X} {extra}')
