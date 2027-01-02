# AGENTS.md

Instructions for anyone, human or agent, changing
beetle-saturn-libretro. Read the section that covers the code you touch
before touching it.

## Ground rules

- **C89 for new code.** A new source file is C89 that MSVC compiles:
  `/* */` comments, declarations at the top of a block.
- **No locks, no sleeps.** Threads hand work over through retro_atomic,
  SPSC rings and eventcount park/wake. No mutex, no spinning, no sleep
  or wall-clock poll: a thread waits on a real event.
- **Zero-copy.** Content is read in place where it already is - a
  mapping, a decoder's buffer - and lent rather than copied. Every copy
  on a data path is one to remove.
- **Nothing allocated during play.** Buffers are sized and allocated at
  load or on a resolution change, never per frame.
- **Self-contained build.** The core builds from this tree with no
  system development packages; what it needs is in the tree.
- **Every fix ships with its test**, which fails on the broken code and
  passes on the fix.
- **Both toolchains.** A change is built on Linux and cross-compiled for
  Windows with mingw-w64 before it goes in.

## libretro-common: RetroArch first

`libretro-common/` is a copy of RetroArch's `libretro-common/`
(https://github.com/libretro/RetroArch), file for file. No file there is
ever edited in this core.

- **Upstream first.** Anything the core needs changed in libretro-common
  (a fix, a new function, a new mode of an existing one) is made in
  RetroArch's `libretro-common/` first, as a patch against RetroArch,
  with its test under `libretro-common/samples/`. Once RetroArch has it,
  the core takes it by a resync. A core adaptation that is not a
  libretro-common change goes in the core's own files.
- **A resync is a copy, never a merge.** Every file here that RetroArch
  has is replaced by RetroArch's, so a change made only here is deleted
  by the next resync. Before one, compare the two: anything this copy has
  that RetroArch's lacks goes upstream first.
- **Bring in what the new files need.** A synced file that now needs
  another (a new source, a new header) brings it along, and the new
  source is added to every build that lists its neighbour: the
  Makefiles, the Android and CMake builds, the test scripts.
- **Follow moved declarations.** Where a function moved to another
  header, every call site includes the new one. A clean build of the
  core has no implicit-declaration warning: GCC 14 makes it an error, and
  older compilers cut the returned pointer to an int.

## The hardware renderers

`rhi/` is what the "Renderer" option draws through when it is not Software.
`rhi/rhi.h` says what a backend is and the order of a frame.

- **The software renderer is the reference and the default.** VDP2's layers
  are drawn by the CPU for every renderer. A hardware renderer is given the
  line buffers' dots as they are (`RhiStoreRow` in `vdp2_render.c`) and mixes
  them in `rhi/shaders/mix.frag`, which is `MixIt` with the same integers. A
  mixed frame is the software renderer's in every pixel: a change to `MixIt`
  is made in `mix.frag` too, and `tools/rhi/test.sh` holds the two together.
- **Integers only in the mix.** No filtering, no normalized texture, no blend
  state, no sRGB target. A context without integers in its shaders does not
  mix: it shows the software renderer's frames (the tiers of `rhi_gl.c`,
  and Direct3D 9, whose one shader is assembly: `rhi/shaders/blit.ps.asm`,
  `tools/rhi/d3d9_asm.c`). "Auto" never picks Direct3D 9: the software
  renderer shows the same frames with a copy less.
- **OpenGL 4.4 lends a mapped buffer** (`gl_can_map`), and a fence says when
  the render thread may write it again (`gl_frame_begin`). Below that the
  lent frame is memory of the core's, sent to the textures at present.
- **Vulkan 1.0 is the floor.** `rhi_vulkan.c` uses nothing optional. Its lent
  frame is mapped GPU memory: the render thread's one copy of a line's dots
  is the one the GPU reads. `RHI_TEST_VALIDATION=1 sh tools/rhi/test.sh
  vulkan` runs it under the validation layer, which must stay silent.
