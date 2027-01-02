#!/bin/sh
# Holds the Direct3D renderers (rhi/rhi_d3d9.c, rhi/rhi_d3d11.c,
# rhi/rhi_d3d12.c) to the
# software renderer's picture without Windows or a GPU: the core and the
# tests of tools/rhi/test.sh are built for Windows with mingw-w64 and run
# under wine, Direct3D 9 and 11 on DXVK and Direct3D 12 on vkd3d-proton, over a
# Vulkan driver (Mesa's lavapipe works).
#
#    sh tools/rhi/test_d3d.sh [api]...
#
# The apis are those of tools/rhi/host_d3d.c: d3d9, d3d9ff (a device without
# shader model 3, which draws with the fixed-function stage), d3d11, d3d11v1
# (a frontend with version 1 of the Direct3D 11 interface), d3d12. Without
# any, all.
# For each, as in test.sh: tools/rhi/mix_test.c on STATES random VDP2 states
# (default 2000), and the core on the stand-in BIOS for FRAMES frames
# (default 60) at 1x, at 2x and with the Active Area display, its last
# picture against the software renderer's. The host fails a run in which a
# renderer breaks the frontend's interface.
# RHI_TEST_VALIDATION=1 runs Direct3D 12 once more with the Vulkan
# validation layer under vkd3d-proton (vulkan-validationlayers): a resource
# used in a state it is not in shows there as an image in the wrong layout.
#
# Needs x86_64-w64-mingw32-gcc, wine (64-bit), xvfb-run, curl, tar, zstd and
# python3. RHI_D3D_CACHE=<dir> keeps the downloads, the wine prefix and the
# Windows build between runs (default ~/.cache/beetle-saturn-d3d).
# Passing here is no proof for Windows' own Direct3D, which checks more.
if [ -z "${RHI_D3D_DISPLAY:-}" ]; then
   RHI_D3D_DISPLAY=1
   export RHI_D3D_DISPLAY
   exec xvfb-run -a sh "$0" "$@"
fi
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
STATES=${STATES:-2000}
FRAMES=${FRAMES:-60}
CACHE="${RHI_D3D_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/beetle-saturn-d3d}"
DXVK=2.7.1
VKD3D=2.14.1
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$CACHE/build"

if [ ! -f "$CACHE/dxvk-$DXVK/x64/d3d11.dll" ]; then
   curl -sSLf "https://github.com/doitsujin/dxvk/releases/download/v$DXVK/dxvk-$DXVK.tar.gz" | tar xz -C "$CACHE"
fi
if [ ! -f "$CACHE/vkd3d-proton-$VKD3D/x64/d3d12.dll" ]; then
   curl -sSLf "https://github.com/HansKristian-Work/vkd3d-proton/releases/download/v$VKD3D/vkd3d-proton-$VKD3D.tar.zst" |
      tar --zstd -x -C "$CACHE"
fi
WINE="$(command -v wine64 || command -v wine || echo /usr/lib/wine/wine64)"
# (a clean environment: wine 9.0 aborts on some inherited variables)
cat > "$CACHE/wine.sh" <<WEOF
#!/bin/sh
exec env -i HOME="$HOME" PATH=/usr/bin:/bin DISPLAY="\$DISPLAY" XAUTHORITY="\${XAUTHORITY:-}" \\
   WINEPREFIX="$CACHE/prefix" WINEDEBUG=-all WINEDLLOVERRIDES="d3d9,d3d11,dxgi,d3d12,d3d12core=n;mscoree,mshtml=" \\
   \${DXVK_CONFIG:+DXVK_CONFIG="\$DXVK_CONFIG"} \\
   \${VK_ICD_FILENAMES:+VK_ICD_FILENAMES="\$VK_ICD_FILENAMES"} \\
   \${VK_INSTANCE_LAYERS:+VK_INSTANCE_LAYERS="\$VK_INSTANCE_LAYERS"} \\
   \${RHI_TEST_VERBOSE:+RHI_TEST_VERBOSE="\$RHI_TEST_VERBOSE"} \\
   \${RHI_TEST_CONTENT:+RHI_TEST_CONTENT="\$RHI_TEST_CONTENT"} \\
   \${RHI_TEST_EVERY:+RHI_TEST_EVERY="\$RHI_TEST_EVERY"} \\
   \${RHI_TEST_PRESS:+RHI_TEST_PRESS="\$RHI_TEST_PRESS"} \\
   "$WINE" "\$@"
WEOF
chmod +x "$CACHE/wine.sh"
SYSTEM32="$CACHE/prefix/drive_c/windows/system32"
[ -d "$SYSTEM32" ] || "$CACHE/wine.sh" wineboot -i >/dev/null 2>&1 || true
cp "$CACHE/dxvk-$DXVK/x64/d3d9.dll" "$CACHE/dxvk-$DXVK/x64/d3d11.dll" "$CACHE/dxvk-$DXVK/x64/dxgi.dll" \
   "$CACHE/vkd3d-proton-$VKD3D/x64/d3d12.dll" "$CACHE/vkd3d-proton-$VKD3D/x64/d3d12core.dll" "$SYSTEM32/"

