#!/usr/bin/env python3
"""Write the stand-in Saturn BIOS of tools/sh2_mult_bios.s.

    python3 tools/sh2_mult_bios.py DIR

writes DIR/sega_101.bin and DIR/mpr-17933.bin (the same 512 KiB image)
for RUNNER_SYSDIR.  The program is kept here assembled, so the test needs
no SH toolchain; with sh-elf-as installed, --check reassembles the source
and fails if the two differ.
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
    "d144e0102100e0012100d1436012d2433200890c00092122d141e0012100d141"
    "e0022100de40d342d443a005ea00de3fd340d442df41ea07eb00e50068336c33"
    "6d337d4069436086210f021a3a2c6186201e0009061a3a6c6286222f221f071a"
    "3b7c3bad060a071a3a6c3b7c3765000900094912490260923a0c490649160ba7"
    "491260963b0c0dcf0dcf4dcf060a3a6c061a3b6c00284dcf4dcf4dcf0dcf0009"
    "0dcf0002cb02400e4a0a4b1a0dcf4dcf4dcf000a3a0c001a3b0c0002c9fd400e"
    "6086088f4902491260963a0c60963b0c492249264a1a4b0a072a472a07670028"
    "001a3b0c2bae4a0a000a3a0c3ba54816001a3b0cd1126010660c8411600c4618"
    "260b3a6c1ea01eb175011e521e63af9500090009fffffe922600000051a7e5a7"
    "201000632010001f260001002600020000000250200002502600080006000c00"
    "fffffe12000900090009000900090009123456789abcdef00f1e2d3c4b5a6978"
    "87968776ffff00017fff800000010002deadbeefcafebabe0123456789abcdef"
    "55aa55aa800000007fffffff0000000313579bdf2468ace0f0e1d2c3b4a59687"
    "11111111222222223333333344444444a5a5a5a55a5a5a5a0000ffffffff0000"
    "76543210fedcba9800c0ffeebadf00d50badcafe314159262718281816180339"
    "141421351732050822360679264575138badf00dfaceb00c1badb002d15ea5e0"
    "0defacedb16b00b5c0dedbadabad1dea"
)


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
        src = os.path.join(os.path.dirname(os.path.abspath(__file__)), "sh2_mult_bios.s")
        if assemble(src) != IMAGE:
            print("sh2_mult_bios.py: IMAGE is not sh2_mult_bios.s assembled")
            return 1
        print("sh2_mult_bios.py: IMAGE matches the source")
        return 0
    if len(args) != 1:
        print(__doc__)
        return 2
    os.makedirs(args[0], exist_ok=True)
    image = IMAGE + b"\xff" * (512 * 1024 - len(IMAGE))
    for name in ("sega_101.bin", "mpr-17933.bin"):
        with open(os.path.join(args[0], name), "wb") as f:
            f.write(image)
    return 0


if __name__ == "__main__":
    sys.exit(main())
