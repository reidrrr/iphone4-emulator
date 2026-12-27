#!/usr/bin/env python3
"""Unpack the parts of an iPhone 4 iOS 6.1.3 (10B329) IPSW the emulator needs.

Usage: firmware.py IPSW KEYS_FILE FIRMWARE_DIR BOOT_DIR

Neither the IPSW nor its keys come with this project (see README.md). Writes
    BOOT_DIR/kernelcache.bin         the kernel, decompressed
    BOOT_DIR/DeviceTree.n90ap.bin    Apple's device tree
    BOOT_DIR/ramdisk.dmg             the restore RAM disk (for its NAND tool)
    BOOT_DIR/applelogo.raw           the boot logo (optional)
    FIRMWARE_DIR/rootfs.img          the root filesystem
Files that are already there are left alone, so a failed run can be repeated.
"""
import os
import re
import struct
import subprocess
import sys
import zipfile
import zlib

from Crypto.Cipher import AES

FLASH = 'Firmware/all_flash/all_flash.n90ap.production/'
ROOTFS = '048-2748-005.dmg'
IMG3_FILES = {          # name in the keys file: file in the IPSW
    'KERNELCACHE': 'kernelcache.release.n90',
    'DEVICETREE': FLASH + 'DeviceTree.n90ap.img3',
    'RAMDISK': '048-2441-007.dmg',
    'APPLELOGO': FLASH + 'applelogo@2x.s5l8930x.img3',
}


def read_keys(path):
    keys = {}
    for n, line in enumerate(open(path), 1):
        line = line.split('#')[0].strip()
        if not line:
            continue
        name, eq, value = (s.strip() for s in line.partition('='))
        want = 72 if name == 'ROOTFS_KEY' else 32 if name.endswith('_IV') else 64
        if not eq:
            sys.exit(f'{path}:{n}: expected NAME = value')
        if value and not re.fullmatch(r'[0-9a-fA-F]{%d}' % want, value):
            sys.exit(f'{path}:{n}: {name} should be {want} hex digits')
        if value:
            keys[name] = value
    return keys


def img3_data(blob):
    """The DATA tag of an IMG3 container: its bytes with their padding, and
    how many of them count."""
    if blob[:4] != b'3gmI':
        sys.exit('not an IMG3 file')
    p = 20
    while p + 12 <= len(blob):
        tag, total, size = struct.unpack_from('<4s2I', blob, p)
        if tag == b'ATAD':
            return blob[p + 12:p + total], size
        if total == 0:
            break
        p += total
    sys.exit('IMG3 file without a DATA tag')


def decrypt(blob, key, iv):
    # the padding completes the last AES block, so it has to be decrypted too
    data, size = img3_data(blob)
    aes = AES.new(bytes.fromhex(key), AES.MODE_CBC, bytes.fromhex(iv))
    return aes.decrypt(data[:len(data) & ~15])[:size]


def lzss(src):
    """Apple's LZSS (small images; tools/lzss.c does the kernel)."""
    out, ring, r, flags, i = bytearray(), bytearray(b' ' * 4096), 4096 - 18, 0, 0
    while True:
        flags >>= 1
        if not flags & 0x100:
            if i >= len(src):
                break
            flags = src[i] | 0xff00
            i += 1
        if flags & 1:
            if i >= len(src):
                break
            run = src[i:i + 1]
            i += 1
        else:
            if i + 1 >= len(src):
                break
            pos, n = src[i] | (src[i + 1] & 0xf0) << 4, (src[i + 1] & 15) + 3
            i += 2
            run = None
        for k in range(1 if run else n):
            c = run[0] if run else ring[(pos + k) & 4095]
            out.append(c)
            ring[r] = c
            r = (r + 1) & 4095
    return bytes(out)


