#!/usr/bin/env python3
"""Annotated Thumb disassembly of dyld shared cache code (iOS 6.1.3 armv7).

Labels branch targets and PC-relative references with symbol names from
every image in the cache (exports and local symbols), C strings, and
Objective-C selector references.

Usage: dscdis.py ADDR|SYMBOL [LEN]     (unslid cache addresses)
       dscdis.py -f SYMBOL             whole function (to the next symbol)
The symbol map is built once into work/symbols/dsc_syms.pickle."""
import bisect, os, pickle, re, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dsc import Cache, macho_cmds
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB

R = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CACHE = R + '/work/firmware/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7'
PICKLE = R + '/work/symbols/dsc_syms.pickle'
c = Cache(CACHE)

def build_symbols():
    m, syms = c.m, {}
    # exported/undefined names from each image's symtab (shared linkedit)
    for va, path in c.images:
        off = c.va2off(va)
        if off is None:
            continue
        for cmd, size, p in macho_cmds(m, off):
            if cmd != 0x2:
                continue
            symoff, nsyms, stroff, strsize = struct.unpack_from('<4I', m, p + 8)
            for i in range(nsyms):
                b = symoff + i * 12
                n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBhI', m, b)
                if n_value and n_strx and (n_type & 0x0e) == 0x0e:
                    e = m.find(b'\0', stroff + n_strx)
                    syms.setdefault(n_value & ~1, m[stroff + n_strx:e].decode('utf-8', 'replace'))
    # local symbols blob
    base = c.locsym_off
    nlist_off, nlist_cnt, str_off, str_size, ent_off, ent_cnt = struct.unpack_from('<6I', m, base)
    for i in range(nlist_cnt):
        b = base + nlist_off + i * 12
        n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBhI', m, b)
        if n_value:
            s = base + str_off + n_strx
            e = m.find(b'\0', s)
            syms.setdefault(n_value & ~1, m[s:e].decode('utf-8', 'replace'))
    return syms

if os.path.exists(PICKLE):
    SYMS = pickle.load(open(PICKLE, 'rb'))
else:
    SYMS = build_symbols()
    pickle.dump(SYMS, open(PICKLE, 'wb'))
ADDRS = sorted(SYMS)
BYNAME = {v: k for k, v in SYMS.items()}

def u32(a):
    o = c.va2off(a)
    return struct.unpack_from('<I', c.m, o)[0] if o is not None else None

def cstr(a, limit=80):
    o = c.va2off(a)
    if o is None:
        return None
    e = c.m.find(b'\0', o, o + 256)
    s = c.m[o:e]
    if e > o and all(32 <= ch < 127 for ch in s):
        return s[:limit].decode()
    return None

def stub_target(a):
    """If a is an import stub (ARM or Thumb), the function it jumps to."""
    o = c.va2off(a)
    if o is None:
        return None
    for mode in (CS_MODE_THUMB, 0):
        md = Cs(CS_ARCH_ARM, mode)
        ins = list(md.disasm(c.m[o:o + 16], a))
        # ldr ip, [pc, #x]; add ip, pc, ip; ldr pc, [ip]   (ARM stubs)
        if len(ins) >= 3 and ins[0].mnemonic == 'ldr' and '[pc' in ins[0].op_str \
                and ins[1].mnemonic == 'add' and ins[2].mnemonic == 'ldr' \
                and ins[2].op_str.startswith('pc,'):
            lit = (ins[0].address + (8 if mode == 0 else 4)) + int(ins[0].op_str.split('#')[1].rstrip(']'), 0)
            off = u32(lit)
            ptr = (ins[1].address + (8 if mode == 0 else 4) + off) & 0xffffffff
            t = u32(ptr)
            if t:
                return t & ~1
        # movw ip; movt ip; add ip, pc; ldr pc, [ip]       (Thumb stubs)
        if len(ins) >= 4 and ins[0].mnemonic == 'movw' and ins[1].mnemonic == 'movt' \
                and ins[2].mnemonic == 'add' and ins[3].mnemonic.startswith('ldr') \
                and ins[3].op_str.startswith('pc'):
            v = int(ins[0].op_str.split('#')[1], 0) | int(ins[1].op_str.split('#')[1], 0) << 16
            ptr = (ins[2].address + 4 + v) & 0xffffffff
            t = u32(ptr)
            if t:
                return t & ~1
    return None

