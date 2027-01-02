#!/bin/sh
# Mission Stick regression test (input.c, input_mission.h,
# mednafen/ss/smpc_iodevice.c).
#
#   sh tools/mission_stick_test.sh              under ASan + UBSan
#   MINGW=1 sh tools/mission_stick_test.sh      also mingw-w64 under Wine
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
WORK=${TMPDIR:-/tmp}/mission_stick.$$
mkdir -p "$WORK"
trap 'rm -rf "${WORK:?}"' EXIT

SRC="tools/mission_stick_test.c input.c"
FLAGS="-std=gnu99 -O1 -g -Wall -I. -Ilibretro-common/include -Imednafen"
# Sanitizer shadow ranges can collide with the 32-bit mmap randomisation
# of current kernels, as on GitHub's ubuntu-24.04 runners
NORAND=
setarch "$(uname -m)" -R true 2>/dev/null && NORAND="setarch $(uname -m) -R"

${CC:-cc} $FLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined \
   -o "$WORK/t" $SRC
$NORAND "$WORK/t"

if [ -n "$MINGW" ]; then
   # Wine makes a prefix only under a directory the user owns
   WINEPREFIX=${WINEPREFIX:-$WORK/wineprefix}
   export WINEPREFIX
   x86_64-w64-mingw32-gcc $FLAGS -o "$WORK/t.exe" $SRC -static
   ( cd "$WORK" && WINEDEBUG=-all timeout 120 wine ./t.exe )
fi
