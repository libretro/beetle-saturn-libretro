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
    "d15fe0102100e0012100d15e6012d25e3200890c00092122d15ce0012100d15c"
    "e0022100de5bd35dd45ea005ea00de5ad35bd45ddf5cea07eb00e50068336c33"
    "6d337d4069436086210f021a3a2c6186201e0009061a3a6c6286222f221f071a"
    "3b7c3bad060a071a3a6c3b7c3765000900094912490260923a0c490649160ba7"
    "491260963b0c0dcf0dcf4dcf060a3a6c061a3b6c00284dcf4dcf4dcf0dcf0009"
    "0dcf0002cb02400e4a0a4b1a0dcf4dcf4dcf000a3a0c001a3b0c0002c9fd400e"
    "6086088f4902491260963a0c60963b0c492249264a1a4b0a072a472a07670028"
    "001a3b0c2bae4a0a000a3a0c3ba54816001a3b0c3bad001a61823a1c3bad001a"
    "29063bad001a61963b1c3bad001a29067904d02701022f162f06002b00090009"
    "d02401022f162f06002b0009d12260b3cb01210211a1501162823a0c3b2c6080"
    "88128b007b018481c80189007a010009608088008b007b018483c80189007a01"
    "d1126010660c8411600c4618260b3a6c1ea01eb175011e521e63af5f00090009"
    "fffffe922600000051a7e5a7201000632010001f2600010026000200000002c0"
    "200002c02600080006000c00fffffe120000021e0000022cffffff0000090009"
    "123456789abcdef00f1e2d3c4b5a697887968776ffff00017fff800000010002"
    "deadbeefcafebabe0123456789abcdef55aa55aa800000007fffffff00000003"
    "13579bdf2468ace0f0e1d2c3b4a5968711111111222222223333333344444444"
    "a5a5a5a55a5a5a5a0000ffffffff000076543210fedcba9800c0ffeebadf00d5"
    "0badcafe31415926271828181618033914142135173205082236067926457513"
    "8badf00dfaceb00c1badb002d15ea5e00defacedb16b00b5c0dedbadabad1dea"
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
