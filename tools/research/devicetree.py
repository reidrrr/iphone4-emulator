#!/usr/bin/env python3
"""Parser for the Apple (IMG3 'dtre') device tree format."""
import struct, sys

class Node:
    __slots__ = ('props','children','name')
    def __init__(self): self.props={}; self.children=[]; self.name='?'

def parse_node(b, p):
    n = Node()
    nprops, nkids = struct.unpack_from('<2I', b, p); p += 8
    for _ in range(nprops):
        name = b[p:p+32].split(b'\0')[0].decode('latin-1'); p += 32
        length = struct.unpack_from('<I', b, p)[0]; p += 4
        length &= 0x7FFFFFFF
        n.props[name] = b[p:p+length]
        p += (length + 3) & ~3
    n.name = n.props.get('name', b'?').split(b'\0')[0].decode('latin-1')
    for _ in range(nkids):
        kid, p = parse_node(b, p)
        n.children.append(kid)
    return n, p

def u32s(d): return list(struct.unpack_from(f'<{len(d)//4}I', d, 0)) if len(d) >= 4 else []
def cstr(d): return d.split(b'\0')[0].decode('latin-1', 'replace')

def walk(n, depth=0, path=''):
    here = f'{path}/{n.name}'
    reg  = n.props.get('reg')
    irq  = n.props.get('interrupts')
    comp = n.props.get('compatible')
    desc = []
    if reg and len(reg) >= 8:
        v = u32s(reg)
        pairs = [(v[i], v[i+1]) for i in range(0, len(v)-1, 2)]
        desc.append('reg=' + ' '.join(f'{a:#010x}+{s:#x}' for a, s in pairs[:3]))
    if irq: desc.append('irq=' + ','.join(str(x) for x in u32s(irq)[:6]))
    if comp: desc.append(f'compat={cstr(comp)}')
    if desc or depth <= 1:
        print('  '*depth + f'{n.name:<24} ' + '  '.join(desc))
    for c in n.children:
        walk(c, depth+1, here)

if __name__ == '__main__':
    b = open(sys.argv[1], 'rb').read()
    root, _ = parse_node(b, 0)
    print('=== root properties ===')
    for k, v in root.props.items():
        if k in ('compatible','model','device_type','platform-name','target-type','region-info'):
            print(f'  {k:<18} {cstr(v)}')
        elif len(v) == 4:
            print(f'  {k:<18} {u32s(v)[0]:#x}')
    print('\n=== device tree ===')
    walk(root)
