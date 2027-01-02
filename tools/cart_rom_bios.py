#!/usr/bin/env python3
"""Write the stand-in Saturn BIOS of tools/cart_rom_bios.s and cart ROMs.

    python3 tools/cart_rom_bios.py DIR [ROM...]

writes DIR/sega_101.bin and DIR/mpr-17933.bin (the same 512 KiB image)
for RUNNER_SYSDIR, and the cart ROMs named:

    test    Sega Saturn Test Menu V1.0f.bin, 512 KiB
    short   the same, cut to 256 KiB
    kof95   mpr-18811-mx.ic1, 2 MiB

Each ROM starts with the long the program looks for, has a routine at
0x100 and another long in its last four bytes; the 2 MiB one also has a
second long at 0x80000 and a second routine at 0x80100, where a 512 KiB
ROM shows its start again.  The program is kept here assembled, so the
test needs no SH toolchain; with sh-elf-as (or sh4-linux-gnu-as)
installed, --check reassembles the source and fails if the two differ.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

IMAGE = bytes.fromhex(
    "0000010006100000000001000610000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "d413d1146011600d14018411600c1402d11165121453d11160121404d1106012"
    "1405d11060121406e600e700d00e35008b07d10e410b00096603d10d410b0009"
    "670314671478d00b2402affe000900090600010024fffffe2200000022080000"
    "2207fffc221ffffc524f4d21020001000208010043415254"
)

SIG = 0x524F4D21


def tool(name):
    for prefix in ("sh-elf-", "sh4-linux-gnu-"):
        if shutil.which(prefix + name):
            return prefix + name
    return "sh-elf-" + name


def assemble(src):
    tmp = tempfile.mkdtemp()
    try:
        obj = os.path.join(tmp, "b.o")
        out = os.path.join(tmp, "b.bin")
        subprocess.check_call([tool("as"), "-big", "-o", obj, src])
        subprocess.check_call([tool("objcopy"), "-O", "binary", obj, out])
        with open(out, "rb") as f:
            return f.read()
    finally:
        shutil.rmtree(tmp)


def routine(value):
    """rts, with mov #value,r0 in its delay slot"""
    return struct.pack(">HH", 0x000B, 0xE000 | value)


def rom(size):
    image = bytearray(b"\xff" * size)
    image[0:4] = struct.pack(">L", SIG)
    image[0x100:0x104] = routine(0x5A if size == 0x80000 else 0x11)
    if size > 0x80000:
        image[0x80000:0x80004] = struct.pack(">L", 0x4B4F4621)
        image[0x80100:0x80104] = routine(0x22)
    image[size - 4:size] = struct.pack(">L", 0x454E4400 | (size >> 16))
    return bytes(image)


ROMS = {
    "test": ("Sega Saturn Test Menu V1.0f.bin", lambda: rom(0x80000)),
    "short": ("Sega Saturn Test Menu V1.0f.bin", lambda: rom(0x80000)[:0x40000]),
    "kof95": ("mpr-18811-mx.ic1", lambda: rom(0x200000)),
}


def main():
    args = sys.argv[1:]
    if args and args[0] == "--check":
        src = os.path.join(os.path.dirname(os.path.abspath(__file__)), "cart_rom_bios.s")
        if assemble(src) != IMAGE:
            print("cart_rom_bios.py: IMAGE is not cart_rom_bios.s assembled")
            return 1
        print("cart_rom_bios.py: IMAGE matches the source")
        return 0
    if not args or any(name not in ROMS for name in args[1:]):
        print(__doc__)
        return 2
    os.makedirs(args[0], exist_ok=True)
    image = IMAGE + b"\xff" * (512 * 1024 - len(IMAGE))
    for name in ("sega_101.bin", "mpr-17933.bin"):
        with open(os.path.join(args[0], name), "wb") as f:
            f.write(image)
    for name in args[1:]:
        with open(os.path.join(args[0], ROMS[name][0]), "wb") as f:
            f.write(ROMS[name][1]())
    return 0


if __name__ == "__main__":
    sys.exit(main())
