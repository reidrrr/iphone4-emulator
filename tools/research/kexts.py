#!/usr/bin/env python3
"""Map kernelcache addresses to the prelinked kext that owns them."""
import os
import sys, struct, re, bisect
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from kva import B

def kext_map():
    """
    Parse __PRELINK_INFO. It is Apple's ID/IDREF-compressed XML plist: no
    <plist> wrapper, integers carry ID=/size= attributes, and repeated strings
    appear once as <string ID="n">v</string> and thereafter as <string
    IDREF="n"/>. plistlib cannot follow the IDREFs, so tokenise it directly.
    """
    import re
    ncmds = struct.unpack_from('<I', B, 16)[0]
    p, info = 28, None
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<2I', B, p)
        if cmd == 0x1:
            name = B[p+8:p+24].rstrip(b'\0').decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<4I', B, p+24)
            if name == '__PRELINK_INFO':
                info = (fileoff, filesize)
        p += cmdsize
    txt = B[info[0]:info[0]+info[1]].decode('latin-1', 'replace')

    ids = {}
    tok = re.compile(
        r'<(dict|array)>|</(dict|array)>'
        r'|<key>([^<]*)</key>'
        r'|<(string|integer)([^>]*?)>([^<]*)</\4>'
        r'|<(string|integer)([^>]*?)/>')

    def attrs(a):
        return dict(re.findall(r'(\w+)="([^"]*)"', a or ''))

    depth = 0
    cur_key = None
    cur = None
    out = []
    for m in tok.finditer(txt):
        if m.group(1):                      # <dict> / <array>
            depth += 1
            if m.group(1) == 'dict' and depth == 3:
                cur = {}
            continue
        if m.group(2):                      # closing
            if m.group(2) == 'dict' and depth == 3 and cur is not None:
                if 'CFBundleIdentifier' in cur and '_PrelinkExecutableLoadAddr' in cur:
                    try:
                        out.append((int(str(cur['_PrelinkExecutableLoadAddr']), 16),
                                    int(str(cur.get('_PrelinkExecutableSize', '0')), 16),
                                    cur['CFBundleIdentifier']))
                    except ValueError:
                        pass
                cur = None
            depth -= 1
            continue
        if m.group(3) is not None:          # <key>
            cur_key = m.group(3)
            continue
        if m.group(4):                      # <string>/<integer> with text
            a = attrs(m.group(5))
            val = m.group(6)
            if 'ID' in a:
                ids[a['ID']] = val
        elif m.group(7):                    # self-closing, likely IDREF
            a = attrs(m.group(8))
            val = ids.get(a.get('IDREF'), '')
        else:
            continue
        if cur is not None and cur_key:
            cur[cur_key] = val
            cur_key = None
    out.sort()
    return out

KEXTS = kext_map()
STARTS = [a for a, _, _ in KEXTS]

PRELINK_LO, PRELINK_HI = 0x80396000, 0x80c8a000

def owner(va):
    # Only addresses inside __PRELINK_TEXT can belong to a kext; without this
    # bound, anything above the last kext (the 0xffff0000 vectors, say) gets
    # misattributed to whichever kext happens to sort last.
    if not (PRELINK_LO <= va < PRELINK_HI):
        return None
    i = bisect.bisect_right(STARTS, va) - 1
    if i < 0:
        return None
    a, sz, name = KEXTS[i]
    if sz and va >= a + sz:
        return f'{name} (past end, +{va-a:#x})'
    return f'{name}+{va-a:#x}'

if __name__ == '__main__':
    print(f'{len(KEXTS)} kexts with load addresses')
    for va in [int(x, 16) for x in sys.argv[1:]]:
        print(f'  {va:#010x}  {owner(va)}')
