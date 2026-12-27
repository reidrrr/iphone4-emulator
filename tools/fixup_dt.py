#!/usr/bin/env python3
"""
Apply the device-tree fixups iBoot would normally make before handing the tree
to XNU.

The copy shipped in the IPSW is a template: /memory's reg is eight zero bytes,
chip-id and board-id are 0, and /chosen/memory-map holds sixteen placeholder
entries named MemoryMapReserved-0..15. iBoot overwrites these in place -- both
values and, for the memory map, the 32-byte name fields -- which is why the
format uses fixed-size records.

Addresses must match the ones the machine model loads at; see
S5L8930X_XNU_DT_BASE / _BA_BASE in hw/arm/s5l8930x.c.
"""
import struct, sys, os

DT_PA = 0x41000000
BA_PA = 0x41100000
BA_SIZE = 0x4000
RD_PA   = 0x42000000
DRAM_BASE, DRAM_SIZE = 0x40000000, 0x40000000

# Regions iBoot carves out of the top of DRAM and advertises via device-tree
# reg properties. /pram is the panic log buffer: pexpert maps it and reads a
# magic out of it during early boot, so a {0,0} reg makes ml_io_map hand back
# a bogus pointer and the first read data-aborts.
VRAM_BASE, VRAM_SIZE = 0x7f000000, 0x300000   # 640x960x4 rounded up
PRAM_BASE, PRAM_SIZE = 0x7f400000, 0x4000

# Every clock in /cpu0 ships as 0 and iBoot fills them from the PLL setup it
# programmed. timebase-frequency must match the rate the emulated counter at
# 0xbf102000 actually advances at, or the kernel's sense of time is wrong;
# a zero makes rtclock's timebase_callback panic outright.
TIMEBASE_HZ   =  24_000_000     # matches S5L8930X_TIMER_HZ in the machine model
CPU_HZ        = 800_000_000     # A4 in the iPhone 4
BUS_HZ        = 200_000_000
MEM_HZ        = 200_000_000
PERIPH_HZ     =  24_000_000

PANEL_ID = 0xa2c20b10

def walk(b, p, path, out, spans=None):
    hdr = p
    nprops, nkids = struct.unpack_from('<2I', b, p); p += 8
    props = {}
    for _ in range(nprops):
        name_off = p
        name = b[p:p+32].split(b'\0')[0].decode('latin-1'); p += 32
        raw = struct.unpack_from('<I', b, p)[0]; len_off = p; p += 4
        length = raw & 0x7FFFFFFF
        props[name] = (name_off, len_off, p, length)
        p += (length + 3) & ~3
    name = '?'
    if 'name' in props:
        o = props['name'][2]; l = props['name'][3]
        name = b[o:o+l].split(b'\0')[0].decode('latin-1')
    here = f'{path}/{name}'
    out[here] = props
    for _ in range(nkids):
        p = walk(b, p, here, out, spans)
    if spans is not None:
        spans[here] = (hdr, p)
    return p

def encode_node(props, children=()):
    """Serialise a node: props is a list of (name, bytes)."""
    out = struct.pack('<2I', len(props), len(children))
    for name, data in props:
        out += name.encode().ljust(32, b'\0') + struct.pack('<I', len(data))
        out += data + b'\0' * (-len(data) % 4)
    for c in children:
        out += c
    return out

def add_child(b, parent, node):
    """Append an encoded node as the last child of `parent`."""
    nodes, spans = {}, {}
    walk(b, 0, '', nodes, spans)
    hdr, end = spans[parent]
    nprops, nkids = struct.unpack_from('<2I', b, hdr)
    struct.pack_into('<2I', b, hdr, nprops, nkids + 1)
    b[end:end] = node

def u32(*v): return struct.pack(f'<{len(v)}I', *v)
def cstr(t): return t.encode() + b'\0'

