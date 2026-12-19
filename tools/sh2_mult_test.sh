#!/bin/sh
# SH-2 multiplier test, no BIOS or content needed.
#
#   sh tools/sh2_mult_test.sh [FRAMES]
#
# Boots tools/sh2_mult_bios.s in place of the BIOS: both SH-2s run every
# multiplier instruction and the MACH/MACL/PR moves at different distances
# from each other, then a load and a store right behind a wait for the
# multiplier, RTE, a read of the divider right behind its start, and a byte
# load with a compare or test and a conditional branch behind it, the master
# through the cache, the slave uncached (so it stops mid-instruction on the
# bus).  Checks, for FRAMES frames (default 300):
#
#  - the SH-2 JIT against the interpreter, with the data cache and with
#    full cache emulation: the machine state every 30 frames, by section,
#    and every frame's picture must be identical.  SH2-S-Resume is left
#    out: the JIT parks MAC.W operands in the slave's resume fields, which
#    the interpreter only uses mid-instruction, so with no resume pending
#    they differ without meaning anything.
#  - a run that every 7 frames saves the state, reloads the content and
#    loads the state back against one that does not.  CDB is left out:
#    with no disc a reload changes it.
#  - the timing: the iteration counts both CPUs reach are pinned.  A change
#    to the SH-2's timing moves them; if it is meant to, update EXPECT.
set -e
FRAMES=${1:-300}
# master and slave iteration counts after 300 frames, data cache, exact interleave
EXPECT="0003cb1d 00028768"
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
WORK=${TMPDIR:-/tmp}/sh2_mult_test.$$
mkdir -p "$WORK"
trap 'rm -rf "$WORK"' EXIT

${CC:-cc} -O2 -Ilibretro-common/include tools/headless_runner.c -o "$WORK/runner" -ldl
${CC:-cc} -O2 -shared -fPIC tools/faketime.c -o "$WORK/faketime.so"
python3 tools/sh2_mult_bios.py "$WORK/sys"
make -j"$(nproc 2>/dev/null || echo 2)" >"$WORK/build.log" 2>&1 || { cat "$WORK/build.log"; exit 1; }

run() # NAME, then env and options
{
   name=$1; shift
   env RUNNER_SYSDIR="$WORK/sys" LD_PRELOAD="$WORK/faketime.so" \
      RUNNER_HASH_EVERY=30 RUNNER_HASH_SECTIONS=1 RUNNER_FRAME_HASH=1 \
      RUNNER_RAM_WORDS=100100:3 "$@" 2>/dev/null >"$WORK/$name.all" || true
   env RUNNER_SYSDIR="$WORK/sys" LD_PRELOAD="$WORK/faketime.so" \
      RUNNER_RAM_WORDS=100200:3 "$@" 2>/dev/null | grep "^ram" >>"$WORK/$name.all" || true
}
core=./mednafen_saturn_libretro.so
fail=0
same() # A, B, sections to leave out
{
   grep -v "state \|$3" "$WORK/$1.all" >"$WORK/$1.cmp"
   grep -v "state \|$3" "$WORK/$2.all" >"$WORK/$2.cmp"
   if [ "$(grep -c section "$WORK/$1.cmp")" -lt 1 ]; then
      echo "FAIL $1: no state hashes (core did not run?)"; fail=1
   elif cmp -s "$WORK/$1.cmp" "$WORK/$2.cmp"; then
      echo "ok   $1 == $2"
   else
      echo "FAIL $1 != $2"; diff "$WORK/$1.cmp" "$WORK/$2.cmp" | head -8; fail=1
   fi
}

for cache in data full; do
   for jit in disabled enabled; do
      run "$cache-$jit" "$WORK/runner" $core /nonexistent "$FRAMES" \
         beetle_saturn_cpucache_emumode=$cache beetle_saturn_sh2_jit=$jit
   done
   same "$cache-disabled" "$cache-enabled" "SH2-S-Resume"
done

run reload env RUNNER_RELOAD_EVERY=7 "$WORK/runner" $core /nonexistent "$FRAMES" \
   beetle_saturn_cpucache_emumode=data beetle_saturn_sh2_jit=disabled
same data-disabled reload " CDB "

got=$(grep "^ram 100108\|^ram 100208" "$WORK/data-disabled.all" | awk '{print $3}' | tr '\n' ' ' | sed 's/ $//')
if [ "$FRAMES" = 300 ]; then
   if [ "$got" = "$EXPECT" ]; then
      echo "ok   iteration counts $got"
   else
      echo "FAIL iteration counts $got, expected $EXPECT"; fail=1
   fi
else
   echo "     iteration counts $got (pinned only at 300 frames)"
fi
case "$got" in *00000000*|"") echo "FAIL a CPU did not run"; fail=1 ;; esac

[ $fail = 0 ] && echo "sh2_mult_test: PASS" || { echo "sh2_mult_test: FAIL"; exit 1; }
