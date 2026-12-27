#!/usr/bin/env python3
"""Generate the host side of GL forwarding from iOS 6's GL dispatch table.

- Slots: from OpenGLES.framework's own gl* entry points in the 10B329 dyld
  shared cache. Each loads blk->dispatch[slot] at blk + 0x14 + 4 * slot and
  calls it with the renderer context in r0 and the GL arguments after it.
- Prototypes: from the Khronos OpenGL ES headers (tools/research/khronos: ES 1.1,
  ES 2.0 and their extension headers), by function name.

Outputs:
  tools/research/emugl_slots.json            slot, name, return and params
  qemu/src/hw/arm/emugl-gen.inc              host dispatcher (see emugl.c)

Guest arguments follow AAPCS: after the context in r0 come r1-r3, then the
stack; a 64-bit argument takes an even register pair or an 8-byte-aligned
stack slot, and once one argument goes to the stack all later ones do.
Argument word i is r1..r3 for i = 0..2 and stack word i - 3 after that.

Functions whose parameters are all scalars are called directly from the
generated switch; those taking pointers are listed for hand-written handlers
in emugl.c (they read and write guest memory)."""
import json, os, pickle, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dsc import Cache
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB

R = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
c = Cache(R + '/work/firmware/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7')
KH = R + '/tools/research/khronos'

SCALAR32 = {'GLenum', 'GLint', 'GLuint', 'GLsizei', 'GLbitfield', 'GLboolean',
            'GLbyte', 'GLubyte', 'GLshort', 'GLushort', 'GLfixed', 'GLclampx',
            'GLintptr', 'GLsizeiptr', 'GLchar', 'GLhalf'}
FLOAT32 = {'GLfloat', 'GLclampf'}
INT64 = {'GLint64', 'GLuint64'}
HANDLE = {'GLsync', 'GLeglImageOES'}          # opaque 32-bit guest values

def prototypes():
    protos = {}
    for f in ('GLES/gl.h', 'GLES/glext.h', 'GLES2/gl2.h', 'GLES2/gl2ext.h'):
        p = os.path.join(KH, os.path.basename(f))
        text = re.sub(r'/\*.*?\*/', '', open(p).read(), flags=re.S)
        for m in re.finditer(r'GL_API(?:CALL)?\s+(.+?)\s+GL_APIENTRY\s+(gl\w+)\s*\(([^)]*)\)\s*;', text):
            ret, name, params = m.group(1).strip(), m.group(2), m.group(3).strip()
            ps = [] if params in ('', 'void') else [x.strip() for x in params.split(',')]
            protos.setdefault(name, (ret, ps))
    return protos

def ios_slots():
    SY = pickle.load(open(R + '/work/symbols/dsc_syms.pickle', 'rb'))
    va0, _ = c.find('OpenGLES.framework/OpenGLES')[0]
    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
    res = {}
    for a, name in SY.items():
        if not (va0 <= a < va0 + 0x8000) or not re.match(r'_gl[A-Z]', name):
            continue
        o = c.va2off(a)
        ctxreg = None
        for ins in md.disasm(c.m[o:o + 96], a):
            ops = ins.op_str.replace(' ', '')
            m = re.match(r'(\w+),\[(\w+),#0x78\]$', ops)
            if ins.mnemonic.startswith('ldr') and m:
                ctxreg = m.group(1)
                continue
            m = re.match(r'(\w+),\[(\w+),#(0x[0-9a-f]+|\d+)\]$', ops)
            if ctxreg and ins.mnemonic.startswith('ldr') and m and m.group(2) == ctxreg:
                off = int(m.group(3), 0)
                if off >= 0x14:
                    res[name[1:]] = (off - 0x14) // 4
                    break
    return res

def ptype(p):
    """(C type, parameter name) of a prototype parameter."""
    m = re.match(r'(.*?)(\w+)$', p)
    t, n = m.group(1).strip(), m.group(2)
    if not t:                              # unnamed parameter
        t, n = p, 'a'
    return t, n

def kind(t):
    base = t.replace('const', '').strip()
    if '*' in base:
        return 'p'
    if base in FLOAT32:
        return 'f'
    if base in INT64:
        return 'q'
    if base in SCALAR32 or base in HANDLE:
        return 'i'
    raise ValueError(t)

