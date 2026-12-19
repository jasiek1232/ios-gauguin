#!/usr/bin/env python3
"""Minimal dyld subcache helper: mappings, string VM addresses, ADRP+ADD/LDR references."""
import struct, sys, re

class Sub:
    def __init__(self, path):
        self.path = path
        self.b = open(path, 'rb').read()
        b = self.b
        assert b[:7] == b'dyld_v1', b[:16]
        moff, mcnt = struct.unpack_from('<II', b, 0x10)
        self.maps = []
        for i in range(mcnt):
            addr, size, foff, maxp, initp = struct.unpack_from('<QQQII', b, moff + 32 * i)
            self.maps.append((addr, size, foff, maxp, initp))
    def off2va(self, off):
        for a, s, f, mp, ip in self.maps:
            if f <= off < f + s:
                return a + off - f
    def va2off(self, va):
        for a, s, f, mp, ip in self.maps:
            if a <= va < a + s:
                return f + va - a
    def cstr(self, va):
        o = self.va2off(va)
        if o is None: return None
        e = self.b.index(b'\0', o)
        return self.b[o:e].decode('latin1')
    def text_maps(self):
        return [m for m in self.maps if m[3] & 4]

def sx(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v

def refs(sub, target):
    """Find ADRP Xn, page ; ADD Xm, Xn, #lo (within 8 instructions) computing target."""
    out = []
    page = target & ~0xfff
    lo = target & 0xfff
    for a, s, f, mp, ip in sub.text_maps():
        words = struct.unpack_from(f'<{s // 4}I', sub.b, f)
        for i, w in enumerate(words):
            if (w & 0x9f000000) != 0x90000000:
                continue
            pc = a + 4 * i
            imm = ((w >> 29) & 3) | (((w >> 5) & 0x7ffff) << 2)
            if (pc & ~0xfff) + (sx(imm, 21) << 12) != page:
                continue
            rd = w & 31
            for j in range(i + 1, min(i + 9, len(words))):
                w2 = words[j]
                if (w2 & 0xffc00000) == 0x91000000 and ((w2 >> 5) & 31) == rd and ((w2 >> 10) & 0xfff) == lo:
                    out.append(pc); break
                if (w2 & 0xffc00000) == 0xf9400000 and ((w2 >> 5) & 31) == rd and ((w2 >> 10) & 0xfff) * 8 == lo:
                    out.append(pc); break
    return out

if __name__ == '__main__':
    sub = Sub(sys.argv[1])
    for m in sub.maps: print('map va %#x size %#x off %#x prot %d/%d' % m)
