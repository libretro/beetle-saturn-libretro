#!/bin/sh
# VDP2 cycle pattern slot test, no BIOS or content needed.
#
#   sh tools/vdp2_slot_test.sh [FRAMES]
#
# Boots tools/vdp2_slot_bios.s in place of the BIOS, once a case.  It shows
# an NBG0 bitmap of 256 colours whose upper half is VRAM-A's and whose
# lower half is VRAM-B's.  A bank whose bitmap reads sit in later slots of
# the VRAM cycle pattern than the layer's first reads fetches ahead along
# the line, 4 pixels a slot, so each case writes that bank's lines as many
# bytes further on and must show its control's picture, the same bitmap
# written plainly and read in T0 T1 in both banks:
#
#  - at 640 wide: VRAM-B read in T2 T3 (Capcom Generation 5's gallery),
#    VRAM-A read in T2 T3, VRAM-B read in T1 T2, and both read in T2 T3,
#    where neither fetches ahead.
#  - at 640 wide with VRAM-B split and VRAM-A not read: B0 read in T2 T3
#    and B1 in T0 T1, halves of one chip, so B0 reads in place (3D
#    Baseball's nameplates), against B0 and B1 both read in T0 T1.
#  - at 352 wide, where the cycle runs T4 to T7 and then T0 to T3: VRAM-B
#    read in T4 T5 and in T2 T3, both reading in place, as the low-res
#    modes do not fetch ahead.
#
# The control with VRAM-B's lines written 8 bytes on must show another
# picture, so the comparison sees the shift.  FRAMES frames a case
# (default 60), the last one compared.
set -e
FRAMES=${1:-60}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
WORK=${TMPDIR:-/tmp}/vdp2_slot_test.$$
mkdir -p "$WORK"
trap 'rm -rf "$WORK"' EXIT

${CC:-cc} -O2 -Ilibretro-common/include tools/headless_runner.c -o "$WORK/runner" -ldl
${CC:-cc} -O2 -shared -fPIC tools/faketime.c -o "$WORK/faketime.so"
make -j"$(nproc 2>/dev/null || echo 2)" >"$WORK/build.log" 2>&1 || { cat "$WORK/build.log"; exit 1; }

fail=0
run() # CASE: its last frame's size and hash to $WORK/CASE.pic
{
   python3 tools/vdp2_slot_bios.py "$WORK/sys" "$1"
   env RUNNER_SYSDIR="$WORK/sys" LD_PRELOAD="$WORK/faketime.so" \
      RUNNER_FRAME_HASH=1 RUNNER_RAM_WORDS=100100:1 \
      "$WORK/runner" ./mednafen_saturn_libretro.so /nonexistent "$FRAMES" \
      2>/dev/null >"$WORK/$1.all" || true
   grep "^frame" "$WORK/$1.all" | grep -v dupe | tail -n 2 | awk '{print $3, $4}' >"$WORK/$1.last"
   tail -n 1 "$WORK/$1.last" >"$WORK/$1.pic"
   if ! grep -q "^ram 100100 56445032" "$WORK/$1.all"; then
      echo "FAIL case $1: the program did not finish (core did not run?)"; fail=1
   elif [ "$(sort -u "$WORK/$1.last" | wc -l)" -ne 1 ]; then
      echo "FAIL case $1: the picture still changes at frame $FRAMES"; fail=1
   fi
}
same() # CASE, its control, what it is
{
   if cmp -s "$WORK/$1.pic" "$WORK/$2.pic"; then
      echo "ok   case $1 == $2: $3"
   else
      echo "FAIL case $1 != $2: $3"; fail=1
   fi
}

for c in 0 1 2 3 4 5 6 7 8 9 10; do
   run $c
done

same 1 0 "640, VRAM-B in T2 T3 fetches 8 pixels ahead"
same 2 0 "640, VRAM-A in T2 T3 fetches 8 pixels ahead"
same 3 0 "640, VRAM-B in T1 T2 fetches 4 pixels ahead"
same 4 0 "640, both in T2 T3 fetch in place"
same 7 6 "352, VRAM-B in T4 T5, both read in place"
same 8 6 "352, VRAM-B in T2 T3, both read in place"
same 10 9 "640, B0 in T2 T3 and B1 in T0 T1, one chip, read in place"
if cmp -s "$WORK/5.pic" "$WORK/0.pic"; then
   echo "FAIL case 5 == 0: lines written 8 bytes on show the same picture"; fail=1
else
   echo "ok   case 5 != 0: lines written 8 bytes on show another picture"
fi

[ $fail = 0 ] && echo "vdp2_slot_test: PASS" || { echo "vdp2_slot_test: FAIL"; exit 1; }
