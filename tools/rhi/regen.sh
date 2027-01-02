#!/bin/sh
# Writes the shader headers of rhi/shaders from the GLSL there: SPIR-V for
# Vulkan, GLSL 3.30 and GLSL ES 3.00 text for OpenGL, shader model 4.0
# bytecode for Direct3D 11, DXIL for Direct3D 12 and Metal libraries (AIR)
# for macOS and for iOS and tvOS; and the shader model 3
# bytecode of Direct3D 9 from the assembly there. rslc of RetroArch's
# libretro-common makes all of them, so the core has no shader compiler in it
# and none is needed to build it.
#
#    RSLC_DIR=<RetroArch>/libretro-common sh tools/rhi/regen.sh [check]
#
# With check nothing is written: it fails when a header is not what the GLSL
# makes. Where spirv-val is installed, the SPIR-V is validated.
set -eu
cd "$(dirname "$0")/../.."
: "${RSLC_DIR:?set RSLC_DIR to the libretro-common of a RetroArch checkout}"
OUT=rhi/shaders
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
${CC:-cc} -O1 -w -DRSLC_EXTENDED -DRSLC_AIR -ffunction-sections -Wl,--gc-sections \
   -I"$RSLC_DIR/include" -I"$RSLC_DIR/gfx/shaders" -o "$TMP/rslc_gen" \
   tools/rhi/rslc_gen.c "$RSLC_DIR"/gfx/shaders/rslc_front.c "$RSLC_DIR"/gfx/shaders/rslc_ir.c \
   "$RSLC_DIR"/gfx/shaders/rslc_emit.c "$RSLC_DIR"/gfx/shaders/rslc_dxbc.c "$RSLC_DIR"/gfx/shaders/rslc_dxil.c \
   "$RSLC_DIR"/gfx/shaders/rslc_air.c "$RSLC_DIR"/hash/lrc_hash.c "$RSLC_DIR"/features/features_cpu.c -lm

SOURCES="$OUT/quad.vert $OUT/mix.frag $OUT/blit.frag"
"$TMP/rslc_gen" spirv "$TMP/spirv.h" $SOURCES
{
   "$TMP/rslc_gen" glsl330 "$TMP/glsl330.h" $SOURCES
   "$TMP/rslc_gen" glsles300 "$TMP/glsles300.h" $SOURCES
   cat "$TMP/glsl330.h"
   sed 1d "$TMP/glsles300.h"
} > "$TMP/glsl.h"

"$TMP/rslc_gen" dxbc "$TMP/dxbc.h" $SOURCES
"$TMP/rslc_gen" dxil "$TMP/dxil.h" $SOURCES
{
   "$TMP/rslc_gen" air_macos "$TMP/air_macos.h" $SOURCES
   "$TMP/rslc_gen" air_ios "$TMP/air_ios.h" $SOURCES
   cat "$TMP/air_macos.h"
   tail -n +2 "$TMP/air_ios.h"
} > "$TMP/air.h"

# Direct3D 9 has its own assembly, and an assembler here
${CC:-cc} -std=c89 -pedantic -O1 -o "$TMP/d3d9_asm" tools/rhi/d3d9_asm.c
"$TMP/d3d9_asm" "$TMP/d3d9.h" blit="$OUT/blit.ps.asm"

for header in spirv glsl dxbc dxil air d3d9; do
   if [ "${1:-}" = check ]; then
      cmp "$TMP/$header.h" "$OUT/$header.h"
   else
      cp "$TMP/$header.h" "$OUT/$header.h"
   fi
done

if command -v spirv-val > /dev/null 2>&1; then
   cat > "$TMP/dump.c" <<'END'
#include <stdint.h>
#include <stdio.h>
#include "spirv.h"
#define DUMP(name) { FILE *f = fopen(#name ".spv", "wb"); fwrite(name, 1, sizeof(name), f); fclose(f); }
int main(void)
{
END
   sed -n 's/^static const uint32_t \([a-z0-9_]*\).*/   DUMP(\1)/p' "$TMP/spirv.h" >> "$TMP/dump.c"
   echo '   return 0; }' >> "$TMP/dump.c"
   (cd "$TMP" && ${CC:-cc} -w -o dump dump.c && ./dump
    for f in *.spv; do spirv-val --target-env vulkan1.0 "$f" || { echo "$f"; exit 1; }; done)
fi
