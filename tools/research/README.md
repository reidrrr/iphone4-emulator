# Research tools

The scripts used to study the firmware while building the emulator: parsers for
the dyld shared cache, the kernelcache and Apple's device tree, a
disassembler that follows references, and decoders for panics and stackshots.
Running the emulator doesn't need them.

They need `capstone` (`work/venv/bin/pip install capstone`), your own unpacked
firmware (`./setup.sh firmware IPSW`), and the root filesystem mounted where
they look for it:

    mkdir -p work/firmware/rootfs work/symbols
    hdiutil attach -readonly -nobrowse -mountpoint work/firmware/rootfs work/firmware/rootfs.img

`khronos/` holds the Khronos Group's OpenGL ES headers, under their own licence
(see the top of each file). `gen_emugl.py` reads them to generate
`qemu/src/hw/arm/emugl-gen.inc`.
