#!/usr/bin/env python3
"""Disassemble Thumb code in the dyld shared cache (unslid cache addresses).
Usage: cdis_dsc.py ADDR LEN"""
import os
import sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dsc import Cache
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB
c = Cache(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + '/work/firmware/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7')
a, n = int(sys.argv[1], 0), int(sys.argv[2], 0)
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB); md.skipdata = True
o = c.va2off(a)
for i in md.disasm(c.m[o:o + n], a):
    print(f'{i.address:#010x}  {i.mnemonic:8} {i.op_str}')