# The Windows build, out of tree: its objects have the Linux build's names
BUILD="$CACHE/build"
git ls-files -co --exclude-standard -z | xargs -0 cp -u --parents -t "$BUILD"
TOOLCHAIN="platform=win CC=x86_64-w64-mingw32-gcc CXX=x86_64-w64-mingw32-g++"
# shellcheck disable=SC2086
make -C "$BUILD" -j"$(nproc 2>/dev/null || echo 2)" $TOOLCHAIN >"$WORK/build.log" 2>&1 || { grep -n "error" "$WORK/build.log" | head -20; echo "the Windows core did not build"; exit 1; }
# shellcheck disable=SC2086
config() { make -C "$BUILD" -s --no-print-directory $TOOLCHAIN --eval="rhi_test_config:;@echo \$($1)" rhi_test_config 2>/dev/null; }
OBJECTS=$(config OBJECTS | tr ' ' '\n' | grep -v '/vdp2_render\.o$' | tr '\n' ' ')
FLAGS=$(config CFLAGS)
(
   cd "$BUILD"
   # shellcheck disable=SC2086
   x86_64-w64-mingw32-gcc $FLAGS -w -UNDEBUG tools/rhi/mix_test.c tools/rhi/host_d3d.c $OBJECTS -o "$WORK/mix_test.exe" \
      -static -lstdc++ -lm -ld3d9 -ld3d11 -ld3d12 -ldxguid -lwinmm
   x86_64-w64-mingw32-gcc -O2 -Wall -Ilibretro-common/include tools/rhi/core_test.c tools/rhi/host_d3d.c -o "$WORK/core_test.exe" \
      -ld3d9 -ld3d11 -ld3d12 -ldxguid
   cp mednafen_saturn_libretro.dll "$WORK/"
)
python3 tools/vdp2_slot_bios.py "$WORK/sys" 0

[ $# -gt 0 ] || set -- d3d9 d3d9ff d3d11 d3d11v1 d3d12
fail=0
DXVK_CONFIG=
run() { # run <log> <program> <arguments>: its output, less what wine and the layers say
   log=$1
   shift
   (cd "$WORK" && DXVK_CONFIG="$DXVK_CONFIG" "$CACHE/wine.sh" "$@" 2>"$log") | tr -d '\r' | grep -v -e '^info:' -e '^warn:'
}
picture() { # picture <api> <option>: the hash and size of the last frame
   run "$WORK/core.log" ./core_test.exe mednafen_saturn_libretro.dll sys "$FRAMES" "$1" "$2" | grep -E '^[0-9a-f]{16} ' | cut -d' ' -f1-2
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
   # (DXVK's device is what its configuration says it is)
   DXVK_CONFIG=
   [ "$api" != d3d9ff ] || DXVK_CONFIG="d3d9.shaderModel = 2"
   run "$WORK/mix.log" ./mix_test.exe "$api" "$STATES" > "$WORK/mix.out" || true
   if grep -q "^RHI $api PASS" "$WORK/mix.out" && ! grep -q "^host:" "$WORK/mix.log"; then
      grep "^RHI " "$WORK/mix.out"
   else
      cat "$WORK/mix.out"
      grep -v fixme "$WORK/mix.log" | tail -20
      echo "FAIL $api: the mix test"
      fail=1
   fi
   for lane in $LANES; do
      picture "$api" "$(option $lane)" > "$WORK/$api.$lane"
      if cmp -s "$WORK/$api.$lane" "$WORK/software.$lane" && ! grep -q "^host:" "$WORK/core.log"; then
         echo "ok   $api, $lane: the core's picture is the software renderer's ($(cat "$WORK/$api.$lane"))"
      else
         echo "FAIL $api, $lane: $(cat "$WORK/$api.$lane"), software $(cat "$WORK/software.$lane")"
         grep -v fixme "$WORK/core.log" | tail -20
         fail=1
      fi
   done
   if [ "$api" = d3d12 ] && [ "${RHI_TEST_VALIDATION:-0}" = 1 ]; then
      VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation run "$WORK/layer.log" ./mix_test.exe d3d12 200 > "$WORK/layer.out" || true
      # (a layer older than the driver does not know every structure that
      # vkd3d-proton asks the driver about, and says so: nothing of ours)
      said=$(cat "$WORK/layer.out" "$WORK/layer.log" | grep "Validation Error" | grep -v -c "structure with unknown VkStructureType" || true)
      if grep -q "^RHI d3d12 PASS" "$WORK/layer.out" && [ "$said" = 0 ]; then
         echo "ok   d3d12: the Vulkan validation layer under vkd3d-proton says nothing"
      else
         cat "$WORK/layer.out" "$WORK/layer.log" | grep "Validation Error" | head -n 3 | cut -c1-400
         echo "FAIL d3d12: $said Vulkan validation errors under vkd3d-proton"
         fail=1
      fi
   fi
done
[ "$fail" -eq 0 ] && echo "All Direct3D renderer checks passed."
exit "$fail"