- **Direct3D is Windows builds' own** (`rhi_d3d9.c`, `rhi_d3d11.c`,
  `rhi_d3d12.c`). Direct3D 11 and 12 mix, with rslc's shader model 4.0
  bytecode and DXIL of the same GLSL: no HLSL. Direct3D 11 runs at feature level 10.0, takes either
  version of the frontend's interface, and copies the lent frame's rows into
  its textures (a dynamic texture cannot be an array). Direct3D 12 needs
  version 2 of the interface and lends a mapped upload buffer, as Vulkan
  does. `sh tools/rhi/test_d3d.sh` runs all three under wine.
- **Metal is Apple builds' own** (`rhi_metal.c`: macOS, iOS and tvOS on
  arm64). It is C over the Objective-C runtime, with rslc's Metal libraries
  (AIR) of the same GLSL: no Objective-C, no Metal source. It mixes, from a
  buffer of shared memory it lends, and waits for the command buffer that
  read it before it is written again. Nothing of it has run on a Mac:
  `sh tools/rhi/test_metal.sh` runs it on a stand-in (`tools/rhi/host_metal.c`)
  that executes the shipped AIR and holds the renderer to Metal's rules.
- **What the mix has no form of is mixed in software**, a frame at a time
  (`VDP2REND_StartFrame`), and shown through the backend. Nothing is
  approximated.
- **One backend table, each backend self-contained.** A backend keeps its
  state in statics and takes nothing from another. None links a graphics
  library: the functions are the frontend's. Only the Direct3D ones include
  a system's graphics headers (the Windows SDK's, which every Windows
  toolchain has).
- **No shader compiler in the core.** Shaders are written once, as Vulkan
  GLSL in `rhi/shaders/`, and `tools/rhi/regen.sh` makes the headers the core
  is built with (`RSLC_DIR=<RetroArch>/libretro-common sh tools/rhi/regen.sh`,
  and `... regen.sh check` to see that they are current). A changed shader
  and its headers go in together.
- **Nothing built or allocated in a frame.** Programs, textures and the lent
  frame's memory are made when the context comes (`reset`).
- **The render thread only writes the lent frame.** Every call of the
  graphics API is on the thread that calls `retro_run`.
- **A backend comes with its host.** `tools/rhi/host.h` is the frontend's side
  of a context that draws in memory, so that `tools/rhi/test.sh` runs every
  backend without its hardware.

## Tests

- `python3 tools/check_lockfree.py` - builds the core and runs the CD
  reader thread checks and the CHD/ZIP I/O checks with every codec,
  local and mapped, with short frontend reads.
- `sh tools/mapped_readahead_test.sh` - the mapped read-ahead.
- `sh tools/save_writer_test.sh` - the save writer.
- `sh tools/calendar_rtc_test.sh` - the calendar RTC start time.
- `sh tools/sh2jit_exactness_test.sh GAME [FRAMES]` - the SH-2 JIT
  against the interpreter: machine state, picture and audio must be
  identical. Run it on the BIOS menu (a GAME that does not exist; the
  master SH-2 alone, so blocks) and on a game that uses the slave SH-2.
  Any change to sh7095_jit_x86.c or to code the JIT calls runs it.
- `sh tools/sh2_mult_test.sh` - the SH-2 multiplier, needing no BIOS
  or content: tools/sh2_mult_bios.s runs every multiplier instruction
  and the MACH/MACL/PR moves on both SH-2s, the slave uncached. The JIT
  must match the interpreter (data and full cache emulation), a state
  saved, reloaded and loaded back must match a straight run, and the
  pinned iteration counts must not move. Any change to the SH-2's timing
  or to its multiplier, MACH/MACL or PR instructions, in the interpreter
  or the JIT, runs it; a timing change that is meant updates `EXPECT`.