def logo(img):
    """iBoot's image format, as the machine's bootlogo property takes it:
    width and height (16 bits each), then one grey byte a pixel. Each source
    pixel is a grey level and an inverted alpha; iBoot draws it on black."""
    if img[:7] != b'iBootIm' or img[12:16] != b'sszl' or img[16:20] != b'yerg':
        return None
    w, h = struct.unpack_from('<2H', img, 20)
    px = lzss(img[64:])
    short = w * h * 2 - len(px)
    if short > 2 * w:
        return None
    px += bytes(max(short, 0))
    grey = bytearray(px[2 * i] * (255 - px[2 * i + 1]) // 255 for i in range(w * h))
    if short > 0:               # the data ends a little early: a black last row
        grey[-w:] = bytes(w)
    return struct.pack('<2H', w, h) + grey


def main(ipsw, keys_file, fw, boot):
    keys = read_keys(keys_file)
    here = os.path.dirname(os.path.abspath(__file__))
    os.makedirs(fw, exist_ok=True)
    os.makedirs(boot, exist_ok=True)
    needed = ['ROOTFS_KEY'] + [f'{n}_{k}' for n in ('KERNELCACHE', 'DEVICETREE', 'RAMDISK')
                               for k in ('IV', 'KEY')]
    missing = [n for n in needed if n not in keys]
    if missing:
        sys.exit(f'{keys_file} is missing: {", ".join(missing)}')
    z = zipfile.ZipFile(ipsw)

    def save(name, data):
        with open(os.path.join(boot, name + '.part'), 'wb') as f:
            f.write(data)
        os.replace(os.path.join(boot, name + '.part'), os.path.join(boot, name))
        print(f'  {name}: {len(data):,} bytes')

    def wanted(name):
        return not os.path.exists(os.path.join(boot, name))

    def plain(name):
        return decrypt(z.read(IMG3_FILES[name]), keys[name + '_KEY'], keys[name + '_IV'])

    if wanted('kernelcache.bin'):
        data = plain('KERNELCACHE')
        if data[:8] != b'complzss':
            sys.exit('kernelcache: wrong KERNELCACHE_KEY or KERNELCACHE_IV')
        tool, packed = os.path.join(boot, 'lzss'), os.path.join(boot, 'kernelcache.lzss')
        out = os.path.join(boot, 'kernelcache.bin')
        open(packed, 'wb').write(data)
        subprocess.run(['cc', '-O2', '-o', tool, os.path.join(here, 'lzss.c')], check=True)
        subprocess.run([tool, packed, out + '.part'], stdout=subprocess.DEVNULL)
        checksum, size = struct.unpack_from('>2I', data, 8)
        kernel = open(out + '.part', 'rb').read()
        if len(kernel) != size or zlib.adler32(kernel) != checksum:
            print('  warning: the kernel differs from its own checksum')
        os.replace(out + '.part', out)
        os.remove(tool)
        os.remove(packed)
        print(f'  kernelcache.bin: {os.path.getsize(out):,} bytes')
    if wanted('DeviceTree.n90ap.bin'):
        data = plain('DEVICETREE')
        if b'device-tree' not in data[:4096]:
            sys.exit('device tree: wrong DEVICETREE_KEY or DEVICETREE_IV')
        save('DeviceTree.n90ap.bin', data)
    if wanted('ramdisk.dmg'):
        data = plain('RAMDISK')
        if data[1024:1026] not in (b'H+', b'HX'):
            sys.exit('restore RAM disk: wrong RAMDISK_KEY or RAMDISK_IV')
        save('ramdisk.dmg', data)
    if wanted('applelogo.raw') and 'APPLELOGO_KEY' in keys and 'APPLELOGO_IV' in keys:
        data = logo(plain('APPLELOGO'))
        if data:
            save('applelogo.raw', data)
        else:
            print('  applelogo.raw: could not decode it; the phone boots without a logo')

    img = os.path.join(fw, 'rootfs.img')
    if not os.path.exists(img):
        enc, dmg = os.path.join(fw, ROOTFS), os.path.join(fw, 'rootfs.dmg')
        print('  rootfs.img ...')
        with z.open(ROOTFS) as src, open(enc, 'wb') as dst:
            while chunk := src.read(16 << 20):
                dst.write(chunk)
        subprocess.run(['vfdecrypt', '-k', keys['ROOTFS_KEY'], '-i', enc, '-o', dmg],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        with open(dmg, 'rb') as f:
            f.seek(-512, os.SEEK_END)
            if f.read(4) != b'koly':
                sys.exit('root filesystem: wrong ROOTFS_KEY')
        os.remove(enc)
        subprocess.run(['dmg2img', '-s', dmg, img + '.part'], check=True,
                       stdout=subprocess.DEVNULL)
        os.replace(img + '.part', img)
        os.remove(dmg)
        print(f'  rootfs.img: {os.path.getsize(img):,} bytes')


if __name__ == '__main__':
    if len(sys.argv) != 5:
        sys.exit(__doc__)
    main(*sys.argv[1:])
