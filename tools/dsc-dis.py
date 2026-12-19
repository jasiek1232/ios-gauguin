#!/usr/bin/env python3
"""dis.py SUBCACHE VA [BEFORE] [AFTER]: objdump around VA, ADRP+ADD/LDR targets annotated."""
import sys, subprocess, re, struct, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dsc
s = dsc.Sub(sys.argv[1]); va = int(sys.argv[2], 16)
before = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x60
after = int(sys.argv[4], 0) if len(sys.argv) > 4 else 0x140
start = va - before; o = s.va2off(start)
import tempfile; tmp = tempfile.mkstemp(suffix='.bin')[1]
open(tmp, 'wb').write(s.b[o:o + before + after])
out = subprocess.run(['aarch64-linux-gnu-objdump', '-D', '-b', 'binary', '-m', 'aarch64',
                      '--adjust-vma=%#x' % start, tmp], capture_output=True, text=True).stdout
pages = {}
for line in out.splitlines():
    m = re.match(r'\s*([0-9a-f]+):\s+[0-9a-f]{8}\s+(\S+)\s*(.*)', line)
    if not m:
        continue
    pc, op, args = int(m.group(1), 16), m.group(2), m.group(3)
    note = ''
    if op == 'adrp':
        r = args.split(',')[0].strip(); pg = int(re.search(r'0x([0-9a-f]+)', args).group(1), 16)
        pages[r] = pg
    elif op in ('add', 'ldr') and args.count(',') >= 2:
        rr = [x.strip() for x in re.split(r'[,\[\]]', args) if x.strip()]
        base = rr[1]
        imm = re.search(r'#0x([0-9a-f]+)|#(\d+)', args)
        if base in pages and imm:
            t = pages[base] + int(imm.group(1) or imm.group(2), 16 if imm.group(1) else 10)
            c = s.cstr(t)
            note = '  ; %#x' % t + (('  "%s"' % c[:80]) if c and c.isprintable() and len(c) > 1 else '')
    print('%s%s' % (line.rstrip(), note))