- `sh tools/rhi/test.sh` - the hardware renderers, needing no GPU, BIOS or
  content: VDP2 in random states mixed by each backend against the software
  mix, every pixel, and the core's own picture on a stand-in BIOS with each
  renderer against the software renderer's, at 1x and 2x. Any change to
  `rhi/`, to `MixIt` or to what `DrawLine` hands it runs it.
- `sh tools/rhi/test_d3d.sh` - the same two tests of the Direct3D renderers,
  built with mingw-w64 and run under wine on DXVK and vkd3d-proton (its
  header says what it needs). The host there fails a renderer that breaks
  the frontend's interface; `RHI_TEST_VALIDATION=1` adds the Vulkan
  validation layer under Direct3D 12. Any change to `rhi_d3d9.c`,
  `rhi_d3d11.c`, `rhi_d3d12.c` or the shaders runs it.
- `sh tools/rhi/test_metal.sh` - the same two tests of the Metal renderer on
  the stand-in (its header says what it needs: clang and llvm-dis).
  `RHI_TEST_SANITIZE=1` adds ASan and UBSan. Any change to `rhi_metal.c` or
  the shaders runs it.
- `sh tools/vdp2_slot_test.sh` - NBG0's bitmap reads by VRAM cycle
  pattern slot, needing no BIOS or content: tools/vdp2_slot_bios.s shows
  a bitmap across VRAM-A and VRAM-B with each bank's reads in different
  slots. At 640 wide a bank on the other chip from the layer's first read,
  read in later slots, fetches ahead along the line, so each such case
  writes that bank's lines further on and must show the picture of the
  same bitmap written plainly and read in T0 T1. Halves of one split chip
  and the 352-wide cases read in place. Any change to how vdp2_render.c
  fetches NBG0's or NBG1's character or bitmap data runs it.
- `sh tools/cart_rom_test.sh` - the cartridge ID and the ROM carts,
  needing no BIOS or content: tools/cart_rom_bios.s reads the ID and the
  cart ROM, as data and as code. No cart, the Test Cartridge with and
  without its ROM and with the file cut short, and the 2 MiB King of
  Fighters '95 ROM must each read as they should. Any change to cart.c,
  cart/rom.c or a cart's ID runs it.
- `python3 tools/vdp2_active_test.py CORE` - geometry and visible
  pixels as VDP2 switches width and moves between 224p, 240p,
  PAL 256p and 480i. Uses a synthetic BIOS and checks fixed-area
  presentation as well. Each Active Area case runs at native size and
  at 2x, into the core's surface and into a frontend-lent buffer: the
  geometry is the native size, a picture that holds still goes out in
  the lent buffer, and only the frame a mode changes on may be a dupe.
  Any change to the display area, the frame loan or the geometry in
  libretro.c, or to the rows vdp2_render.c scans out, runs it.
- `sh tools/sched_exactness_test.sh GAME [FRAMES]` - the exact
  shortcuts: in ss.c the idle DMA polls and the sound event outside the
  event list, in scsp.inc the silent-slot path, in sh7095.inc the FRC
  advanced several ticks at once and the interpreter's inline
  data-cache-hit reads: built with and without them
  (`SS_SCHED_REFERENCE`), the machine state, picture, audio and the
  schedule itself must be identical with the SH-2 interpreter, the JIT
  and quantised interleave. Needs a BIOS (`RUNNER_SYSDIR`) and content;
  a GAME that does not exist boots the BIOS menu. Any change to the
  event list, the run loops, a DMA unit's handler, the sound event or the
  SCSP's per-sample loop, or the SH-2 data cache or its read handlers
  runs it.
- `sh tools/mission_stick_test.sh` - the Mission Stick and Dual Mission
  Sticks, from the RetroPad through input.c (polled and with bitmasks)
  to the nibbles the SMPC clocks out: each axis end, the D-pad copy, the
  buttons, the throttle's direction and its R3 hold, and the second stick.
  Any change to input_mission.h, to the Mission Stick in input.c or to
  IODevice_Mission runs it.
