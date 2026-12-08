#!/bin/sh
# SH-2 JIT exactness test.
#
#   sh tools/sh2jit_exactness_test.sh GAME [FRAMES]
#
# The SH-2 JIT (beetle_saturn_sh2_jit) must leave the machine exactly as
# the interpreter does.  This builds the core and runs GAME for FRAMES
# frames (default 2400) through tools/headless_runner.c with the JIT off
# and on: the whole machine state every 60 frames, every frame's picture
# and the audio must be identical.
#
# The BIOS is read from RUNNER_SYSDIR (default: headless_runner.c's).
# A GAME path that does not exist boots the BIOS menu, which runs the
# master SH-2 alone, so the JIT's block compiler does most of the work;
# a game that starts the slave SH-2 exercises the per-instruction
# handlers.  Run both kinds.
set -e
[ -n "$1" ] || { echo "usage: $0 GAME [FRAMES]" >&2; exit 2; }
GAME=$1
FRAMES=${2:-2400}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
WORK=${TMPDIR:-/tmp}/sh2jit_exactness_test.$$
mkdir -p "$WORK"
trap 'rm -rf "$WORK"' EXIT

${CC:-cc} -O2 -Ilibretro-common/include tools/headless_runner.c -o "$WORK/runner" -ldl
${CC:-cc} -O2 -shared -fPIC tools/faketime.c -o "$WORK/faketime.so"
make -j"$(nproc 2>/dev/null || echo 2)" >"$WORK/build.log" 2>&1 || { cat "$WORK/build.log"; exit 1; }

for jit in disabled enabled; do
   LD_PRELOAD="$WORK/faketime.so" RUNNER_HASH_EVERY=60 RUNNER_FRAME_HASH=1 \
   RUNNER_WAV="$WORK/$jit.wav" \
      "$WORK/runner" ./mednafen_saturn_libretro.so "$GAME" "$FRAMES" \
      beetle_saturn_sh2_jit=$jit 2>/dev/null | grep "^frame" >"$WORK/$jit.txt" || true
done
n=$(grep -c state "$WORK/enabled.txt" || true)
if [ "$n" -lt 1 ]; then
   echo "no state hashes (core did not run?)"; exit 1
elif cmp -s "$WORK/disabled.txt" "$WORK/enabled.txt" &&
     cmp -s "$WORK/disabled.wav" "$WORK/enabled.wav"; then
   echo "JIT identical to the interpreter ($n states, picture and audio)"
else
   echo "JIT DIFFERS from the interpreter, first at:"
   diff "$WORK/disabled.txt" "$WORK/enabled.txt" | sed -n 2p
   exit 1
fi
