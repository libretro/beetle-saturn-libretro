#!/usr/bin/env python3
"""Write the stand-in Saturn BIOS of tools/vdp2_slot_bios.s.

    python3 tools/vdp2_slot_bios.py DIR CASE

writes DIR/sega_101.bin and DIR/mpr-17933.bin (the same 512 KiB image)
for RUNNER_SYSDIR, set to show CASE of the source's table.  The program
is kept here assembled, so the test needs no SH toolchain; with sh-elf-as
(or sh4-linux-gnu-as) installed, --check reassembles the source and fails if the two differ.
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
    "d12ce0102100e0012100d02b600240084008de2a3e0cdd2a61d3e2484200e000"
    "2101710242108bfbd126601540118b0362150d25aff9000985e181d885e281d9"
    "85e381dc85e481dd85e72008890281de904481d7d11ce000933e943ee2014218"
    "6503254921517102303c42108bf8d117e50085e5b00a000985e6b007000960e1"
    "2d01d113d0132102affe00096603460846003608e201421863533368e4044418"
    "21307101730744108bfa750d42108bf3000b0009fffffe92000000100000020c"
    "25f80000000001e025f0000025e00000260001005644503201017fff02000009"
    "0014ffff0016ffff001cffff001effff002001010028001e0074009000780001"
    "007c000100f80007ffff0009800244ffffff44ffffff000000000000800244ff"
    "ffffff44ffff0000000800008002ff44ffff44ffffff000800000000800244ff"
    "fffff44fffff0000000400008002ff44ffffff44ffff000000000000800244ff"
    "ffff44ffffff000000080000800144ffffff44ffffff000000000000800144ff"
    "ffffffff44ff000000000000800144ffffffff44ffff0000000000008002ffff"
    "ffff44ffffff0000000044ff8002ffffffffff44ffff0000000044ff"
)

CASE_AT = 0x10      # test_case, a long
CASES_AT = 0x20C    # cases, 16 bytes each, to the image's end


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
