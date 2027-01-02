#!/bin/sh
# Holds the Metal renderer (rhi/rhi_metal.c) to the software renderer's
# picture without a Mac: the core is built on Linux against stand-in runtime
# headers (tools/rhi/metal/include) and run on tools/rhi/host_metal.c, a
# stand-in for the Objective-C runtime and the Metal it uses that runs the
# AIR of rhi/shaders/air.h as this machine's code
# (tools/rhi/metal/air_native.py).
#
#    sh tools/rhi/test_metal.sh
#
# As in test.sh: tools/rhi/mix_test.c on STATES random VDP2 states (default
# 2000), and the core on the stand-in BIOS for FRAMES frames (default 60) at
# 1x, at 2x and with the Active Area display, its last picture against the
# software renderer's. The host fails a run in which the renderer breaks
# what Metal asks of its caller (host_metal.c lists it).
# RHI_TEST_SANITIZE=1 builds the stand-in, the renderer and the mix test with
# AddressSanitizer and UndefinedBehaviorSanitizer.
#
# Needs cc, clang and llvm-dis of LLVM 15 or later (CLANG, LLVM_DIS), python3
# and make; x86-64 only. RHI_METAL_CACHE=<dir> keeps the build between runs
# (default ~/.cache/beetle-saturn-metal).
# Passing here is no proof for a Mac: whether Apple's Metal takes the AIR,
# and what its compiler makes of it, only shows there.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
STATES=${STATES:-2000}
FRAMES=${FRAMES:-60}
CACHE="${RHI_METAL_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/beetle-saturn-metal}"
CLANG="${CLANG:-clang}"
LLVM_DIS="${LLVM_DIS:-$(command -v llvm-dis || ls /usr/bin/llvm-dis-* 2>/dev/null | sort -V | tail -n 1)}"
export LLVM_DIS
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
SANITIZE=
[ "${RHI_TEST_SANITIZE:-0}" != 1 ] || SANITIZE="-fsanitize=address,undefined -fno-sanitize=shift -g"
export ASAN_OPTIONS=detect_leaks=0

# The stand-in, with the shaders as this machine's code: a library, which
# the core is linked with in libobjc's place
mkdir -p "$WORK/shaders" "$CACHE/host"
python3 tools/rhi/metal/air_native.py rhi/shaders/air.h "$WORK/shaders"
for source in "$WORK"/shaders/*.ll; do
   "$CLANG" -O2 -fPIC -Wno-override-module -c "$source" -o "$source.o"
done
# shellcheck disable=SC2086
cc -O2 -g -Wall -Wextra -fPIC -shared $SANITIZE -Ilibretro-common/include -Irhi -Itools/rhi -Itools/rhi/metal \
   tools/rhi/host_metal.c "$WORK/shaders/air_native.c" "$WORK"/shaders/*.ll.o -o "$CACHE/host/librhimetalhost.so" -lm

# The core with the Metal renderer, out of tree: its objects have the usual
# build's names
BUILD="$CACHE/build"
mkdir -p "$BUILD"
git ls-files -co --exclude-standard -z | xargs -0 cp -u --parents -t "$BUILD"
HOST="-L$CACHE/host -lrhimetalhost -Wl,-rpath,$CACHE/host"
OPTIONS="RHI_METAL=1 RHI_OPENGL=0 RHI_VULKAN=0 METAL_HEADERS=$BUILD/tools/rhi/metal/include"
export METAL_LIBS="$HOST"
# shellcheck disable=SC2086
make -C "$BUILD" -j"$(nproc 2>/dev/null || echo 2)" $OPTIONS >"$WORK/build.log" 2>&1 || { grep -n "error" "$WORK/build.log" | head -20; echo "the core did not build with the Metal renderer"; exit 1; }
# shellcheck disable=SC2086
config() { make -C "$BUILD" -s --no-print-directory $OPTIONS --eval="rhi_test_config:;@echo \$($1)" rhi_test_config 2>/dev/null; }
OBJECTS=$(config OBJECTS | tr ' ' '\n' | grep -v -e '/vdp2_render\.o$' -e '/rhi_metal\.o$' | tr '\n' ' ')
FLAGS=$(config CFLAGS)
(
   cd "$BUILD"
   # shellcheck disable=SC2086
   cc $FLAGS -w -UNDEBUG $SANITIZE tools/rhi/mix_test.c rhi/rhi_metal.c $OBJECTS -o "$WORK/mix_test" $HOST -pthread -lm -lstdc++
   # shellcheck disable=SC2086
   cc -O2 -Wall -Ilibretro-common/include tools/rhi/core_test.c -o "$WORK/core_test" $HOST -ldl -lm
   cc -O2 -shared -fPIC tools/faketime.c -o "$WORK/faketime.so"
   cp mednafen_saturn_libretro.so "$WORK/"
)
python3 tools/vdp2_slot_bios.py "$WORK/sys" 0

picture() { # picture <api> <option>: the hash and size of the last frame
   LD_PRELOAD="$WORK/faketime.so" "$WORK/core_test" "$WORK/mednafen_saturn_libretro.so" "$WORK/sys" "$FRAMES" "$1" "$2" 2>"$WORK/core.log" |
      grep -E '^[0-9a-f]{16} ' | cut -d' ' -f1-2
}
option() { # option <lane>: the core option of a lane
   case "$1" in
      active) echo "beetle_saturn_display_area=active" ;;
      *)      echo "beetle_saturn_internal_resolution=$1" ;;
   esac
}
fail=0
"$WORK/mix_test" metal "$STATES" > "$WORK/mix.out" 2>"$WORK/mix.log" || true
if grep -q "^RHI metal PASS" "$WORK/mix.out" && ! grep -q "^host:" "$WORK/mix.log"; then
   grep "^RHI " "$WORK/mix.out"
else
   cat "$WORK/mix.out"
   tail -n 20 "$WORK/mix.log"
   echo "FAIL metal: the mix test"
   fail=1
fi
for lane in 1x 2x active; do
   picture software "$(option $lane)" > "$WORK/software.$lane"
   [ -s "$WORK/software.$lane" ] || { echo "FAIL: the software renderer showed nothing ($lane)"; cat "$WORK/core.log"; exit 1; }
   picture metal "$(option $lane)" > "$WORK/metal.$lane"
   if cmp -s "$WORK/metal.$lane" "$WORK/software.$lane" && ! grep -q "^host:" "$WORK/core.log"; then
      echo "ok   metal, $lane: the core's picture is the software renderer's ($(cat "$WORK/metal.$lane"))"
   else
      echo "FAIL metal, $lane: $(cat "$WORK/metal.$lane"), software $(cat "$WORK/software.$lane")"
      tail -n 20 "$WORK/core.log"
      fail=1
   fi
done
[ "$fail" -eq 0 ] && echo "All Metal renderer checks passed."
exit "$fail"
