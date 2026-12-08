#!/bin/sh
# Event scheduling exactness test.
#
#   sh tools/sched_exactness_test.sh GAME [FRAMES]
#
# Some work is done differently from Mednafen while giving the same
# result: ss.c runs idle SH-2 and SCU DMA polls and the sound event
# outside the event list without stopping the CPUs (SS_IdlePoll*,
# SS_SoundNext), the SCSP gives silent slots a short path (SilentSlots
# in scsp.inc), and the SH-2 FRT advances its counter several ticks at
# once (SH7095_FRT_ClockFRCN in sh7095.inc).  This builds the core twice -- as is, and with SS_SCHED_REFERENCE, which is
# Mednafen's own scheduling -- and runs GAME for FRAMES frames (default
# 3600) through tools/headless_runner.c with the SH-2 interpreter, the
# SH-2 JIT, and quantised interleave.  The whole machine state every 60
# frames, every frame's picture and the audio must be identical, and so
# must the schedule itself: both builds have SS_SCHED_TRACE, a hash of
# every DMA poll's time, order, next time and resulting DMA time.  The
# trace is what catches a wrong poll a game never makes visible, e.g.
# the SCU's when no SCU DMA is started by an interrupt.  The tree is rebuilt plain at the end.
#
# The BIOS is read from RUNNER_SYSDIR (default: headless_runner.c's).
# A GAME path that does not exist boots the BIOS menu.  Pick content
# whose attract mode or boot runs SCU and SH-2 DMA and sound (most
# games do).
set -e
[ -n "$1" ] || { echo "usage: $0 GAME [FRAMES]" >&2; exit 2; }
GAME=$1
FRAMES=${2:-3600}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
WORK=${TMPDIR:-/tmp}/sched_exactness_test.$$
mkdir -p "$WORK"
trap 'rm -rf "$WORK"' EXIT
JOBS=$(nproc 2>/dev/null || echo 2)

${CC:-cc} -O2 -Ilibretro-common/include tools/headless_runner.c -o "$WORK/runner" -ldl
${CC:-cc} -O2 -shared -fPIC tools/faketime.c -o "$WORK/faketime.so"

# The defines are not make dependencies: rebuild every file that reads
# them each time (ss.c; sound.c, which includes scsp.inc).
build() {
   touch mednafen/ss/ss.c mednafen/ss/sound.c
   make -j"$JOBS" CORE_DEFINE="$2" >"$WORK/build_$1.log" 2>&1 || { cat "$WORK/build_$1.log"; exit 1; }
   [ "$1" = plain ] || cp mednafen_saturn_libretro.so "$WORK/$1.so"
}
build off "-DSS_SCHED_REFERENCE -DSS_SCHED_TRACE"
build on "-DSS_SCHED_TRACE"

fail=0
for mode in interpreter jit quantised; do
   case $mode in
      interpreter) opt= ;;
      jit)         opt=beetle_saturn_sh2_jit=enabled ;;
      quantised)   opt=beetle_saturn_sh2_interleave=16 ;;
   esac
   for b in off on; do
      LD_PRELOAD="$WORK/faketime.so" RUNNER_HASH_EVERY=60 RUNNER_FRAME_HASH=1 \
      RUNNER_WAV="$WORK/$mode.$b.wav" \
         "$WORK/runner" "$WORK/$b.so" "$GAME" "$FRAMES" $opt 2>/dev/null \
         | grep "^frame\|^sched" >"$WORK/$mode.$b.txt" || true
   done
   n=$(grep -c state "$WORK/$mode.on.txt" || true)
   entries=$(sed -n 's/^sched trace [0-9a-f]* entries //p' "$WORK/$mode.on.txt")
   if [ "$n" -lt 1 ] || [ -z "$entries" ]; then
      echo "$mode: no state hashes or schedule trace (core did not run?)"; fail=1
   elif cmp -s "$WORK/$mode.off.txt" "$WORK/$mode.on.txt" &&
        cmp -s "$WORK/$mode.off.wav" "$WORK/$mode.on.wav"; then
      echo "$mode: identical ($n states, picture, audio, $entries schedule entries)"
   else
      echo "$mode: DIFFERS"
      diff "$WORK/$mode.off.txt" "$WORK/$mode.on.txt" | head -5
      fail=1
   fi
done
build plain ""
exit $fail