# CFI NOR flash (machine model: pflash_cfi02 at 0x8c000000, 1MB, 4KB sectors).
# The n90 keeps effaceable storage on NAND behind the IOP; this kernel also
# carries AppleARMCFIFlashController + AppleEffaceableNOR, so a NOR part with
# an "effaceable,nor" partition gives AppleKeyStore its lockers without the
# NAND stack. Offsets in child `reg` are within the flash.
NOR_DT_BASE, NOR_SIZE = 0x0c000000, 0x100000
# one reg range per effaceable group; the format needs at least two
EFFACEABLE = (0x00000, 0x10000, 0x10000, 0x10000, 0x20000, 0x10000, 0x30000, 0x10000)
NOR_NODE = encode_node([
    ('name', cstr('nor-flash')), ('compatible', cstr('nor-flash,cfi')),
    ('device_type', cstr('nor-flash')),
    ('reg', u32(NOR_DT_BASE, NOR_SIZE)),
    ('#device-bytes', u32(1)), ('#port-devices', u32(1)),
    ('AAPL,phandle', u32(0x7001)),
], [encode_node([
    ('name', cstr('effaceable')), ('compatible', cstr('effaceable,nor')),
    ('device_type', cstr('effaceable')),
    ('reg', u32(*EFFACEABLE)), ('AAPL,phandle', u32(0x7002)),
])])

INSTALL_WINDOW = (64 + 1) << 20     # data window + control page

NAND_READID = bytes.fromhex('98d7943276560000')
NAND_PROPS = {
    '#ce': 4, 'ce-bitmap': 0x0f, '#databus': 1, '#die-ce': 1,
    '#ce-blocks': 4148, '#block-pages': 128, '#page-bytes': 8192,
    '#spare-bytes': 376, 'bbt-format': 1, 'vendor-type': 0x10001,
    'ecc-threshold': 6, 'ecc-correctable': 8,
    'meta-per-logical-page': 12, 'valid-meta-per-logical-page': 10,
    'read-setup-clks': 2, 'read-hold-clks': 2, 'read-dccycle-clks': 1,
    'write-setup-clks': 2, 'write-hold-clks': 2,
}

def set_val(b, props, key, data):
    if key not in props:
        print(f'    ! missing property {key}'); return
    _, _, off, length = props[key]
    if len(data) > length:
        print(f'    ! {key}: {len(data)} > {length} bytes'); return
    # Replace exactly `length` bytes. Slicing by len(data) instead would grow
    # the bytearray whenever data is shorter than the property, shifting every
    # subsequent node and corrupting the tree.
    b[off:off+length] = data + b'\0' * (length - len(data))
    print(f'    {key} <- {data[:16].hex()}')

def rename(b, props, key, newname):
    name_off = props[key][0]
    b[name_off:name_off+32] = newname.encode() + b'\0' * (32 - len(newname))

def disable(b, nodes, path):
    """Blank a node's compatible/name so no driver can match it. Used to bisect
    which driver hangs IOKit: a node nothing matches cannot stall in start()."""
    if path not in nodes:
        print(f'    ! no node {path}'); return
    props = nodes[path]
    for key in ('compatible', 'device_type'):
        if key in props:
            _, _, off, length = props[key]
            b[off:off+length] = b'\0' * length
    print(f'    disabled {path}')

def hide(b, nodes, path):
    """Disable a node and rename it, so neither compatible nor name matching
    (IONameMatch) finds it and IODeviceTree:/<path> lookups fail, as if the
    hardware were absent. The name keeps its length: "baseband" -> "xaseband"."""
    disable(b, nodes, path)
    _, _, off, length = nodes[path]['name']
    b[off] = ord('x')

