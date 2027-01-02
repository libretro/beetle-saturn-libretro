#!/bin/sh
# Holds the hardware renderers (rhi/) to the software renderer's picture, with
# no GPU, BIOS or content:
#
#    sh tools/rhi/test.sh [api]...
#
# The apis are those of tools/rhi/host.h: gl (OpenGL 3.3, which mixes), gl4
# (OpenGL 4.5, which mixes from a mapped buffer), gl2, glarb and gl1 (the
# tiers that show the software renderer's frames), vulkan. Without
# any, all that are installed are run. They draw with Mesa's software
# rasterizers: the packages are libosmesa6-dev for OpenGL, and
# libvulkan-dev and mesa-vulkan-drivers for Vulkan.
# RHI_TEST_VALIDATION=1 runs Vulkan under its validation layer
# (vulkan-validationlayers), and fails on anything the layer says.
#
# For each api:
#  - tools/rhi/mix_test.c: VDP2 in STATES random states (default 2000), every
#    pixel of the backend's picture against the software mix.
#  - tools/rhi/core_test.c: the core itself on the stand-in BIOS of
#    tools/vdp2_slot_bios.py for FRAMES frames (default 60), at 1x, at 2x and
#    with the Active Area display, its last picture against the software
#    renderer's.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
STATES=${STATES:-2000}
FRAMES=${FRAMES:-60}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

make -j"$(nproc 2>/dev/null || echo 2)" >"$WORK/build.log" 2>&1 || { cat "$WORK/build.log"; exit 1; }
config() { make -s --no-print-directory --eval="rhi_test_config:;@echo \$($1)" rhi_test_config; }
OBJECTS=$(config OBJECTS | tr ' ' '\n' | grep -v '/vdp2_render\.o$' | tr '\n' ' ')
FLAGS=$(config CFLAGS)

HOSTS="tools/rhi/host_gl.c"
LIBS="-lOSMesa"
ALL="gl gl4 gl2 glarb gl1"
if [ -f tools/rhi/host_vulkan.c ] && echo "$FLAGS" | grep -q RHI_VULKAN; then
   HOSTS="$HOSTS tools/rhi/host_vulkan.c"
   LIBS="$LIBS -lvulkan"
   FLAGS="$FLAGS -DHOST_VULKAN"
   ALL="$ALL vulkan"
fi
[ $# -gt 0 ] || set -- $ALL

# shellcheck disable=SC2086
${CC:-cc} $FLAGS -UNDEBUG tools/rhi/mix_test.c $HOSTS $OBJECTS -o "$WORK/mix_test" -pthread -lm -lstdc++ $LIBS
# shellcheck disable=SC2086
${CC:-cc} -O2 $(echo "$FLAGS" | tr ' ' '\n' | grep -e '^-I' -e '^-DHOST_' | tr '\n' ' ') tools/rhi/core_test.c $HOSTS -o "$WORK/core_test" -ldl $LIBS
${CC:-cc} -O2 -shared -fPIC tools/faketime.c -o "$WORK/faketime.so"
python3 tools/vdp2_slot_bios.py "$WORK/sys" 0

fail=0
picture() { # picture <api> <option>: the hash and size of the last frame
   LD_PRELOAD="$WORK/faketime.so" "$WORK/core_test" ./mednafen_saturn_libretro.so "$WORK/sys" "$FRAMES" "$1" "$2" 2>"$WORK/core.log" | cut -d' ' -f1-2
}
option() { # option <lane>: the core option of a lane
   case "$1" in
      active) echo "beetle_saturn_display_area=active" ;;
      *)      echo "beetle_saturn_internal_resolution=$1" ;;
   esac
}
LANES="1x 2x active"
for lane in $LANES; do
   picture software "$(option $lane)" > "$WORK/software.$lane"
   [ -s "$WORK/software.$lane" ] || { echo "FAIL: the software renderer showed nothing ($lane)"; cat "$WORK/core.log"; exit 1; }
done

for api in "$@"; do
   "$WORK/mix_test" "$api" "$STATES" || fail=1
   for lane in $LANES; do
      picture "$api" "$(option $lane)" > "$WORK/$api.$lane"
      if cmp -s "$WORK/$api.$lane" "$WORK/software.$lane"; then
         echo "ok   $api, $lane: the core's picture is the software renderer's ($(cat "$WORK/$api.$lane"))"
      else
         echo "FAIL $api, $lane: $(cat "$WORK/$api.$lane"), software $(cat "$WORK/software.$lane")"
         cat "$WORK/core.log"
         fail=1
      fi
   done
done
[ "$fail" -eq 0 ] && echo "All hardware renderer checks passed."
exit "$fail"
