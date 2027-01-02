#!/bin/sh
# Cartridge ID and ROM cart test, no BIOS or content needed.
#
#   sh tools/cart_rom_test.sh
#
# Boots tools/cart_rom_bios.s in place of the BIOS, once a case, and
# checks what it read from the cartridge slot:
#
#  - no cart: the ID reads 0xFF.
#  - the Test Cartridge without its ROM: the ID reads 0xC0, no ROM.
#  - the Test Cartridge with its ROM: ID 0xC0, and the 512 KiB ROM shows
#    again every 512 KiB, to data reads and to code run from it.
#  - the Test Cartridge with a ROM file cut short: as without the ROM.
#  - The King of Fighters '95 cart: no ID, and its 2 MiB ROM is read over
#    its whole length, not folded to 512 KiB.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
WORK=${TMPDIR:-/tmp}/cart_rom_test.$$
mkdir -p "$WORK"
trap 'rm -rf "$WORK"' EXIT

${CC:-cc} -O2 -Ilibretro-common/include tools/headless_runner.c -o "$WORK/runner" -ldl
${CC:-cc} -O2 -shared -fPIC tools/faketime.c -o "$WORK/faketime.so"
make -j"$(nproc 2>/dev/null || echo 2)" >"$WORK/build.log" 2>&1 || { cat "$WORK/build.log"; exit 1; }

fail=0
check() # NAME, cart option, ROMs to write, then the nine longs expected
{
   name=$1; opt=$2; roms=$3; shift 3
   python3 tools/cart_rom_bios.py "$WORK/$name" $roms
   env RUNNER_SYSDIR="$WORK/$name" LD_PRELOAD="$WORK/faketime.so" \
      RUNNER_RAM_WORDS=100100:9 \
      "$WORK/runner" ./mednafen_saturn_libretro.so /nonexistent 10 \
      "beetle_saturn_cart=$opt" 2>/dev/null | grep "^ram" | awk '{print $3}' | tr '\n' ' ' >"$WORK/$name.got" || true
   if [ "$(cat "$WORK/$name.got")" = "$* " ]; then
      echo "ok   $name"
   else
      echo "FAIL $name: read $(cat "$WORK/$name.got")"
      echo "     expected $*"; fail=1
   fi
}

#                                                 done     ID word  ID byte  ROM      +512K    512K-4   2M-4     call     call+512K
check none  "None"                     ""         43415254 0000ffff 000000ff ffffffff ffffffff ffffffff ffffffff 00000000 00000000
check id    "Test Cartridge"           ""         43415254 000000c0 000000c0 ffffffff ffffffff ffffffff ffffffff 00000000 00000000
check test  "Test Cartridge"           "test"     43415254 000000c0 000000c0 524f4d21 524f4d21 454e4408 454e4408 0000005a 0000005a
check short "Test Cartridge"           "short"    43415254 000000c0 000000c0 ffffffff ffffffff ffffffff ffffffff 00000000 00000000
check kof95 "The King of Fighters '95" "kof95"    43415254 0000ffff 000000ff 524f4d21 4b4f4621 ffffffff 454e4420 00000011 00000022

[ $fail = 0 ] && echo "cart_rom_test: PASS" || { echo "cart_rom_test: FAIL"; exit 1; }