def main(src, dst, ramdisk=None, kill=(), installer=False, nand=False,
         hidden=()):
    rd_size = os.path.getsize(ramdisk) if ramdisk else 0
    if installer and rd_size:
        # the machine maps the installer window after the RAM disk; md0
        # has to span it (see install_window_init in s5l8930x.c)
        rd_size = -(-rd_size // (1 << 20)) * (1 << 20) + INSTALL_WINDOW
    b = bytearray(open(src, 'rb').read())
    if not nand:
        add_child(b, '/device-tree/arm-io', NOR_NODE)
        print('/arm-io/nor-flash: added (effaceable,nor)')
    dt_size = len(b)
    nodes = {}
    walk(b, 0, '', nodes)

    print('/memory:')
    set_val(b, nodes['/device-tree/memory'], 'reg',
            struct.pack('<2I', DRAM_BASE, DRAM_SIZE))

    print('/pram, /vram:')
    set_val(b, nodes['/device-tree/pram'], 'reg',
            struct.pack('<2I', PRAM_BASE, PRAM_SIZE))
    set_val(b, nodes['/device-tree/vram'], 'reg',
            struct.pack('<2I', VRAM_BASE, VRAM_SIZE))

    print('/cpu0 clocks:')
    cpu = nodes['/device-tree/cpus/cpu0']
    for key, hz in (('timebase-frequency',   TIMEBASE_HZ),
                    ('fixed-frequency',      TIMEBASE_HZ),
                    ('clock-frequency',      CPU_HZ),
                    ('bus-frequency',        BUS_HZ),
                    ('memory-frequency',     MEM_HZ),
                    ('peripheral-frequency', PERIPH_HZ)):
        set_val(b, cpu, key, struct.pack('<I', hz))
    set_val(b, nodes['/device-tree'], 'clock-frequency',
            struct.pack('<I', TIMEBASE_HZ))

    print('/chosen:')
    ch = nodes['/device-tree/chosen']
    set_val(b, ch, 'chip-id',        struct.pack('<I', 0x8930))
    set_val(b, ch, 'board-id',       struct.pack('<I', 0))
    set_val(b, ch, 'debug-enabled',  struct.pack('<I', 1))
    set_val(b, ch, 'production-cert',struct.pack('<I', 1))
    set_val(b, ch, 'random-seed',    os.urandom(2))
    # The kernel prints firmware-version as "iBoot version: ..." during boot;
    # ours was 256 zero bytes, which is how we noticed it was never filled.
    set_val(b, ch, 'firmware-version', b'iBoot-1537.9.55\0')
    set_val(b, ch, 'software-bundle-version', b'10B329\0')
    set_val(b, ch, 'dram-vendor', b'elpida\0')
    # MAC addresses iBoot copies from syscfg. AppleBCMWLANCore refuses to
    # start without one ("unable to obtain MAC address"). QEMU's 52:54:00
    # block; Bluetooth gets the next address, as on real units.
    MAC = bytes.fromhex('525400126901')
    set_val(b, nodes['/device-tree/arm-io/sdio'], 'local-mac-address', MAC)
    set_val(b, nodes['/device-tree/arm-io/uart3/bluetooth'], 'local-mac-address',
            MAC[:5] + bytes([MAC[5] + 1]))
    # iBoot sets system-trusted when it boots an Apple-signed restore ramdisk;
    # IOFlashPartitionSchemeUserClient (NAND partitioning) requires it. Only
    # the installer boot gets it.
    set_val(b, ch, 'system-trusted', struct.pack('<I', 1 if installer else 0))

    # /chosen/nvram-proxy-data is 8 KiB of zeros as shipped; iBoot fills it with
    # the NVRAM read off flash. IODTNVRAM walks it as CHRP partitions, advancing
    # by the length field in each 16-byte header -- and a zero length advances
    # the cursor by nothing, so the walk never terminates. processTopLevel
    # publishes /options as IODTNVRAM *before* it creates any device nubs, so
    # that spin is what stops the whole machine before a single driver matches.
    npd = ch.get('nvram-proxy-data')
    if npd:
        size = npd[3]
        img = bytearray(size)
        hdr = bytearray(16)
        hdr[0] = 0x5a                                   # signature: system
        hdr[2:4] = struct.pack('<H', size // 0x10)      # length in 16-byte blocks
        hdr[4:16] = b'common'.ljust(12, b'\0')
        csum = 0
        for c_ in hdr:                                  # XNU's folding checksum
            t = csum + c_
            if t > 0xff:
                t = (t & 0xff) + 1
            csum = t
        hdr[1] = csum
        img[0:16] = hdr
        set_val(b, ch, 'nvram-proxy-data', bytes(img))
        print(f'    nvram-proxy-data <- 1 partition, {size} bytes, csum {csum:#04x}')
    # iBoot's pinot_init() reads the panel's ID over DSI and publishes it;
    # ApplePinotLCD::start (0x80be48a0) refuses to start on 0, and AppleCLCD
    # then waits forever for the "lcd_enable" function Pinot would register.
    # The kernel only derives the panel class from bits 0x38.
    lcd = nodes['/device-tree/arm-io/mipi-dsim/lcd']
    set_val(b, lcd, 'lcd-panel-id', struct.pack('<I', PANEL_ID))
    set_val(b, lcd, 'raw-panel-id', struct.pack('<4I', PANEL_ID, 0, 0, 0))
    print(f'/arm-io/mipi-dsim/lcd: lcd-panel-id <- {PANEL_ID:#010x}')
    # iBoot fills arm-io's 64-entry clock table from the PLLs it programmed;
    # drivers ask the platform for their clocks by index and give up on 0
    # (AppleS5LFamilyBasebandSPIController::loadConfiguration needs pclk and
    # nclk, and a NULL register map is dereferenced later if it bails).
    set_val(b, nodes['/device-tree/arm-io'], 'clock-frequencies',
            struct.pack('<64I', *([PERIPH_HZ] * 64)))
    # iBoot also publishes the USB PHY reference clock (its clock 14); the
    # platform names it "usbphyclk". At 0, AppleS5L8930XUSBPhy refuses to
    # start ("usbphyclk is invalid"), so the charger's usb_dmonitor function
    # never exists, AppleD1815PMU blocks forever waiting for it while holding
    # its gate, and system sleep can never finish powering the PMU down.
    set_val(b, nodes['/device-tree/arm-io'], 'usbphy-frequency',
            struct.pack('<I', 24000000))
    # iBoot publishes the UI scale for restored/SpringBoard: 2 on retina.
    set_val(b, ch, 'display-scale',  struct.pack('<I', 2))
    # The chip's identity (ECID) is fixed on real hardware, and MobileGestalt
    # derives the UniqueDeviceID from it: keep it the same on every boot.
    set_val(b, ch, 'unique-chip-id', struct.pack('<Q', 0x000012693f0e0001))
    set_val(b, ch, 'die-id',         struct.pack('<Q', 0x0000125400e0f001))

    # --nand: iBoot probes the NAND and fills flash-controller0/disk from its chip
    # table (iBoot.bin +0x434b0: id, blocks/CE, pages/block, page bytes,
    # spare bytes, ECC bits, vendor, dies/CE). We present four CEs of Toshiba
    # 98 D7 94 32 on one bus, a 16 GB iPhone 4. AppleIOPFMI reads #ce,
    # ce-bitmap (bit 8*bus+ce), #databus (bus count) and the timings;
    # IOFlashStorageDevice panics if any geometry property is missing.
    if nand:
        print('/arm-io/flash-controller0/disk:')
        disk = nodes['/device-tree/arm-io/flash-controller0/disk']
        for key, val in NAND_PROPS.items():
            set_val(b, disk, key, struct.pack('<I', val))
        set_val(b, disk, 'device-readid', NAND_READID)
        ids = bytearray(disk['dbg-chipids'][3])
        for ce in range(NAND_PROPS['#ce']):
            ids[8 * ce:8 * ce + 8] = NAND_READID
        set_val(b, disk, 'dbg-chipids', bytes(ids))

    print('/chosen/memory-map:')
    mm = nodes['/device-tree/chosen/memory-map']
    entries = [('DeviceTree', DT_PA, dt_size),
               ('BootArgs',   BA_PA, BA_SIZE)]
    if rd_size:
        entries.append(('RAMDisk', RD_PA, rd_size))
    for slot, (nm, addr, size) in enumerate(entries):
        key = f'MemoryMapReserved-{slot}'
        rename(b, mm, key, nm)
        _, _, off, _ = mm[key]
        b[off:off+8] = struct.pack('<2I', addr, size)
        print(f'    {key} -> {nm} @ {addr:#010x} size {size:#x}')

    if kill:
        print('disabled nodes:')
        for path in kill:
            for full in list(nodes):
                if full.endswith('/' + path):
                    disable(b, nodes, full)

    for path in hidden:
        for full in list(nodes):
            if full.endswith('/' + path):
                hide(b, nodes, full)
                print(f'    hid {full}')

    open(dst, 'wb').write(b)
    print(f'\nwrote {dst} ({len(b)} bytes)')

_args = [a for a in sys.argv[1:] if not a.startswith('--')]
_kill = [k for a in sys.argv[1:] if a.startswith('--kill=')
         for k in a.split('=', 1)[1].split(',') if k]
_hide = [k for a in sys.argv[1:] if a.startswith('--hide=')
         for k in a.split('=', 1)[1].split(',') if k]
main(_args[0], _args[1], _args[2] if len(_args) > 2 else None, _kill,
     '--installer' in sys.argv, '--nand' in sys.argv, _hide)