def describe(a):
    """Name what address a refers to."""
    if a in SYMS and '$shim' not in SYMS[a]:
        return SYMS[a]
    st = stub_target(a)
    if st is not None:
        return SYMS.get(st, hex(st)) + ' (stub)'
    if a in SYMS:
        return SYMS[a]
    s = cstr(a)
    if s and len(s) >= 2:
        return repr(s)
    p = u32(a)                      # selref / classref / pointer
    if p:
        if p in SYMS:
            return '&' + SYMS[p]
        s = cstr(p)
        if s and len(s) >= 2:
            return '@' + repr(s)
    i = bisect.bisect_right(ADDRS, a) - 1
    if i >= 0 and a - ADDRS[i] < 0x4000:
        return f'{SYMS[ADDRS[i]]}+{a - ADDRS[i]:#x}'
    return None

def disas(a, n):
    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
    md.skipdata = True
    o = c.va2off(a)
    regs = {}                       # register -> value from movw/movt
    for ins in md.disasm(c.m[o:o + n], a):
        note = ''
        ops = ins.op_str
        if ins.address in SYMS and ins.address != a:
            print(f'\n{SYMS[ins.address]}:')
        if ins.mnemonic in ('bl', 'blx', 'b.w', 'b') and ops.startswith('#'):
            t = int(ops[1:], 16) & ~1
            d = describe(t)
            if d and ins.mnemonic in ('bl', 'blx', 'b.w'):
                note = d
        mm = re.match(r'(\w+), #(0x[0-9a-f]+|\d+)$', ops)
        if ins.mnemonic in ('movw', 'mov.w') and mm:
            regs[mm.group(1)] = int(mm.group(2), 0)
        elif ins.mnemonic == 'movt' and mm and mm.group(1) in regs:
            regs[mm.group(1)] |= int(mm.group(2), 0) << 16
        elif ins.mnemonic == 'add' and re.match(r'(\w+), pc$', ops):
            r = ops.split(',')[0]
            if r in regs:
                t = (ins.address + 4 + regs.pop(r)) & 0xffffffff
                note = describe(t) or f'{t:#x}'
        elif ins.mnemonic.startswith('ldr') and '[pc, #' in ops:
            lit = ((ins.address + 4) & ~3) + int(ops.split('#')[1].rstrip(']'), 0)
            v = u32(lit)
            note = f'={v:#x}' if v is not None else ''
        print(f'{ins.address:#010x}  {ins.mnemonic:9} {ops:34} {("; " + note) if note else ""}')

def main():
    args = sys.argv[1:]
    whole = args[:1] == ['-f']
    if whole:
        args = args[1:]
    tgt = args[0]
    if re.match(r'0x[0-9a-f]+$', tgt):
        a = int(tgt, 16)
    else:
        cands = [k for k, v in SYMS.items() if v == tgt or v.lstrip('_') == tgt]
        if not cands:
            cands = [k for k, v in SYMS.items() if tgt in v]
            for k in sorted(cands)[:20]:
                print(f'{k:#010x} {SYMS[k]}')
            if len(cands) != 1:
                return
        a = cands[0]
    if whole:
        i = bisect.bisect_right(ADDRS, a)
        n = ADDRS[i] - a if i < len(ADDRS) else 0x200
    else:
        n = int(args[1], 0) if len(args) > 1 else 0x100
    print(f'{SYMS.get(a, hex(a))}:')
    disas(a, n)

main()