def layout(kinds):
    """Argument word index of each parameter (AAPCS, r0 taken)."""
    ncrn, nsaa, out, stack = 1, 0, [], False
    for k in kinds:
        if k == 'q':
            if not stack and ncrn % 2 == 0 and ncrn <= 2:
                out.append(ncrn - 1)
                ncrn += 2
                continue
            if not stack and ncrn % 2 == 1 and ncrn + 1 <= 2:
                ncrn += 1
                out.append(ncrn - 1)
                ncrn += 2
                continue
            stack = True
            nsaa = (nsaa + 1) & ~1
            out.append(3 + nsaa)
            nsaa += 2
        else:
            if not stack and ncrn <= 3:
                out.append(ncrn - 1)
                ncrn += 1
            else:
                stack = True
                out.append(3 + nsaa)
                nsaa += 1
    return out

CT = {'i': 'uint32_t', 'f': 'float', 'q': 'uint64_t', 'p': 'void *'}

def main():
    protos = prototypes()
    slots = ios_slots()
    entries, gen, manual = [], [], []
    for name, slot in sorted(slots.items(), key=lambda kv: (kv[1], kv[0])):
        if name not in protos:
            print('no prototype:', name, slot)
            continue
        ret, ps = protos[name]
        typed = [ptype(p) for p in ps]
        kinds = [kind(t) for t, _ in typed]
        words = layout(kinds)
        rk = 'v' if ret == 'void' else kind(ret)
        entries.append({'slot': slot, 'gl': name, 'ret': ret, 'params': ps,
                        'kinds': ''.join(kinds), 'words': words})
    # one entry per slot: the plain ES 2 / core name if several alias it
    byslot = {}
    for e in entries:
        cur = byslot.get(e['slot'])
        if cur is None or (re.search(r'(OES|EXT|APPLE)$', cur['gl']) and
                           not re.search(r'(OES|EXT|APPLE)$', e['gl'])):
            byslot[e['slot']] = e
    json.dump(sorted(byslot.values(), key=lambda e: e['slot']),
              open(R + '/tools/research/emugl_slots.json', 'w'), indent=1)

    out = ['/* SPDX-License-Identifier: GPL-2.0-or-later */',
           '/* Generated by tools/research/gen_emugl.py from iOS 6.1.3 OpenGLES.framework',
           ' * and the Khronos OpenGL ES headers. Do not edit. */', '',
           f'#define EMUGL_NSLOTS {max(byslot) + 1}', '',
           'static const struct EmuglSlot emugl_slots[EMUGL_NSLOTS] = {']
    for s, e in sorted(byslot.items()):
        nw = max([w + (2 if k == 'q' else 1) for w, k in zip(e['words'], e['kinds'])] or [0])
        out.append(f'    [{s}] = {{ "{e["gl"]}", "{e["kinds"]}", {nw} }},')
    out += ['};', '']
    # direct calls for all-scalar functions
    out += ['/* Calls the host function for an all-scalar slot; false if the',
            ' * slot takes pointers (handled in emugl.c) or is unknown. */',
            'static bool emugl_call_scalar(EmuglCtx *ctx, uint32_t slot, void *fn,',
            '                              const uint32_t *w, uint32_t *ret)',
            '{',
            '    switch (slot) {']
    for s, e in sorted(byslot.items()):
        if 'p' in e['kinds']:
            manual.append(e)
            continue
        rk = 'v' if e['ret'] == 'void' else kind(e['ret'])
        args, cargs = [], []
        for k, w in zip(e['kinds'], e['words']):
            args.append(CT[k])
            if k == 'i':
                cargs.append(f'w[{w}]')
            elif k == 'f':
                cargs.append(f'emugl_f(w[{w}])')
            elif k == 'q':
                cargs.append(f'((uint64_t)w[{w + 1}] << 32 | w[{w}])')
        rt = 'void' if rk == 'v' else CT[rk]
        sig = f'{rt} (*)({", ".join(args) or "void"})'
        call = f'(({sig})fn)({", ".join(cargs)})'
        out.append(f'    case {s}:  /* {e["gl"]} */')
        if rk == 'v':
            out.append(f'        {call};')
        elif rk == 'f':
            out.append(f'        *ret = emugl_u({call});')
        else:
            out.append(f'        *ret = {call};')
        out.append('        return true;')
    out += ['    default:', '        return false;', '    }', '}', '']
    open(R + '/qemu/src/hw/arm/emugl-gen.inc', 'w').write('\n'.join(out))
    print(f'{len(byslot)} slots, {len(byslot) - len(manual)} scalar, '
          f'{len(manual)} with pointers:')
    print('  ' + ' '.join(e['gl'] for e in manual))

main()
