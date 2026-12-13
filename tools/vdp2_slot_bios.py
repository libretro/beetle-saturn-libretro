#!/usr/bin/env python3
"""Write the stand-in Saturn BIOS of tools/vdp2_slot_bios.s.

    python3 tools/vdp2_slot_bios.py DIR CASE

writes DIR/sega_101.bin and DIR/mpr-17933.bin (the same 512 KiB image)
for RUNNER_SYSDIR, set to show CASE of the source's table.  The program
is kept here assembled, so the test needs no SH toolchain; with sh-elf-as
installed, --check reassembles the source and fails if the two differ.
"""
import os
import shutil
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
    "d129e0102100e0012100d028600240084008de273e0cdd2761d3e2484200e000"
    "2101710242108bfbd123601540118b0362150d25aff9000985e181d885e281d9"
    "85e381dc85e481ddd11ce000933e943ee20142186503254921517102303c4210"
    "8bf8d117e50085e5b00a000985e6b007000960e12d01d113d0132102affe0009"
    "6603460846003608e201421863533368e404441821307101730744108bfa750d"
    "42108bf3000b0009fffffe9200000010000001fc25f80000000001d025f00000"
    "25e00000260001005644503201017fff0014ffff0016ffff001cffff001effff"
    "002001010028001e0074009000780001007c000100f80007ffff0009800244ff"
    "ffff44ffffff000000000000800244ffffffff44ffff0000000800008002ff44"
    "ffff44ffffff000800000000800244fffffff44fffff0000000400008002ff44"
    "ffffff44ffff000000000000800244ffffff44ffffff000000080000800144ff"
    "ffff44ffffff000000000000800144ffffffffff44ff000800000000800144ff"
    "ffffff44ffff000000080000"
)

CASE_AT = 0x10      # test_case, a long
CASES_AT = 0x1FC    # cases, 16 bytes each, to the image's end


def assemble(src):
    tmp = tempfile.mkdtemp()
    try:
        obj = os.path.join(tmp, "b.o")
        out = os.path.join(tmp, "b.bin")
        subprocess.check_call(["sh-elf-as", "-big", "-o", obj, src])
        subprocess.check_call(["sh-elf-objcopy", "-O", "binary", obj, out])
        with open(out, "rb") as f:
            return f.read()
    finally:
        shutil.rmtree(tmp)


def main():
    args = sys.argv[1:]
    if args and args[0] == "--check":
        src = os.path.join(os.path.dirname(os.path.abspath(__file__)), "vdp2_slot_bios.s")
        if assemble(src) != IMAGE:
            print("vdp2_slot_bios.py: IMAGE is not vdp2_slot_bios.s assembled")
            return 1
        print("vdp2_slot_bios.py: IMAGE matches the source")
        return 0
    cases = (len(IMAGE) - CASES_AT) // 16
    if len(args) != 2 or not args[1].isdigit() or int(args[1]) >= cases:
        print(__doc__)
        print("CASE is 0 to %d." % (cases - 1))
        return 2
    os.makedirs(args[0], exist_ok=True)
    image = bytearray(IMAGE + b"\xff" * (512 * 1024 - len(IMAGE)))
    image[CASE_AT:CASE_AT + 4] = int(args[1]).to_bytes(4, "big")
    for name in ("sega_101.bin", "mpr-17933.bin"):
        with open(os.path.join(args[0], name), "wb") as f:
            f.write(image)
    return 0


if __name__ == "__main__":
    sys.exit(main())
