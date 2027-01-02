#ifndef LIBRETRO_CORE_OPTIONS_H__
#define LIBRETRO_CORE_OPTIONS_H__

#include <stdlib.h>
#include <string.h>

#include <libretro.h>
#include <retro_inline.h>

/*
 ********************************
 * VERSION: 2.0
 ********************************
 *
 * - 2.0: Add support for core options v2 interface
 * - 1.3: Move translations to libretro_core_options_intl.h
 *        - libretro_core_options_intl.h includes BOM and utf-8
 *          fix for MSVC 2010-2013
 *        - Added HAVE_NO_LANGEXTRA flag to disable translations
 *          on platforms/compilers without BOM support
 * - 1.2: Use core options v1 interface when
 *        RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION is >= 1
 *        (previously required RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION == 1)
 * - 1.1: Support generation of core options v0 retro_core_option_value
 *        arrays containing options with a single value
 * - 1.0: First commit
*/

#ifdef __cplusplus
extern "C" {
#endif

/*
 ********************************
 * Core Option Definitions
 ********************************
*/

/* RETRO_LANGUAGE_ENGLISH */

/* Default language:
 * - All other languages must include the same keys and values
 * - Will be used as a fallback in the event that frontend language
 *   is not available
 * - Will be used as a fallback for any missing entries in
 *   frontend language definition */

struct retro_core_option_v2_category option_cats_us[] = {
   {
      "system",
      "System",
      "Configure system options."
   },
   {
      "video",
      "Video",
      "Configure aspect ratio / display cropping / video filter / frame skipping parameters."
   },
   {
      "input",
      "Input",
      "Configure lightgun / mouse / NegCon input."
   },
   {
      "memcards",
      "Cartridge / Memory Card",
      "This lets you modify settings related to the Saturn cartridge and the virtual Memory Card(s) used by the system."
   },
   {
      "hacks",
      "Emulation hacks",
      "Configure processor overclocking and emulation accuracy parameters affecting low-level performance and compatibility."
   },
   { NULL, NULL, NULL },
};

struct retro_core_option_v2_definition option_defs_us[] = {
   {
      "beetle_saturn_region",
      "System Region",
      NULL,
      "Choose which region the system is from.",
      NULL,
      "system",
      {
         { "Auto Detect",   NULL },
         { "Japan",         NULL },
         { "North America", NULL },
         { "Europe",        NULL },
         { "South Korea",   NULL },
         { "Asia (NTSC)",   NULL },
         { "Asia (PAL)",    NULL },
         { "Brazil",        NULL },
         { "Latin America", NULL },
         { NULL, NULL },
      },
      "Auto Detect"
   },
   {
      "beetle_saturn_autortc_lang",
      "BIOS Language",
      NULL,
      "Also affects language used in some games (e.g. the European release of 'Panzer Dragoon').",
      NULL,
      "system",
      {
         { "english",  "English" },
         { "german",   "German" },
         { "french",   "French" },
         { "spanish",  "Spanish" },
         { "italian",  "Italian" },
         { "japanese", "Japanese" },
         { NULL, NULL },
      },
      "english"
   },
   {
      "beetle_saturn_mpeg_card",
      "Video CD Card (MPEG Card)",
      NULL,
      "Emulate the Saturn Video CD Card, a Japan/Europe-only expansion adding hardware MPEG-1 decoding. Requires the card firmware (mpeg_card.bin) in the system directory. Restart required.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "beetle_saturn_autortc",
      "RTC Automatic Set",
      NULL,
      "Automatically set the SMPC's emulated Real-Time Clock to the host system's current time and date upon game load.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "beetle_saturn_cdimagecache",
      "CD Image Cache",
      NULL,
      "Load the complete image in memory at startup. Restart required.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "beetle_saturn_jit_scu",
      "SCU DSP JIT Binary Translator (Restart)",
      NULL,
      "Use the native JIT binary translator for the SCU DSP. Available on x86, x86-64 and Linux/Android aarch64 builds; elsewhere the interpreter is always used. Restart required.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "beetle_saturn_cpucache_emumode",
      "CPU Cache Emulation (Restart)",
      NULL,
      "Which SH-2 cache emulation mode to use. 'Auto' takes it from the per-game database: 'Data only' for most titles, 'Full' (instruction cache emulated, slower) for the games known to need it and for all ST-V games. Override only to test; 'Data only' on a game that needs 'Full' can glitch or hang. Restart required.",
      NULL,
      "system",
      {
         { "auto", "Auto (per-game database)" },
         { "data", "Data only" },
         { "full", "Full" },
         { NULL, NULL },
      },
      "auto"
   },
   {
      "beetle_saturn_sh2_interleave",
      "SH-2 CPU Sync Mode (Restart)",
      NULL,
      "How closely the two SH-2 CPUs are kept in step. 'Exact' alternates them every instruction and reproduces the previous behaviour byte for byte. The 'Fast' modes let the master run a few cycles ahead of the slave before the slave catches up, which avoids alternating the two CPUs' working sets every instruction, and schedule idle DMA controllers by event instead of polling. Each CPU still executes its full instruction count (within 1-2%), so games run at true speed; measured gain about 15% on Daytona USA and Virtua Fighter 2. Larger windows were removed: they starve the slave and only appear faster. Use Exact if a game hangs, desyncs, has audio problems or renders incorrectly in a Fast mode. Restart required.",
      NULL,
      "system",
      {
         { "exact", "Exact (Accurate)" },
         { "4",     "Fast (4 cycles)" },
         { "8",     "Fast (8 cycles, recommended)" },
         { "16",    "Fast (16 cycles)" },
         { NULL, NULL },
      },
      "exact"
   },
   {
      "beetle_saturn_sh2_jit",
      "SH-2 Instruction JIT (Experimental, Restart)",
      NULL,
      "Run the master SH-2's ordinary instructions through natively compiled per-instruction handlers, keeping the interpreter's exact timing. Only with CPU cache emulation off ('Data only'), x86/x86-64 only. Restart required.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "beetle_saturn_jit_scsp",
      "SCSP DSP JIT Binary Translator (Restart)",
      NULL,
      "Use the native JIT binary translator for the SCSP DSP (MPROG). Available on x86, x86-64 and Linux/Android aarch64 builds; elsewhere the interpreter is always used. Restart required.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "beetle_saturn_display_area",
      "Display Area",
      NULL,
      "Fixed Scanlines uses manual framing: set the first and last scanlines and the Horizontal Overscan Mask. Active Area frames the picture automatically: it follows the game's active width and height, ignores all manual crop settings, and presents at 4:3.",
      NULL,
      "video",
      {
         { "fixed",  "Fixed Scanlines" },
         { "active", "Active Area" },
         { NULL, NULL },
      },
      "fixed"
   },
   {
      "beetle_saturn_initial_scanline",
      "Initial Scanline",
      NULL,
      "Adjust the first displayed scanline in NTSC mode. Applies only with Fixed Scanlines.",
      NULL,
      "video",
      {
         { "0",  NULL },
         { "1",  NULL },
         { "2",  NULL },
         { "3",  NULL },
         { "4",  NULL },
         { "5",  NULL },
         { "6",  NULL },
         { "7",  NULL },
         { "8",  "8 (Default)" },
         { "9",  NULL },
         { "10", NULL },
         { "11", NULL },
         { "12", NULL },
         { "13", NULL },
         { "14", NULL },
         { "15", NULL },
         { "16", NULL },
         { "17", NULL },
         { "18", NULL },
         { "19", NULL },
         { "20", NULL },
         { "21", NULL },
         { "22", NULL },
         { "23", NULL },
         { "24", NULL },
         { "25", NULL },
         { "26", NULL },
         { "27", NULL },
         { "28", NULL },
         { "29", NULL },
         { "30", NULL },
         { "31", NULL },
         { "32", NULL },
         { "33", NULL },
         { "34", NULL },
         { "35", NULL },
         { "36", NULL },
         { "37", NULL },
         { "38", NULL },
         { "39", NULL },
         { "40", NULL },
         { NULL, NULL },
      },
      "8"
   },
   {
      "beetle_saturn_last_scanline",
      "Last Scanline",
      NULL,
      "Adjust the last displayed scanline in NTSC mode. Applies only with Fixed Scanlines.",
      NULL,
      "video",
      {
         { "210", NULL },
         { "211", NULL },
         { "212", NULL },
         { "213", NULL },
         { "214", NULL },
         { "215", NULL },
         { "216", NULL },
         { "217", NULL },
         { "218", NULL },
         { "219", NULL },
         { "220", NULL },
         { "221", NULL },
         { "222", NULL },
         { "223", NULL },
         { "224", NULL },
         { "225", NULL },
         { "226", NULL },
         { "227", NULL },
         { "228", NULL },
         { "229", NULL },
         { "230", NULL },
         { "231", "231 (Default)" },
         { "232", NULL },
         { "233", NULL },
         { "234", NULL },
         { "235", NULL },
         { "236", NULL },
         { "237", NULL },
         { "238", NULL },
         { "239", NULL },
         { NULL, NULL },
      },
      "231"
   },
   {
      "beetle_saturn_initial_scanline_pal",
      "Initial Scanline (PAL)",
      NULL,
      "Adjust the first displayed scanline in PAL mode. Applies only with Fixed Scanlines.",
      NULL,
      "video",
      {
         { "0",  NULL },
         { "1",  NULL },
         { "2",  NULL },
         { "3",  NULL },
         { "4",  NULL },
         { "5",  NULL },
         { "6",  NULL },
         { "7",  NULL },
         { "8",  NULL },
         { "9",  NULL },
         { "10", NULL },
         { "11", NULL },
         { "12", NULL },
         { "13", NULL },
         { "14", NULL },
         { "15", NULL },
         { "16", "16 (Default)" },
         { "17", NULL },
         { "18", NULL },
         { "19", NULL },
         { "20", NULL },
         { "21", NULL },
         { "22", NULL },
         { "23", NULL },
         { "24", NULL },
         { "25", NULL },
         { "26", NULL },
         { "27", NULL },
         { "28", NULL },
         { "29", NULL },
         { "30", NULL },
         { "31", NULL },
         { "32", NULL },
         { "33", NULL },
         { "34", NULL },
         { "35", NULL },
         { "36", NULL },
         { "37", NULL },
         { "38", NULL },
         { "39", NULL },
         { "40", NULL },
         { "41", NULL },
         { "42", NULL },
         { "43", NULL },
         { "44", NULL },
         { "45", NULL },
         { "46", NULL },
         { "47", NULL },
         { "48", NULL },
         { "49", NULL },
         { "50", NULL },
         { "51", NULL },
         { "52", NULL },
         { "53", NULL },
         { "54", NULL },
         { "55", NULL },
         { "56", NULL },
         { "57", NULL },
         { "58", NULL },
         { "59", NULL },
         { "60", NULL },
         { NULL, NULL },
      },
      "16"
   },
   {
      "beetle_saturn_last_scanline_pal",
      "Last Scanline (PAL)",
      NULL,
      "Adjust the last displayed scanline in PAL mode. Applies only with Fixed Scanlines.",
      NULL,
      "video",
      {
         { "230", NULL },
         { "231", NULL },
         { "232", NULL },
         { "233", NULL },
         { "234", NULL },
         { "235", NULL },
         { "236", NULL },
         { "237", NULL },
         { "238", NULL },
         { "239", NULL },
         { "240", NULL },
         { "241", NULL },
         { "242", NULL },
         { "243", NULL },
         { "244", NULL },
         { "245", NULL },
         { "246", NULL },
         { "247", NULL },
         { "248", NULL },
         { "249", NULL },
         { "250", NULL },
         { "251", NULL },
         { "252", NULL },
         { "253", NULL },
         { "254", NULL },
         { "255", NULL },
         { "256", NULL },
         { "257", NULL },
         { "258", NULL },
         { "259", NULL },
         { "260", NULL },
         { "261", NULL },
         { "262", NULL },
         { "263", NULL },
         { "264", NULL },
         { "265", NULL },
         { "266", NULL },
         { "267", NULL },
         { "268", NULL },
         { "269", NULL },
         { "270", NULL },
         { "271", "271 (Default)" },
         { "272", NULL },
         { "273", NULL },
         { "274", NULL },
         { "275", NULL },
         { "276", NULL },
         { "277", NULL },
         { "278", NULL },
         { "279", NULL },
         { "280", NULL },
         { "281", NULL },
         { "282", NULL },
         { "283", NULL },
         { "284", NULL },
         { "285", NULL },
         { "286", NULL },
         { "287", NULL },
         { NULL, NULL },
      },
      "271"
   },
   {
      "beetle_saturn_horizontal_overscan",
      "Horizontal Overscan Mask",
      NULL,
      "Trim the left and right edges equally. Applies only with Fixed Scanlines.",
      NULL,
      "video",
      {
         { "0",  "disabled" },
         { "2",  NULL },
         { "4",  NULL },
         { "6",  NULL },
         { "8",  NULL },
         { "10", NULL },
         { "12", NULL },
         { "14", NULL },
         { "16", NULL },
         { "18", NULL },
         { "20", NULL },
         { "22", NULL },
         { "24", NULL },
         { "26", NULL },
         { "28", NULL },
         { "30", NULL },
         { "32", NULL },
         { "34", NULL },
         { "36", NULL },
         { "38", NULL },
         { "40", NULL },
         { "42", NULL },
         { "44", NULL },
         { "46", NULL },
         { "48", NULL },
         { "50", NULL },
         { "52", NULL },
         { "54", NULL },
         { "56", NULL },
         { "58", NULL },
         { "60", NULL },
         { NULL, NULL },
      },
      "0"
   },
   {
      "beetle_saturn_horizontal_blend",
      "Horizontal Blend",
      NULL,
      "Enable horizontal blend filter. Has a more noticeable effect with higher horizontal resolution modes (640/704).",
      NULL,
      "video",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "beetle_saturn_renderer",
      "Renderer (Restart Required)",
      NULL,
      "The renderer that mixes VDP2's layers into the picture. 'Software' does it on the CPU. 'Vulkan', 'Metal', 'Direct3D 11', 'Direct3D 12' and 'OpenGL' do it in a shader, with the same result in every pixel. OpenGL needs OpenGL 3.3 or OpenGL ES 3.0 for that, and shows the software renderer's picture on an older one, as 'Direct3D 9' always does. Interlaced frames and frames with the horizontal blend, the improved mesh or a light gun are always mixed on the CPU. 'Auto' is the renderer of the frontend's video driver, or 'Software' where there is none for it.",
      NULL,
      "video",
      {
         { "software", "Software" },
         { "auto",     "Auto" },
#ifdef RHI_OPENGL
         { "opengl",   "OpenGL" },
#endif
#ifdef RHI_VULKAN
         { "vulkan",   "Vulkan" },
#endif
#ifdef RHI_METAL
         { "metal",    "Metal" },
#endif
#ifdef RHI_D3D9
         { "d3d9",     "Direct3D 9" },
#endif
#ifdef RHI_D3D11
         { "d3d11",    "Direct3D 11" },
#endif
#ifdef RHI_D3D12
         { "d3d12",    "Direct3D 12" },
#endif
         { NULL, NULL },
      },
      "software"
   },
   {
      "beetle_saturn_internal_resolution",
      "Internal Resolution",
      NULL,
      "Render at twice the horizontal and vertical resolution. VDP1's polygons and sprites and VDP2's rotating and zoomed backgrounds are drawn with the added detail; every other layer is doubled. The 640/704 modes and interlaced modes are already doubled in that direction and stay that size. Has no effect on emulation. Raises the CPU load of the emulation thread and the VDP2 render thread. With run-ahead, VDP1 is mostly shown at native resolution.",
      NULL,
      "video",
      {
         { "1x", "Native" },
         { "2x", NULL },
         { NULL, NULL },
      },
      "1x"
   },
   {
      "beetle_saturn_deinterlacer",
      "Deinterlace Method",
      NULL,
      "How to combine the two fields of an interlaced signal. 'Weave' shows both the current and previous field together on every frame for full vertical resolution, with combing visible on moving content. 'Bob' shows only the current field, halved in height -- no comb, but half the vertical resolution. 'Bob (Offset)' shows only the current field doubled into full surface height with a one-line offset between fields; preserves the libretro output resolution while giving Bob-style smooth motion. 'FastMAD (Motion Adaptive)' does per-pixel motion detection between the current frame and two frames ago, weaving where the picture is still and interpolating where motion was detected; much higher CPU cost than the other modes but eliminates combing on motion while preserving full resolution where the picture is still. 'Progressive' renders both interlaced fields during the same emulated frame, writing field 0 to even rows and field 1 to odd rows for full-height output. 'Off' has the VDP2 renderer fill both rows of every (even,odd) pair every emulated frame with current-frame content; full resolution, no comb on motion, but doubles the per-frame surface write work compared to the other modes.",
      NULL,
      "video",
      {
         { "weave",      "Weave" },
         { "bob",        "Bob" },
         { "bob_offset", "Bob (Offset)" },
         { "fastmad",    "FastMAD (Motion Adaptive)" },
         { "progressive", "Progressive" },
         { "off",        "Off" },
         { NULL, NULL },
      },
      "weave"
   },
   {
      "beetle_saturn_mesh_transparency",
      "Improved Mesh Transparencies",
      NULL,
      "Replace VDP1's hardware-accurate (x ^ y) & 1 stipple, used by mesh-bit primitives, with a 50% blend against the final composited surface. The stipple looks like a visible checker on a flat panel (it relied on CRT phosphor blur). Improves the look of smoke, shadows, water, and fade effects in many games. CPU port of Kronos's GL-side improved mesh: mesh-bit pixels are routed to a parallel side-buffer instead of the main framebuffer, then VDP2 composites the side-buffer over the final surface in a late blend pass. 16-bit framebuffer only -- 8-bit paletted mode keeps the stipple regardless. Known limitation: a few games (e.g. Grandia) can show mesh residue for a frame or two during scene transitions where the game suppresses the VDP1 sprite layer through a path the side-buffer doesn't observe; toggle the option off if this is bothersome.",
      NULL,
      "video",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "beetle_saturn_multitap_port1",
      "6Player Adaptor on Port 1",
      NULL,
      "Enable multitap on Saturn port 1.",
      NULL,
      "input",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "beetle_saturn_multitap_port2",
      "6Player Adaptor on Port 2",
      NULL,
      "Enable multitap on Saturn port 2.",
      NULL,
      "input",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "beetle_saturn_opposite_directions",
      "Allow Opposite Directions",
      NULL,
      "Allow pressing up and down or left and right directions at the same time. This may cause glitches.",
      NULL,
      "input",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL},
      },
      "disabled"
   },
   {
      "beetle_saturn_midsync",
      "Mid-frame Input Synchronization",
      NULL,
      "Mid-frame synchronization can reduce input latency, but it will increase CPU requirements. Disable this when using netplay, run-ahead, or movie recording, where it is incompatible with frame-exact replay.",
      NULL,
      "input",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "beetle_saturn_analog_stick_deadzone",
      "Analog Stick Deadzone",
      NULL,
      "Inner deadzone applied to the '3D Control Pad' device type's analog stick, in addition to any front-end deadzone already configured in RetroArch's input settings.  Leave at 0% if you want the front-end deadzone to be authoritative; raise this if you want a stricter centre dead-region than RetroArch alone provides.  The two deadzones compound: setting 15% here on top of 15% in RetroArch results in roughly 28% combined dead-region.",
      NULL,
      "input",
      {
         { "0%",  NULL },
         { "5%",  NULL },
         { "10%", NULL },
         { "15%", NULL },
         { "20%", NULL },
         { "25%", NULL },
         { "30%", NULL },
         { NULL, NULL },
      },
      "0%"
   },
   {
      "beetle_saturn_trigger_deadzone",
      "Trigger Deadzone",
      NULL,
      "Inner deadzone applied to the '3D Control Pad' device type's analog triggers, in addition to any front-end deadzone already configured in RetroArch's input settings.  Leave at 0% if you want the front-end deadzone to be authoritative; raise this if you want a stricter pull threshold before triggers begin to register.  The two deadzones compound.",
      NULL,
      "input",
      {
         { "0%",  NULL },
         { "5%",  NULL },
         { "10%", NULL },
         { "15%", NULL },
         { "20%", NULL },
         { "25%", NULL },
         { "30%", NULL },
         { NULL, NULL },
      },
      "0%"
   },
   {
      "beetle_saturn_mouse_sensitivity",
      "Mouse Sensitivity",
      NULL,
      "Configure the sensitivity of the 'Mouse' device type.",
      NULL,
      "input",
      {
         { "5%",   NULL },
         { "10%",  NULL },
         { "15%",  NULL },
         { "20%",  NULL },
         { "25%",  NULL },
         { "30%",  NULL },
         { "35%",  NULL },
         { "40%",  NULL },
         { "45%",  NULL },
         { "50%",  NULL },
         { "55%",  NULL },
         { "60%",  NULL },
         { "65%",  NULL },
         { "70%",  NULL },
         { "75%",  NULL },
         { "80%",  NULL },
         { "85%",  NULL },
         { "90%",  NULL },
         { "95%",  NULL },
         { "100%", NULL },
         { "105%", NULL },
         { "110%", NULL },
         { "115%", NULL },
         { "120%", NULL },
         { "125%", NULL },
         { "130%", NULL },
         { "135%", NULL },
         { "140%", NULL },
         { "145%", NULL },
         { "150%", NULL },
         { "155%", NULL },
         { "160%", NULL },
         { "165%", NULL },
         { "170%", NULL },
         { "175%", NULL },
         { "180%", NULL },
         { "185%", NULL },
         { "190%", NULL },
         { "195%", NULL },
         { "200%", NULL },
         { NULL, NULL },
      },
      "100%"
   },
   {
      "beetle_saturn_virtuagun_input",
      "Gun Input Mode",
      NULL,
      "Choose the lightgun input mode.",
      NULL,
      "input",
      {
         { "Lightgun",    NULL },
         { "Touchscreen", NULL },
         { NULL, NULL },
      },
      "Lightgun"
   },
   {
      "beetle_saturn_virtuagun_crosshair",
      "Gun Crosshair",
      NULL,
      "Choose the crosshair for the 'Stunner' and 'Virtua Gun' device types.",
      NULL,
      "input",
      {
         { "Off",   "disabled" },
         { "Cross", NULL },
         { "Dot",   NULL },
         { NULL, NULL },
      },
      "Cross"
   },
   {
      "beetle_saturn_crosshair_color_p1",
      "Gun Crosshair Color: Port 1",
      NULL,
      "Choose the light gun crosshair color for port 1.",
      NULL,
      "input",
      {
         { "red",    "Red" },
         { "blue",   "Blue" },
         { "green",  "Green" },
         { "orange", "Orange" },
         { "yellow", "Yellow" },
         { "cyan",   "Cyan" },
         { "pink",   "Pink" },
         { "purple", "Purple" },
         { "black",  "Black" },
         { "white",  "White" },
         { NULL, NULL },
      },
      "red"
   },
   {
      "beetle_saturn_crosshair_color_p2",
      "Gun Crosshair Color: Port 2",
      NULL,
      "Choose the light gun crosshair color for port 2.",
      NULL,
      "input",
      {
         { "blue",   "Blue" },
         { "red",    "Red" },
         { "green",  "Green" },
         { "orange", "Orange" },
         { "yellow", "Yellow" },
         { "cyan",   "Cyan" },
         { "pink",   "Pink" },
         { "purple", "Purple" },
         { "black",  "Black" },
         { "white",  "White" },
         { NULL, NULL },
      },
      "blue"
   },
   {
      "beetle_saturn_cart",
      "Cartridge",
      NULL,
      "Certain games require an external cartridge to run (ROM Cart, 1M RAM Cart, 4M RAM Cart).",
      NULL,
      "memcards",
      {
         { "Auto Detect", NULL },
         { "None", NULL },
         { "Backup Memory", NULL },
         { "Extended RAM (1MB)", NULL },
         { "Extended RAM (4MB)", NULL },
         { "The King of Fighters '95", NULL },
         { "Ultraman: Hikari no Kyojin Densetsu", NULL },
         { "Test Cartridge", NULL },
         { NULL, NULL },
      },
      "Auto Detect"
   },
   {
      "beetle_saturn_backup_memory_size",
      "Backup Memory Size",
      NULL,
      "Capacity of the external Backup Memory cartridge, used when Cartridge is Backup Memory or Auto Detect picks it. The 4 MB cart saves to its own .4mb.bcr file, and save states do not carry cart contents between the two sizes. Restart required.",
      NULL,
      "memcards",
      {
         { "Default", "512 KB (4 Mbit)" },
         { "4MB", "4 MB (32 Mbit)" },
         { NULL, NULL },
      },
      "Default"
   },
   {
      "beetle_saturn_shared_int",
      "Shared Internal Memory",
      NULL,
      "Enable shared internal memory. Restart required.",
      NULL,
      "memcards",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "beetle_saturn_shared_ext",
      "Shared Backup Memory",
      NULL,
      "Enable shared backup memory. Restart required.",
      NULL,
      "memcards",
      {
         { "disabled", NULL },
         { "enabled",  NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "beetle_saturn_link_cable",
      "Link Cable",
      NULL,
      "Emulate the SH-2 serial ports behind the Communication Connector, so that two consoles a frontend runs together on a link bus are joined by a Link Cable. Has no effect without such a frontend.",
      NULL,
      NULL,
      {
         { "enabled",  NULL },
         { "disabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "beetle_saturn_save_method",
      "Save Method",
      NULL,
      "Format used to persist internal Backup RAM. 'Libretro' (.srm, default) hands save management to the frontend, enabling cloud sync, save-protect and similar. 'Mednafen' (.bkr) is the core's own format and matches saves written by previous versions - select it to use an existing .bkr file, or rename <game>.bkr to <game>.srm once to migrate that save to the Libretro format. The two formats are mutually exclusive. Restart required.",
      NULL,
      "memcards",
      {
         { "libretro", "Libretro" },
         { "mednafen", "Mednafen" },
         { NULL, NULL },
      },
      "libretro"
   },

   { NULL, NULL, NULL, NULL, NULL, NULL, {{0}}, NULL },
};

/* RETRO_LANGUAGE_JAPANESE */

/* RETRO_LANGUAGE_FRENCH */

/* RETRO_LANGUAGE_SPANISH */

/* RETRO_LANGUAGE_GERMAN */

/* RETRO_LANGUAGE_ITALIAN */

/* RETRO_LANGUAGE_DUTCH */

/* RETRO_LANGUAGE_PORTUGUESE_BRAZIL */

/* RETRO_LANGUAGE_PORTUGUESE_PORTUGAL */

/* RETRO_LANGUAGE_RUSSIAN */

/* RETRO_LANGUAGE_KOREAN */

/* RETRO_LANGUAGE_CHINESE_TRADITIONAL */

/* RETRO_LANGUAGE_CHINESE_SIMPLIFIED */

/* RETRO_LANGUAGE_ESPERANTO */

/* RETRO_LANGUAGE_POLISH */

/* RETRO_LANGUAGE_VIETNAMESE */

/* RETRO_LANGUAGE_ARABIC */

/* RETRO_LANGUAGE_GREEK */

/* RETRO_LANGUAGE_TURKISH */

struct retro_core_options_v2 options_us = {
   option_cats_us,
   option_defs_us
};

/*
 ********************************
 * Language Mapping
 ********************************
*/

struct retro_core_options_v2 *options_intl[RETRO_LANGUAGE_LAST] = {
   &options_us,    /* RETRO_LANGUAGE_ENGLISH */
   NULL,           /* RETRO_LANGUAGE_JAPANESE */
   NULL,           /* RETRO_LANGUAGE_FRENCH */
   NULL,           /* RETRO_LANGUAGE_SPANISH */
   NULL,           /* RETRO_LANGUAGE_GERMAN */
   NULL,           /* RETRO_LANGUAGE_ITALIAN */
   NULL,           /* RETRO_LANGUAGE_DUTCH */
   NULL,           /* RETRO_LANGUAGE_PORTUGUESE_BRAZIL */
   NULL,           /* RETRO_LANGUAGE_PORTUGUESE_PORTUGAL */
   NULL,           /* RETRO_LANGUAGE_RUSSIAN */
   NULL,           /* RETRO_LANGUAGE_KOREAN */
   NULL,           /* RETRO_LANGUAGE_CHINESE_TRADITIONAL */
   NULL,           /* RETRO_LANGUAGE_CHINESE_SIMPLIFIED */
   NULL,           /* RETRO_LANGUAGE_ESPERANTO */
   NULL,           /* RETRO_LANGUAGE_POLISH */
   NULL,           /* RETRO_LANGUAGE_VIETNAMESE */
   NULL,           /* RETRO_LANGUAGE_ARABIC */
   NULL,           /* RETRO_LANGUAGE_GREEK */
   NULL,           /* RETRO_LANGUAGE_TURKISH */
};

/*
 ********************************
 * Functions
 ********************************
*/

/* Handles configuration/setting of core options.
 * Should be called as early as possible - ideally inside
 * retro_set_environment(), and no later than retro_load_game()
 * > We place the function body in the header to avoid the
 *   necessity of adding more .c files (i.e. want this to
 *   be as painless as possible for core devs)
 */

static INLINE void libretro_set_core_options(retro_environment_t environ_cb,
      bool *categories_supported)
{
   unsigned version  = 0;
#ifndef HAVE_NO_LANGEXTRA
   unsigned language = 0;
#endif

   if (!environ_cb || !categories_supported)
      return;

   *categories_supported = false;

   if (!environ_cb(RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION, &version))
      version = 0;

   if (version >= 2)
   {
#ifndef HAVE_NO_LANGEXTRA
      struct retro_core_options_v2_intl core_options_intl;

      core_options_intl.us    = &options_us;
      core_options_intl.local = NULL;

      if (environ_cb(RETRO_ENVIRONMENT_GET_LANGUAGE, &language) &&
          (language < RETRO_LANGUAGE_LAST) && (language != RETRO_LANGUAGE_ENGLISH))
         core_options_intl.local = options_intl[language];

      *categories_supported = environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL,
            &core_options_intl);
#else
      *categories_supported = environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2,
            &options_us);
#endif
   }
   else
   {
      size_t i, j;
      size_t option_index              = 0;
      size_t num_options               = 0;
      struct retro_core_option_definition
            *option_v1_defs_us         = NULL;
#ifndef HAVE_NO_LANGEXTRA
      size_t num_options_intl          = 0;
      struct retro_core_option_v2_definition
            *option_defs_intl          = NULL;
      struct retro_core_option_definition
            *option_v1_defs_intl       = NULL;
      struct retro_core_options_intl
            core_options_v1_intl;
#endif
      struct retro_variable *variables = NULL;
      char **values_buf                = NULL;

      /* Determine total number of options */
      while (true)
      {
         if (option_defs_us[num_options].key)
            num_options++;
         else
            break;
      }

      if (version >= 1)
      {
         /* Allocate US array */
         option_v1_defs_us = (struct retro_core_option_definition *)
               calloc(num_options + 1, sizeof(struct retro_core_option_definition));

         /* Copy parameters from option_defs_us array */
         for (i = 0; i < num_options; i++)
         {
            struct retro_core_option_v2_definition *option_def_us = &option_defs_us[i];
            struct retro_core_option_value *option_values         = option_def_us->values;
            struct retro_core_option_definition *option_v1_def_us = &option_v1_defs_us[i];
            struct retro_core_option_value *option_v1_values      = option_v1_def_us->values;

            option_v1_def_us->key           = option_def_us->key;
            option_v1_def_us->desc          = option_def_us->desc;
            option_v1_def_us->info          = option_def_us->info;
            option_v1_def_us->default_value = option_def_us->default_value;

            /* Values must be copied individually... */
            while (option_values->value)
            {
               option_v1_values->value = option_values->value;
               option_v1_values->label = option_values->label;

               option_values++;
               option_v1_values++;
            }
         }

#ifndef HAVE_NO_LANGEXTRA
         if (environ_cb(RETRO_ENVIRONMENT_GET_LANGUAGE, &language) &&
             (language < RETRO_LANGUAGE_LAST) && (language != RETRO_LANGUAGE_ENGLISH) &&
             options_intl[language])
            option_defs_intl = options_intl[language]->definitions;

         if (option_defs_intl)
         {
            /* Determine number of intl options */
            while (true)
            {
               if (option_defs_intl[num_options_intl].key)
                  num_options_intl++;
               else
                  break;
            }

            /* Allocate intl array */
            option_v1_defs_intl = (struct retro_core_option_definition *)
                  calloc(num_options_intl + 1, sizeof(struct retro_core_option_definition));

            /* Copy parameters from option_defs_intl array */
            for (i = 0; i < num_options_intl; i++)
            {
               struct retro_core_option_v2_definition *option_def_intl = &option_defs_intl[i];
               struct retro_core_option_value *option_values           = option_def_intl->values;
               struct retro_core_option_definition *option_v1_def_intl = &option_v1_defs_intl[i];
               struct retro_core_option_value *option_v1_values        = option_v1_def_intl->values;

               option_v1_def_intl->key           = option_def_intl->key;
               option_v1_def_intl->desc          = option_def_intl->desc;
               option_v1_def_intl->info          = option_def_intl->info;
               option_v1_def_intl->default_value = option_def_intl->default_value;

               /* Values must be copied individually... */
               while (option_values->value)
               {
                  option_v1_values->value = option_values->value;
                  option_v1_values->label = option_values->label;

                  option_values++;
                  option_v1_values++;
               }
            }
         }

         core_options_v1_intl.us    = option_v1_defs_us;
         core_options_v1_intl.local = option_v1_defs_intl;

         environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL, &core_options_v1_intl);
#else
         environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS, option_v1_defs_us);
#endif
      }
      else
      {
         /* Allocate arrays */
         variables  = (struct retro_variable *)calloc(num_options + 1,
               sizeof(struct retro_variable));
         values_buf = (char **)calloc(num_options, sizeof(char *));

         if (!variables || !values_buf)
            goto error;

         /* Copy parameters from option_defs_us array */
         for (i = 0; i < num_options; i++)
         {
            const char *key                        = option_defs_us[i].key;
            const char *desc                       = option_defs_us[i].desc;
            const char *default_value              = option_defs_us[i].default_value;
            struct retro_core_option_value *values = option_defs_us[i].values;
            size_t buf_len                         = 3;
            size_t default_index                   = 0;

            values_buf[i] = NULL;

            if (desc)
            {
               size_t num_values = 0;

               /* Determine number of values */
               while (true)
               {
                  if (values[num_values].value)
                  {
                     /* Check if this is the default value */
                     if (default_value)
                        if (strcmp(values[num_values].value, default_value) == 0)
                           default_index = num_values;

                     buf_len += strlen(values[num_values].value);
                     num_values++;
                  }
                  else
                     break;
               }

               /* Build values string */
               if (num_values > 0)
               {
                  buf_len += num_values - 1;
                  buf_len += strlen(desc);

                  values_buf[i] = (char *)calloc(buf_len, sizeof(char));
                  if (!values_buf[i])
                     goto error;

                  strcpy(values_buf[i], desc);
                  strcat(values_buf[i], "; ");

                  /* Default value goes first */
                  strcat(values_buf[i], values[default_index].value);

                  /* Add remaining values */
                  for (j = 0; j < num_values; j++)
                  {
                     if (j != default_index)
                     {
                        strcat(values_buf[i], "|");
                        strcat(values_buf[i], values[j].value);
                     }
                  }
               }
            }

            variables[option_index].key   = key;
            variables[option_index].value = values_buf[i];
            option_index++;
         }

         /* Set variables */
         environ_cb(RETRO_ENVIRONMENT_SET_VARIABLES, variables);
      }

error:
      /* Clean up */

      if (option_v1_defs_us)
      {
         free(option_v1_defs_us);
         option_v1_defs_us = NULL;
      }

#ifndef HAVE_NO_LANGEXTRA
      if (option_v1_defs_intl)
      {
         free(option_v1_defs_intl);
         option_v1_defs_intl = NULL;
      }
#endif

      if (values_buf)
      {
         for (i = 0; i < num_options; i++)
         {
            if (values_buf[i])
            {
               free(values_buf[i]);
               values_buf[i] = NULL;
            }
         }

         free(values_buf);
         values_buf = NULL;
      }

      if (variables)
      {
         free(variables);
         variables = NULL;
      }
   }
}

#ifdef __cplusplus
}
#endif

#endif
