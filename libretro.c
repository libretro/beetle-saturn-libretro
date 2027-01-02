#include <stdarg.h>
#include <compat/msvc.h>
#include <libretro.h>
#include <rthreads/rthreads.h>
#include <string/stdstring.h>
#include <compat/strl.h>
#include <streams/file_stream.h>
#include <vfs/vfs_hybrid.h>
#include <file/file_path.h>
#include <vfs/vfs_implementation.h>

#include "mednafen/ss/db.h"
#include "zip_reader.h"
#include "mednafen/hash/crc.h"

#include <ctype.h>
#include <time.h>

#include "mednafen/mednafen-types.h"
#include "mednafen/settings.h"
/* MDFNGI and EmulateSpecStruct were the only types this TU needed
 * from the C++-only mednafen/git.h.  Both have C-compat POD homes
 * now -- mdfn_gameinfo.h and emuspec.h respectively.  Pull those
 * in directly; git.h would drag in <algorithm>/<string>/<vector>/
 * <map> through its CheatFormatStruct/GameDB_Entry/etc. surface,
 * which fails in a C TU. */
#include "mednafen/mdfn_gameinfo.h"
#include "mednafen/emuspec.h"
#include "mednafen/general.h"
#include "mednafen/mempatcher.h"
#include "mednafen/video/surface.h"
#ifdef NEED_DEINTERLACER
#include "mednafen/video/Deinterlacer.h"
#endif
#include "mednafen/cdrom/CDUtility.h"

#include "mednafen/ss/ss.h"
#include "mednafen/ss/cart.h"
#include "mednafen/ss/cart/stv.h"
#include "mednafen/ss/cart/backup.h"
#include "mednafen/ss/db.h"
#include "mednafen/ss/smpc.h"
#include "mednafen/ss/stvio.h"
#include "mednafen/ss/vdp1.h"
#include "mednafen/ss/vdp2_render.h"
/* vdp2.h's one entry point used here is forward-declared below
 * to keep this TU's include surface light -- vdp2.h would
 * transitively pull in ss.h's full event-system surface for a
 * single function call.  Same pattern as vdp1.c uses for
 * VDP2_Update. */
#include "mednafen/ss/sound.h"

#include "libretro_core_options.h"
#include "libretro_settings.h"
#include "calendar_rtc.h"
#include "mednafen/ss/sh7095_jit.h"
#include "input.h"
#include "rhi/rhi.h"
#include "disc.h"
#include "link_sci.h"
#include "mednafen/ss/sci_link.h"

#define MEDNAFEN_CORE_NAME                   "Beetle Saturn"
#define MEDNAFEN_CORE_VERSION                "v1.32.1"
#define MEDNAFEN_CORE_VERSION_NUMERIC        0x00103201
#define MEDNAFEN_CORE_EXTENSIONS             "cue|ccd|chd|toc|m3u|zip"
/* MAX_W / MAX_H are the framebuffer ceiling reported to the
 * frontend at retro_get_system_av_info / SET_GEOMETRY time.
 * The matching BASE_W / BASE_H / ASPECT_RATIO constants that
 * used to live alongside them were unreferenced: the base
 * geometry is computed at runtime in retro_get_system_av_info
 * and the SET_GEOMETRY call site from h_mask + linevisfirst /
 * linevislast / is_pal, not from a compile-time default. */
#define MEDNAFEN_CORE_GEOMETRY_MAX_W         704
#define MEDNAFEN_CORE_GEOMETRY_MAX_H         576
#define FB_WIDTH                             MEDNAFEN_CORE_GEOMETRY_MAX_W

struct retro_perf_callback perf_cb;
retro_get_cpu_features_t perf_get_cpu_features_cb = NULL;
// fallback_log is defined below; we forward-declare here so log_cb has a
// safe default before retro_init runs. The previous default of NULL would
// have crashed if anything had logged before retro_init -- only safe by
// virtue of frontend call order.
static void fallback_log(enum retro_log_level level, const char *fmt, ...);
retro_log_printf_t log_cb                         = fallback_log;
struct retro_calendar_time_interface calendar_rtc_iface;
static retro_audio_sample_t audio_cb              = NULL;
static retro_audio_sample_batch_t audio_batch_cb  = NULL;
static retro_input_poll_t input_poll_cb           = NULL;
static retro_input_state_t input_state_cb         = NULL;
static retro_environment_t environ_cb             = NULL;
static retro_video_refresh_t video_cb             = NULL;

static unsigned frame_count = 0;
static unsigned image_offset = 0;
static unsigned image_crop = 0;

// Geometry tracking. These used to be retro_run-local function-statics,
// which meant they persisted across retro_unload_game / retro_load_game
// and could prevent SET_GEOMETRY from firing for a new game that happened
// to match the previous game's dimensions. File-scope + reset in
// retro_load_game makes the lifetime explicit.
static unsigned cur_width = 0;
static unsigned cur_height = 0;
static unsigned game_width = 0;
static unsigned game_height = 0;
static unsigned game_first_line;
static bool game_active_area;
/* The last frame came out at the size and place of the one before it. */
static bool game_steady;
/* The geometry the frontend has. */
static struct retro_game_geometry game_geometry;

static bool active_area;
static unsigned h_mask = 0;
static unsigned first_sl = 0;
static unsigned last_sl = 239;
static unsigned first_sl_pal = 0;
static unsigned last_sl_pal = 287;
bool is_pal = false;

int setting_crosshair_color_p1 = 0xFF0000;
int setting_crosshair_color_p2 = 0x0080FF;

bool cdimagecache = false;

// shared internal memory support
bool shared_intmemory = false;
bool shared_intmemory_toggle = false;

// shared backup memory support
bool shared_backup = false;
bool shared_backup_toggle = false;

// Save Method: true = core-managed .bkr, false = frontend-managed .srm
// via RETRO_MEMORY_SAVE_RAM. Default is Libretro (.srm). Latched at
// startup; see check_variables and retro_get_memory_*.
bool use_mednafen_save_method = false;

char retro_save_directory[4096];
char retro_base_directory[4096];
static char retro_cd_base_directory[4096];
static char retro_cd_path[4096];
char retro_cd_base_name[4096];

#ifndef RETRO_SLASH
#ifdef _WIN32
#define RETRO_SLASH "\\"
#else
#define RETRO_SLASH "/"
#endif
#endif

static bool libretro_supports_bitmasks = false;
static bool libretro_can_dupe          = false;

MDFNGI *MDFNGameInfo = NULL;

extern MDFNGI EmulatedSS;

/* Local forward decl for the single VDP2 entry point this TU
 * reaches into.  See the include block above for why vdp2.h isn't
 * pulled in directly. */
extern void VDP2_SetDeinterlaceMode(unsigned mode);
extern void VDP2_SetUpscale(bool enabled);

/* The hardware renderer of the "Renderer" option (rhi/rhi.h), or NULL for the
 * software renderer. It is chosen when the content loads, as that is when
 * the frontend is asked for its context. rhi_ready: the context is there and
 * the renderer has started in it. */
static const rhi_backend_t *rhi;
static bool rhi_ready;
/* How many frames the renderer mixed, and how many of the software
 * renderer's it showed: said once, when the content is unloaded. */
static unsigned rhi_frames_mixed, rhi_frames_shown;

static void rhi_context_reset(void)
{
   rhi_ready = rhi && rhi->reset(environ_cb, log_cb);
}

static void rhi_context_destroy(void)
{
   if (rhi)
      rhi->destroy();
   rhi_ready = false;
}

/* The 2x internal resolution option. The renderer applies it from the next
 * frame on. LineDouble in EmulateSpecStruct says whether a finished frame has
 * two rows for each scanline. */
static bool upscale_2x = false;

#ifdef NEED_DEINTERLACER
static bool PrevInterlaced;
static Deinterlacer deint;
#else
/* Two uses of PrevInterlaced in retro_run's frame-emit path
 * (cur_height calculation and the pix pointer offset) are intentionally
 * not gated, because the height/offset math needs a value either way.
 * Without the SW deinterlacer, fields are never combined, so the
 * single-field semantics (<< 0 = identity) are correct.  Declaring as
 * a const false keeps every call site source-compatible. */
static const bool PrevInterlaced = false;
#endif

static MDFN_Surface *surf = NULL;

static void alloc_surface(void)
{
  uint32_t width  = MEDNAFEN_CORE_GEOMETRY_MAX_W;
  uint32_t height = MEDNAFEN_CORE_GEOMETRY_MAX_H;

  // The MDFN_PixelFormat construction is gone; the new surface API
  // (ported in from beetle-psx-libretro) hard-codes a single
  // 32bpp RGBA layout via the RED_SHIFT/GREEN_SHIFT/etc macros in
  // surface.h. Every call site was already passing the same
  // R=16/G=8/B=0/A=24 shifts anyway.
  MDFN_Surface_Delete(surf);
  surf = MDFN_Surface_New(width, height, width);
}

static void check_system_specs(void)
{
   // Hints that we need a fairly powerful system to run this.
   unsigned level = 15;
   environ_cb(RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL, &level);
}

static void fallback_log(enum retro_log_level level, const char *fmt, ...)
{
   (void)level;
   va_list va;
   va_start(va, fmt);
   vfprintf(stderr, fmt, va);
   va_end(va);
}

/* LED interface */
extern int Running; // variable in ss.c
extern uint8_t GetDriveStatus(void);
static retro_set_led_state_t led_state_cb = NULL;
static unsigned int retro_led_state[2] = {0};
static void retro_led_interface(void)
{
   /* 0: Power
    * 1: CD */

   unsigned int led_state[2] = {0};
   unsigned int l            = 0;

   unsigned int drive_status = GetDriveStatus();
   /* Active values:
    * STATUS_BUSY = 0x00,
    * STATUS_PLAY = 0x03,
    * STATUS_SEEK = 0x04,
    * STATUS_SCAN = 0x05, */

   led_state[0] = (!Running) ? 1 : 0;
   led_state[1] = (drive_status == 0 || drive_status == 3 || drive_status == 4 || drive_status == 5) ? 1 : 0;

   for (l = 0; l < sizeof(led_state)/sizeof(led_state[0]); l++)
   {
      if (retro_led_state[l] != led_state[l])
      {
         retro_led_state[l] = led_state[l];
         led_state_cb(l, led_state[l]);
      }
   }
}

void retro_init(void)
{
   const char *dir = NULL;
   struct retro_log_callback log;

   if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log))
      log_cb = log.log;
   else
      log_cb = fallback_log;

   if (environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) && dir)
   {
      snprintf(retro_base_directory, sizeof(retro_base_directory), "%s", dir);
   }

   if (environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &dir) && dir)
   {
      /* If save directory is defined use it, otherwise use system directory */
      if (dir)
         snprintf(retro_save_directory, sizeof(retro_save_directory), "%s", dir);
      else
         snprintf(retro_save_directory, sizeof(retro_save_directory), "%s", retro_base_directory);
   }
   else
   {
      snprintf(retro_save_directory, sizeof(retro_save_directory), "%s", retro_base_directory);
   }

   CDUtility_Init();
   disc_init();

#ifdef NEED_DEINTERLACER
   // C struct now, not a C++ class with a constructor. Init zeroes
   // StateValid/PrevDRect_* and sets DeintType = DEINT_WEAVE, matching
   // the previous default-constructed Saturn Deinterlacer behaviour.
   Deinterlacer_Init(&deint);
#endif

   if (environ_cb(RETRO_ENVIRONMENT_GET_PERF_INTERFACE, &perf_cb))
      perf_get_cpu_features_cb = perf_cb.get_cpu_features;
   else
      perf_get_cpu_features_cb = NULL;

   calendar_rtc_iface.interface_version = RETRO_CALENDAR_TIME_INTERFACE_VERSION;
   if (!environ_cb(RETRO_ENVIRONMENT_GET_CALENDAR_TIME_INTERFACE, &calendar_rtc_iface))
      memset(&calendar_rtc_iface, 0, sizeof(calendar_rtc_iface));

   setting_region = 0; // auto
   setting_smpc_autortc = true;
   setting_smpc_autortc_lang = 0;
   setting_initial_scanline = 0;
   setting_last_scanline = 239;
   setting_initial_scanline_pal = 0;
   setting_last_scanline_pal = 287;

   /* The save-state size emitted by MDFNSS_SaveSM is data-driven --
    * the SMPC sub-state writes one SFORMAT block per attached I/O
    * device, and each device subclass (Control Pad / 3D Control Pad
    * / Mission Stick / Arcade Racer / Mouse / Twin Stick / Keyboard)
    * has a different SFORMAT.  Switching device type via
    * retro_set_controller_port_device therefore grows or shrinks
    * the serialized state size from one frame to the next.
    *
    * Without this hint, RetroArch's rewind buffer (which allocates
    * `retro_serialize_size()` bytes per frame at start-up) treats
    * a mid-session size change as "save state failed", invalidates
    * the buffer entries that pre-date the device switch, and
    * effectively rewinds only as far back as the moment the input
    * device was changed.  CORE_VARIABLE_SIZE tells the front-end
    * to size each rewind slot from the live serialize_size() rather
    * than the cached startup value, which keeps the rewind chain
    * intact across device changes.  See issue #21. */
   {
      uint64_t serial_quirks = RETRO_SERIALIZATION_QUIRK_CORE_VARIABLE_SIZE;
      environ_cb(RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS, &serial_quirks);
   }

   /* GET_INPUT_BITMASKS hint: when the front-end supports it,
    * input_update_with_bitmasks() can fetch all 14+ digital
    * JOYPAD buttons for a port in a single retro_input_state_t
    * call (passing RETRO_DEVICE_ID_JOYPAD_MASK as the id) instead
    * of one call per button.  At 12 ports * ~14 buttons per port,
    * that's the difference between ~12 and ~168 dispatch hops
    * across the libretro state-callback boundary per frame; the
    * win matters most on front-ends where that boundary is
    * non-trivial (netplay, replay-recording, runahead). */
   if (environ_cb(RETRO_ENVIRONMENT_GET_INPUT_BITMASKS, NULL))
      libretro_supports_bitmasks = true;

   {
      bool can_dupe = false;
      if (environ_cb(RETRO_ENVIRONMENT_GET_CAN_DUPE, &can_dupe))
         libretro_can_dupe = can_dupe;
   }

   check_system_specs();
}

/* beetle_saturn_link_cable, and whether the frontend gave the connector a
 * link bus: the SH-2 serial ports exist only with both. */
static bool link_cable_enabled = true;
static bool link_cable_attached;

void retro_reset(void)
{
   SS_Reset(true);
   link_sci_reset();
}

bool retro_load_game_special(unsigned type, const struct retro_game_info *info, size_t num)
{
   return false;
}

static void check_variables(bool startup)
{
   struct retro_variable var = {0};

   if (startup)
   {
      var.key = "beetle_saturn_cdimagecache";
      var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         cdimagecache = false;
         if (!strcmp(var.value, "enabled"))
            cdimagecache = true;
      }

      /* The DSP JIT switches are startup-only.  Every decoded SCU
       * ProgRAM[] / NextInstr entry encodes which dispatch scheme it
       * belongs to (C-handler offset vs JIT slot entered at a bias),
       * and DSP_DecodeInstruction picks the scheme from the live
       * setting; flipping it mid-run leaves the two mixed and the next
       * tail dispatch enters a C handler eight bytes in.  The SCSP side
       * likewise folds RBL/RBP into compiled code keyed on the setting.
       * Read them once at startup and ignore later changes; the option
       * text already says "Restart required". */
      if (startup)
      {
         var.key = "beetle_saturn_jit_scu";
         var.value = NULL;
         if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
         {
            if (!strcmp(var.value, "disabled"))
               setting_jit_scu = false;
            else
               setting_jit_scu = true;
         }

         var.key = "beetle_saturn_cpucache_emumode";
         var.value = NULL;
         setting_cpucache_override = -1;
         if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
         {
            if (!strcmp(var.value, "data")) setting_cpucache_override = CPUCACHE_EMUMODE_DATA;
            else if (!strcmp(var.value, "full")) setting_cpucache_override = CPUCACHE_EMUMODE_FULL;
         }

         var.key = "beetle_saturn_sh2_interleave";
         var.value = NULL;
         setting_sh2_interleave = 0;
         if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value && strcmp(var.value, "exact"))
            setting_sh2_interleave = atoi(var.value);
         /* Windows above 16 cycles starve the slave SH-2 (it executes far
          * fewer instructions and the game runs slow while the frame rate
          * rises); those values were removed from the option.  Clamp so a
          * stale config cannot reintroduce them. */
         if (setting_sh2_interleave > 16)
            setting_sh2_interleave = 16;

         var.key = "beetle_saturn_sh2_jit";
         var.value = NULL;
         if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
            setting_sh2_jit = !strcmp(var.value, "enabled");
         if (setting_sh2_jit)
         {
            if (getenv("SH2JIT_BLKSTATS"))
      fprintf(stderr, "SH2JIT blocks: entries=%llu compiles=%llu validation-misses=%llu uncompilable=%llu\n",
         (unsigned long long)SH2JIT_BlockStats[0], (unsigned long long)SH2JIT_BlockStats[1], (unsigned long long)SH2JIT_BlockStats[2], (unsigned long long)SH2JIT_BlockStats[3]);
   if (getenv("SH2JIT_COUNT")) SH2JIT_SetCounting(true);
            SS_SH2JIT_Init();
         }

         var.key = "beetle_saturn_jit_scsp";
         var.value = NULL;
         if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
         {
            if (!strcmp(var.value, "disabled"))
               setting_jit_scsp = false;
            else
               setting_jit_scsp = true;
         }
      }

      var.key = "beetle_saturn_shared_int";
      var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         if (!strcmp(var.value, "enabled"))
            shared_intmemory_toggle = true;
         else if (!strcmp(var.value, "disabled"))
            shared_intmemory_toggle = false;
      }

      var.key = "beetle_saturn_shared_ext";
      var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         if (!strcmp(var.value, "enabled"))
            shared_backup_toggle = true;
         else if (!strcmp(var.value, "disabled"))
            shared_backup_toggle = false;
      }

      var.key = "beetle_saturn_backup_memory_size";
      var.value = NULL;
      CART_Backup_SetSize(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var)
            && var.value && !strcmp(var.value, "4MB"));

      // Latch at startup only: retro_get_memory_size is queried by the
      // frontend once after retro_load_game, so toggling mid-game has no
      // effect until reload (hence "Restart required" in the option info).
      var.key = "beetle_saturn_save_method";
      var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         if (!strcmp(var.value, "libretro"))
            use_mednafen_save_method = false;
         else if (!strcmp(var.value, "mednafen"))
            use_mednafen_save_method = true;
      }
   }

   var.key = "beetle_saturn_link_cable";
   var.value = NULL;
   link_cable_enabled = !(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var)
         && var.value && !strcmp(var.value, "disabled"));
   SS_SCI_SetEnabled(link_cable_enabled && link_cable_attached);

   var.key = "beetle_saturn_region";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (!strcmp(var.value, "Auto Detect") || !strcmp(var.value, "auto"))
         setting_region = 0;
      else if (!strcmp(var.value, "Japan") || !strcmp(var.value, "jp"))
         setting_region = SMPC_AREA_JP;
      else if (!strcmp(var.value, "North America") || !strcmp(var.value, "na"))
         setting_region = SMPC_AREA_NA;
      else if (!strcmp(var.value, "Europe") || !strcmp(var.value, "eu"))
         setting_region = SMPC_AREA_EU_PAL;
      else if (!strcmp(var.value, "South Korea") || !strcmp(var.value, "kr"))
         setting_region = SMPC_AREA_KR;
      else if (!strcmp(var.value, "Asia (NTSC)") || !strcmp(var.value, "tw"))
         setting_region = SMPC_AREA_ASIA_NTSC;
      else if (!strcmp(var.value, "Asia (PAL)") || !strcmp(var.value, "as"))
         setting_region = SMPC_AREA_ASIA_PAL;
      else if (!strcmp(var.value, "Brazil") || !strcmp(var.value, "br"))
         setting_region = SMPC_AREA_CSA_NTSC;
      else if (!strcmp(var.value, "Latin America") || !strcmp(var.value, "la"))
         setting_region = SMPC_AREA_CSA_PAL;
   }

   var.key = "beetle_saturn_cart";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (!strcmp(var.value, "Auto Detect") || !strcmp(var.value, "auto"))
         setting_cart = CART__RESERVED;
      else if (!strcmp(var.value, "None") || !strcmp(var.value, "none"))
         setting_cart = CART_NONE;
      else if (!strcmp(var.value, "Backup Memory") || !strcmp(var.value, "backup"))
         setting_cart = CART_BACKUP_MEM;
      else if (!strcmp(var.value, "Extended RAM (1MB)") || !strcmp(var.value, "extram1"))
         setting_cart = CART_EXTRAM_1M;
      else if (!strcmp(var.value, "Extended RAM (4MB)") || !strcmp(var.value, "extram4"))
         setting_cart = CART_EXTRAM_4M;
      else if (!strcmp(var.value, "The King of Fighters '95") || !strcmp(var.value, "kof95"))
         setting_cart = CART_KOF95;
      else if (!strcmp(var.value, "Ultraman: Hikari no Kyojin Densetsu") || !strcmp(var.value, "ultraman"))
         setting_cart = CART_ULTRAMAN;
      else if (!strcmp(var.value, "Test Cartridge") || !strcmp(var.value, "test"))
         setting_cart = CART_TEST;
   }

   var.key = "beetle_saturn_multitap_port1";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      bool connected = false;
      if (!strcmp(var.value, "enabled"))
         connected = true;
      else if (!strcmp(var.value, "disabled"))
         connected = false;

      input_multitap(1, connected);
   }

   var.key = "beetle_saturn_multitap_port2";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      bool connected = false;
      if (!strcmp(var.value, "enabled"))
         connected = true;
      else if (!strcmp(var.value, "disabled"))
         connected = false;

      input_multitap(2, connected);
   }

   var.key = "beetle_saturn_opposite_directions";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (!strcmp(var.value, "enabled"))
         opposite_directions = true;
      else if (!strcmp(var.value, "disabled"))
         opposite_directions = false;
   }

   var.key = "beetle_saturn_midsync";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (!strcmp(var.value, "enabled"))
         setting_midsync = true;
      else if (!strcmp(var.value, "disabled"))
         setting_midsync = false;
   }

   var.key = "beetle_saturn_mpeg_card";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (!strcmp(var.value, "enabled"))
         setting_mpeg_card = true;
      else if (!strcmp(var.value, "disabled"))
         setting_mpeg_card = false;
   }

   var.key = "beetle_saturn_autortc";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (!strcmp(var.value, "enabled"))
         setting_smpc_autortc = 1;
      else if (!strcmp(var.value, "disabled"))
         setting_smpc_autortc = 0;
   }

   var.key = "beetle_saturn_autortc_lang";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (!strcmp(var.value, "english"))
         setting_smpc_autortc_lang = 0;
      else if (!strcmp(var.value, "german"))
         setting_smpc_autortc_lang = 1;
      else if (!strcmp(var.value, "french"))
         setting_smpc_autortc_lang = 2;
      else if (!strcmp(var.value, "spanish"))
         setting_smpc_autortc_lang = 3;
      else if (!strcmp(var.value, "italian"))
         setting_smpc_autortc_lang = 4;
      else if (!strcmp(var.value, "japanese"))
         setting_smpc_autortc_lang = 5;
   }

   var.key = "beetle_saturn_horizontal_overscan";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      h_mask = atoi(var.value);
   }

   var.key = "beetle_saturn_display_area";
   var.value = NULL;
   if (!environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var))
      var.value = NULL;
   active_area = var.value && !strcmp(var.value, "active");

   var.key = "beetle_saturn_initial_scanline";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      first_sl = atoi(var.value);
   }

   var.key = "beetle_saturn_last_scanline";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      last_sl = atoi(var.value);
   }

   var.key = "beetle_saturn_initial_scanline_pal";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      first_sl_pal = atoi(var.value);
   }

   var.key = "beetle_saturn_last_scanline_pal";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      last_sl_pal = atoi(var.value);
   }

   var.key = "beetle_saturn_horizontal_blend";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      bool newval = (!strcmp(var.value, "enabled"));
      DoHBlend = newval;
   }

   var.key = "beetle_saturn_internal_resolution";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      upscale_2x = (strcmp(var.value, "2x") == 0);
      VDP2_SetUpscale(upscale_2x);
   }

   var.key = "beetle_saturn_deinterlacer";
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      const bool off = (strcmp(var.value, "off") == 0);
      const bool progressive = (strcmp(var.value, "progressive") == 0);

      VDP2_SetDeinterlaceMode(progressive ? VDP2_DEINT_PROGRESSIVE :
            (off ? VDP2_DEINT_OFF : VDP2_DEINT_NORMAL));

#ifdef NEED_DEINTERLACER
      /* The 'deint' instance is itself #ifdef NEED_DEINTERLACER (declared
       * at file scope above), as are every other Deinterlacer_* call in
       * this TU (Init, ClearState, Process, GetType, Cleanup).  This
       * setting-handler chain was the lone exception, breaking the
       * NEED_DEINTERLACER=0 build.  VDP2_SetDeinterlaceMode stays
       * outside the gate -- VDP2 is the GPU subsystem and independent
       * of the SW deinterlacer. */
      if (strcmp(var.value, "bob") == 0)
         Deinterlacer_SetType(&deint, DEINT_BOB);
      else if (strcmp(var.value, "bob_offset") == 0)
         Deinterlacer_SetType(&deint, DEINT_BOB_OFFSET);
      else if (strcmp(var.value, "fastmad") == 0)
         Deinterlacer_SetType(&deint, DEINT_FASTMAD);
      else if (off || progressive)
         Deinterlacer_SetType(&deint, DEINT_OFF);
      else
         Deinterlacer_SetType(&deint, DEINT_WEAVE);
#endif
   }

   var.key = "beetle_saturn_mesh_transparency";
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      // Forwarded to VDP1_SetMeshImproved which sets a module-level
      // bool. PlotPixel reads it inside its MeshEn=true template
      // path. Called from the same thread that runs SH-2 / VDP1
      // rasterisation, so no synchronisation needed.
      VDP1_SetMeshImproved(strcmp(var.value, "enabled") == 0);
   }

   var.key = "beetle_saturn_analog_stick_deadzone";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      input_set_deadzone_stick(atoi(var.value));
   }

   var.key = "beetle_saturn_trigger_deadzone";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      input_set_deadzone_trigger(atoi(var.value));
   }

   var.key = "beetle_saturn_mouse_sensitivity";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      input_set_mouse_sensitivity(atoi(var.value));
   }

   var.key   = "beetle_saturn_virtuagun_input";
   var.value = NULL;

   if ( environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value )
   {
      if ( !strcmp(var.value, "Touchscreen") ) {
         setting_gun_input = SETTING_GUN_INPUT_POINTER;
      } else {
         setting_gun_input = SETTING_GUN_INPUT_LIGHTGUN;
      }
   }

   var.key = "beetle_saturn_virtuagun_crosshair";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (!strcmp(var.value, "Off"))
         setting_gun_crosshair = SETTING_GUN_CROSSHAIR_OFF;
      else if (!strcmp(var.value, "Cross"))
         setting_gun_crosshair = SETTING_GUN_CROSSHAIR_CROSS;
      else if (!strcmp(var.value, "Dot"))
         setting_gun_crosshair = SETTING_GUN_CROSSHAIR_DOT;
   }

   var.key = "beetle_saturn_crosshair_color_p1";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (strcmp(var.value, "red") == 0)
         setting_crosshair_color_p1 = 0xFF0000;
      else if (strcmp(var.value, "blue") == 0)
         setting_crosshair_color_p1 = 0x0080FF;
      else if (strcmp(var.value, "green") == 0)
         setting_crosshair_color_p1 = 0x00FF00;
      else if (strcmp(var.value, "orange") == 0)
         setting_crosshair_color_p1 = 0xFF8000;
      else if (strcmp(var.value, "yellow") == 0)
         setting_crosshair_color_p1 = 0xFFFF00;
      else if (strcmp(var.value, "cyan") == 0)
         setting_crosshair_color_p1 = 0x00FFFF;
      else if (strcmp(var.value, "pink") == 0)
         setting_crosshair_color_p1 = 0xFF00FF;
      else if (strcmp(var.value, "purple") == 0)
         setting_crosshair_color_p1 = 0x8000FF;
      else if (strcmp(var.value, "black") == 0)
         setting_crosshair_color_p1 = 0x000000;
      else if (strcmp(var.value, "white") == 0)
         setting_crosshair_color_p1 = 0xFFFFFF;
   }

   var.key = "beetle_saturn_crosshair_color_p2";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (strcmp(var.value, "red") == 0)
         setting_crosshair_color_p2 = 0xFF0000;
      else if (strcmp(var.value, "blue") == 0)
         setting_crosshair_color_p2 = 0x0080FF;
      else if (strcmp(var.value, "green") == 0)
         setting_crosshair_color_p2 = 0x00FF00;
      else if (strcmp(var.value, "orange") == 0)
         setting_crosshair_color_p2 = 0xFF8000;
      else if (strcmp(var.value, "yellow") == 0)
         setting_crosshair_color_p2 = 0xFFFF00;
      else if (strcmp(var.value, "cyan") == 0)
         setting_crosshair_color_p2 = 0x00FFFF;
      else if (strcmp(var.value, "pink") == 0)
         setting_crosshair_color_p2 = 0xFF00FF;
      else if (strcmp(var.value, "purple") == 0)
         setting_crosshair_color_p2 = 0x8000FF;
      else if (strcmp(var.value, "black") == 0)
         setting_crosshair_color_p2 = 0x000000;
      else if (strcmp(var.value, "white") == 0)
         setting_crosshair_color_p2 = 0xFFFFFF;
   }

   SMPC_SetCrosshairsColor(0, setting_crosshair_color_p1);
   SMPC_SetCrosshairsColor(1, setting_crosshair_color_p2);

   /* ST-V's hammer/gun-control scheme owns its own IODevice on stvio's
    * side (separate from SMPC's per-port virtual ports), so the same
    * p1 colour needs to be forwarded to the stvio gun.  Safe to call
    * unconditionally -- STVIO_SetCrosshairsColor no-ops when the gun
    * isn't allocated (non-ST-V games, or before STVIO_Init has run). */
   STVIO_SetCrosshairsColor(0, setting_crosshair_color_p1);
}

/* =====================================================================
 * ST-V .zip content support
 * =====================================================================
 *
 * MAME-style multi-file ROM archives are the universal distribution
 * format for ST-V games.  The frontend (RetroArch) may auto-extract
 * the archive, but its extractor matches files inside the zip against
 * the core's valid_extensions -- ST-V ROM filenames (`epr20825.13`,
 * `mpr20826.1`, ...) match nothing in our list, so the frontend errors
 * out with "Failed to extract content from compressed file" before the
 * core sees anything.
 *
 * Handle .zip content paths in-core via zip_reader:
 *
 *   1. Detect `.zip` extension on the supplied path.
 *   2. Open the archive, enumerate its entries.
 *   3. Use DB_LookupSTV_ByPredicate to find which ST-V game these
 *      ROMs belong to -- the predicate consults zip_find() per
 *      candidate rom_layout filename.
 *   4. Hand cart/stv.c an STVROMSource that reads each rom_layout
 *      file straight out of the open archive, decompressed into the
 *      cart's ROM where its layout allows: no copy on disk, and each
 *      whole entry checked against its CRC-32. */

/* Predicate context for DB_LookupSTV_ByPredicate -- pass a zip_archive
 * and zip_find() per candidate filename. */
struct stv_zip_lookup_ctx
{
   zip_archive *za;
   /* Head CRCs already worked out, by entry: several games ask for
    * the same generic name (ic22.bin). */
   const struct zip_entry *head_entry[8];
   uint32_t                head_crc[8];
   unsigned                head_count;
};

static bool stv_zip_has_file(void *ctx, const char *fname, uint32_t head_crc32)
{
   struct stv_zip_lookup_ctx *c  = (struct stv_zip_lookup_ctx*)ctx;
   const struct zip_entry    *ze = zip_find(c->za, fname);
   uint8_t                    head[0x80];
   uint32_t                   len;
   uint32_t                   crc;
   unsigned                   i;

   if (!ze)
      return false;
   if (!head_crc32)
      return true;

   for (i = 0; i < c->head_count; i++)
   {
      if (c->head_entry[i] == ze)
         return c->head_crc[i] == head_crc32;
   }

   /* Same check as the bare-file DB_LookupSTV: CRC32 of the first 128
    * bytes, decoded only that far. */
   len = ze->uncompressed_size < sizeof(head) ? ze->uncompressed_size : (uint32_t)sizeof(head);
   if (!zip_extract_head(c->za, ze, head, len))
      return false;
   crc = crc32_zip(0, head, len);

   if (c->head_count < sizeof(c->head_entry) / sizeof(c->head_entry[0]))
   {
      c->head_entry[c->head_count] = ze;
      c->head_crc[c->head_count]   = crc;
      c->head_count++;
   }

   return crc == head_crc32;
}

/* STVROMSource reader over an open ST-V zip.  An entry the same size as
 * its slot decompresses straight into place and is checked against its
 * CRC-32; a longer one gives its first `size` bytes, as a file would.
 * Not static: tools/stv_rom_load_test.c loads through it. */
bool stv_zip_read_rom(void *ctx, const char *fname, uint8_t *dst, uint32_t size);
bool stv_zip_read_rom(void *ctx, const char *fname, uint8_t *dst, uint32_t size)
{
   zip_archive            *za = (zip_archive*)ctx;
   const struct zip_entry *ze = zip_find(za, fname);

   if (!ze)
   {
      log_cb(RETRO_LOG_ERROR,
            "ST-V zip: archive missing required ROM \"%s\".\n", fname);
      return false;
   }
   if (ze->uncompressed_size < size)
   {
      log_cb(RETRO_LOG_ERROR,
            "ST-V zip: ROM \"%s\" shorter than expected (%u of %u bytes).\n",
            fname, ze->uncompressed_size, size);
      return false;
   }
   if (ze->uncompressed_size == size ? !zip_extract(za, ze, dst)
                                     : !zip_extract_head(za, ze, dst, size))
   {
      log_cb(RETRO_LOG_ERROR,
            "ST-V zip: extract failed for \"%s\" (CRC mismatch?).\n", fname);
      return false;
   }
   return true;
}

/* view_rom over an open ST-V zip: a stored entry, in the archive's
 * mapping.  Not static: tools/stv_rom_load_test.c loads through it. */
const uint8_t *stv_zip_view_rom(void *ctx, const char *fname, uint32_t size, void **hold);
const uint8_t *stv_zip_view_rom(void *ctx, const char *fname, uint32_t size, void **hold)
{
   zip_archive            *za = (zip_archive*)ctx;
   const struct zip_entry *ze = zip_find(za, fname);

   (void)hold;
   if (!ze || ze->uncompressed_size < size)
      return NULL;
   return zip_view(za, ze);
}

/* Opens `zip_path` into `za` and identifies its ST-V game.  On success
 * the archive stays open for stv_zip_read_rom; the caller closes it. */
static const struct STVGameInfo* identify_stv_zip_content(
      zip_archive *za, const char *zip_path)
{
   struct stv_zip_lookup_ctx    pred_ctx;
   const struct STVGameInfo    *sgi;

   if (!zip_open(za, zip_path))
   {
      log_cb(RETRO_LOG_ERROR, "ST-V zip: failed to open archive \"%s\".\n", zip_path);
      return NULL;
   }

   memset(&pred_ctx, 0, sizeof(pred_ctx));
   pred_ctx.za = za;
   sgi         = DB_LookupSTV_ByPredicate(stv_zip_has_file, &pred_ctx);
   if (!sgi)
   {
      log_cb(RETRO_LOG_ERROR,
            "ST-V zip: no ST-V game in DB matches the contents of \"%s\".\n",
            zip_path);
      zip_close(za);
      return NULL;
   }

   log_cb(RETRO_LOG_INFO, "ST-V zip: identified as \"%s\".\n", sgi->name);
   return sgi;
}

/* beetle_saturn_cpucache_emumode: a user override of the per-game
 * database's cache emulation mode, applied at every InitCommon path. */
static unsigned apply_cpucache_override(unsigned db_mode)
{
   if (setting_cpucache_override < 0)
      return db_mode;
   log_cb(RETRO_LOG_INFO, "CPU cache emulation mode overridden by core option.\n");
   return (unsigned)setting_cpucache_override;
}

static bool MDFNI_LoadGame(const char *name)
{
   unsigned horrible_hacks   = 0;
   // .. safe defaults
   unsigned region           = SMPC_AREA_NA;
   int cart_type             = CART_BACKUP_MEM;
   unsigned cpucache_emumode = CPUCACHE_EMUMODE_DATA;

   // always set this.
   MDFNGameInfo = &EmulatedSS;

   size_t name_len = strlen(name);

   // check for a valid file extension
   if (name_len > 3)
   {
      const char *ext = name + name_len - 3;

      // supported extension?
      if ((!strcasecmp( ext, "ccd" )) ||
          (!strcasecmp( ext, "chd" )) ||
          (!strcasecmp( ext, "cue" )) ||
          (!strcasecmp( ext, "toc" )) ||
          (!strcasecmp( ext, "m3u" )) )
      {
         uint8_t fd_id[16];
         char sgid[16 + 1]     = { 0 };
         char sgname[0x70 + 1] = { 0 };
         char sgarea[0x10 + 1] = { 0 };

         if (disc_load_content(name, fd_id, sgid, sgname, sgarea, cdimagecache))
         {
            /* CD/m3u content successfully loaded.  Register the
             * disc-control vtable with RetroArch now that we know
             * we actually have discs to control.  ST-V .zip content
             * never reaches this branch, so its boot stays free of
             * the spurious 'Failed to set last used disc' toast. */
            disc_register_environment(environ_cb);

            log_cb(RETRO_LOG_INFO, "Game ID is: %s\n", sgid);

            // test discs?
            bool discs_ok = true;
            if (setting_disc_test)
               discs_ok = DiscSanityChecks();

            if (discs_ok)
            {
               DetectRegion(&region);

               DB_Lookup(NULL, sgid, sgname, sgarea, fd_id, &region, &cart_type, &cpucache_emumode);
               horrible_hacks = DB_LookupHH(sgid, fd_id);

               // forced region setting?
               if (setting_region != 0)
                  region = setting_region;

               // forced cartridge setting?
               if (setting_cart != CART__RESERVED)
                  cart_type = setting_cart;

               // GO!
               if (InitCommon(apply_cpucache_override(cpucache_emumode),
                    horrible_hacks, cart_type, region,
                    NULL, NULL, NULL))
               {
                  MDFN_LoadGameCheats();
                  return true;
               }

               // OK it's really bad. Probably don't 
               // have a BIOS if InitCommon
               // fails. We can't continue as an 
               // emulator and will show a blank
               // screen.

               disc_cleanup();
               return false;
            } // discs okay?

         } // load content

      } // supported extension?

   } // valid name?

   //
   // Not a disc image. Try ST-V: open the file and ask the ST-V game DB
   // whether the filename + first 128 bytes match a known ROM set. The
   // STV game database (DB_LookupSTV) handles the file-extension and
   // CRC32 disambiguation internally -- much simpler than maintaining
   // a separate filename-list check here.
   //
   // .zip content takes a different sub-path: identify_stv_zip_content
   // identifies the game via DB_LookupSTV_ByPredicate (zip_find as the
   // resolver), and InitCommon then reads the rom_layout files straight
   // out of the open archive through an STVROMSource.
   //
   if (name && name[0])
   {
      /* zip path: detect ".zip" suffix and InitCommon reading the
       * ROMs from the archive.  No fall-through to the cdstream-based
       * bare-file detection -- if the archive opens but isn't ST-V,
       * we want a clear "no game matched" error rather than a
       * second pass that tries to interpret the zip-as-binary. */
      size_t nlen = strlen(name);
      if (nlen >= 4 && !strcasecmp(name + nlen - 4, ".zip"))
      {
         zip_archive                stv_za;
         const struct STVGameInfo  *sgi =
            identify_stv_zip_content(&stv_za, name);

         if (sgi)
         {
            struct STVROMSource stv_src;
            bool                stv_ok;

            log_cb(RETRO_LOG_INFO, "ST-V game: %s\n", sgi->name);

            region            = sgi->area;
            cart_type         = CART_STV;
            cpucache_emumode  = CPUCACHE_EMUMODE_FULL;
            horrible_hacks    = 0;

            stv_src.read_rom   = stv_zip_read_rom;
            stv_src.view_rom   = stv_zip_view_rom;
            stv_src.unview_rom = NULL;
            stv_src.ctx        = &stv_za;

            /* main_fname is for log/error context only (cart/stv.c
             * walks rom_layout independently); pass rom_layout[0].fname
             * as the natural "lead" file. */
            stv_ok = InitCommon(apply_cpucache_override(cpucache_emumode), horrible_hacks, cart_type,
                                region, &stv_src, sgi->rom_layout[0].fname, sgi);
            zip_close(&stv_za);
            if (stv_ok)
            {
               MDFN_LoadGameCheats();
               return true;
            }
            log_cb(RETRO_LOG_ERROR, "ST-V InitCommon failed.\n");
            return false;
         }
         /* zip opened but no ST-V game matched, OR open failed: fall
          * through to BIOS drop.  identify_stv_zip_content has already
          * logged the specific reason. */
      }
      else
      {
         /* Bare-file path: the historic detection.  cdstream_open
          * the file, DB_LookupSTV with the first 128 bytes for
          * head_crc32 disambiguation. */
         cdstream stvfs;
         if (cdstream_open(&stvfs, name))
         {
            // Extract directory + basename. path_basedir mutates its
            // argument so work on a scratch copy.
            char dir_buf[4096];
            strncpy(dir_buf, name, sizeof(dir_buf) - 1);
            dir_buf[sizeof(dir_buf) - 1] = '\0';
            fill_pathname_basedir(dir_buf, name, sizeof(dir_buf));
            // path_basedir leaves a trailing slash; trim it so cart/stv.c's
            // JoinPath doesn't double up.
            size_t dirlen = strlen(dir_buf);
            while (dirlen && (dir_buf[dirlen - 1] == '/' || dir_buf[dirlen - 1] == '\\'))
               dir_buf[--dirlen] = '\0';

            const char* base = path_basename(name);

            const struct STVGameInfo* sgi = DB_LookupSTV(base ? base : "", &stvfs);

            cdstream_close(&stvfs);

            if (sgi)
            {
               // ST-V game recognised. Region comes from the game DB
               // (cabinet region; affects BIOS selection); cart_type is
               // forced to CART_STV. cpucache_emumode and horrible_hacks
               // are pinned to FULL / VDP1RWDRAWSLOWDOWN since upstream
               // hardcodes these for ST-V (the per-game CemuDB / HHDB
               // tables don't cover ST-V).
               log_cb(RETRO_LOG_INFO, "ST-V game: %s\n", sgi->name);

               region            = sgi->area;
               cart_type         = CART_STV;
               cpucache_emumode  = CPUCACHE_EMUMODE_FULL;
               horrible_hacks    = 0; // HORRIBLEHACK_VDP1RWDRAWSLOWDOWN if exposed

               struct STVROMSource stv_src;

               stv_src.read_rom   = CART_STV_ReadROMFromDir;
               stv_src.view_rom   = CART_STV_ViewROMFromDir;
               stv_src.unview_rom = CART_STV_UnviewROMFromDir;
               stv_src.ctx        = dir_buf;

               if (InitCommon(apply_cpucache_override(cpucache_emumode), horrible_hacks, cart_type,
                              region, &stv_src, base, sgi))
               {
                  MDFN_LoadGameCheats();
                  return true;
               }
               log_cb(RETRO_LOG_ERROR, "ST-V InitCommon failed.\n");
               return false;
            }
         }
      }
      // Open or lookup failed; fall through to BIOS drop below.
   }

   //
   // Drop to BIOS

   disc_cleanup();

   // forced region setting?
   if (setting_region != 0)
      region = setting_region;

   // forced cartridge setting?
   if (setting_cart != CART__RESERVED)
      cart_type = setting_cart;

   // Initialise with safe parameters
   if (!InitCommon(apply_cpucache_override(cpucache_emumode), horrible_hacks, cart_type, region, NULL, NULL, NULL))
      return false;

   MDFN_LoadGameCheats();

   return true;
}

bool retro_load_game(const struct retro_game_info *info)
{
   char tocbasepath[4096];

   if (!info)
      return false;

   input_init_env(environ_cb);

   enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
   if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt))
      return false;

   extract_basename(retro_cd_base_name,       info->path, sizeof(retro_cd_base_name));
   extract_directory(retro_cd_base_directory, info->path, sizeof(retro_cd_base_directory));

   /* fill_pathname_join + strlcat instead of a single snprintf:
    * the format-string form makes GCC 13 sum the worst case of both
    * 4096-byte source buffers (8196 bytes into 4096,
    * -Wformat-truncation) even though dir and base name both derive
    * from the same info->path and can't jointly exceed it.  The
    * strlcpy-based join also fixes a latent quirk: with an empty
    * directory the old code produced a rooted "/<name>.toc" instead
    * of a relative path. */
   fill_pathname_join(tocbasepath, retro_cd_base_directory, retro_cd_base_name, sizeof(tocbasepath));
   strlcat(tocbasepath, ".toc", sizeof(tocbasepath));

   if (!strstr(tocbasepath, "cdrom://") && filestream_exists(tocbasepath))
      snprintf(retro_cd_path, sizeof(retro_cd_path), "%s", tocbasepath);
   else
      snprintf(retro_cd_path, sizeof(retro_cd_path), "%s", info->path);

   check_variables(true);
   //make sure shared memory cards and save states are enabled only at startup
   shared_intmemory = shared_intmemory_toggle;
   shared_backup = shared_backup_toggle;

   // Let's try to load the game. If this fails then things are very wrong.
   if (MDFNI_LoadGame(retro_cd_path) == false)
      return false;

   /* The Communication Connector, on a frontend that hosts a link bus. */
   link_cable_attached = link_sci_attach(environ_cb);
   SS_SCI_SetEnabled(link_cable_enabled && link_cable_attached);

   // MDFN_LoadGameCheats() was called here previously, but MDFNI_LoadGame
   // already invokes it at the end of its success path. The duplicate
   // call was redundant (and potentially harmful if it ever becomes
   // non-idempotent).

   alloc_surface();

   {
      struct retro_variable var = { "beetle_saturn_renderer", NULL };

      rhi_ready = false;
      rhi       = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
         rhi = rhi_select(var.value, environ_cb, log_cb);
      /* A frontend without the context leaves the software renderer */
      if (rhi && !rhi->setup(environ_cb, rhi_context_reset, rhi_context_destroy))
      {
         log_cb(RETRO_LOG_WARN, "[RHI] The frontend has no context for the \"%s\" renderer: using the software renderer.\n", rhi->name);
         rhi = NULL;
      }
   }

#ifdef NEED_DEINTERLACER
   PrevInterlaced = false;
   Deinterlacer_ClearState(&deint);
#endif

   input_init();

   disc_select(disk_get_image_index());

   frame_count = 0;

   // Reset geometry trackers so the first SET_GEOMETRY of the new game
   // always fires; otherwise leftover values from a previous game could
   // accidentally match and the frontend would keep using the wrong
   // base width/height from retro_get_system_av_info.
   cur_width = 0;
   cur_height = 0;
   game_width = 0;
   game_height = 0;
   game_first_line = 0;
   game_active_area = false;
   game_steady = false;
   memset(&game_geometry, 0, sizeof(game_geometry));

   struct retro_core_option_display option_display;
   option_display.visible = false;
   if (is_pal)
   {
      option_display.key = "beetle_saturn_initial_scanline";
      environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &option_display);
      option_display.key = "beetle_saturn_last_scanline";
      environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &option_display);
   }
   else
   {
      option_display.key = "beetle_saturn_initial_scanline_pal";
      environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &option_display);
      option_display.key = "beetle_saturn_last_scanline_pal";
      environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &option_display);
   }

   return true;
}

void retro_unload_game(void)
{
#ifdef SS_DIAG_COUNTERS
   if (getenv("SS_DIAG"))
   {
      extern uint64_t SS_DiagSteps[2];
      fprintf(stderr, "SS_DIAG: master steps=%llu slave steps=%llu\n",
         (unsigned long long)SS_DiagSteps[0], (unsigned long long)SS_DiagSteps[1]);
   }
#endif
   if (getenv("SH2JIT_COUNT"))
      fprintf(stderr, "SH2JIT: native=%llu chains=%llu fallback=%llu (native/instr=%.1f%%, avg chain=%.2f)\n",
         (unsigned long long)SH2JIT_NativeCount, (unsigned long long)SH2JIT_ChainCount, (unsigned long long)SH2JIT_FallbackCount,
         100.0 * SH2JIT_NativeCount / (double)(SH2JIT_NativeCount + SH2JIT_FallbackCount + 1),
         SH2JIT_NativeCount / (double)(SH2JIT_ChainCount + 1));
   if (rhi)
      log_cb(RETRO_LOG_INFO, "[RHI] The \"%s\" renderer mixed %u frames and showed %u of the software renderer's.\n",
            rhi->name, rhi_frames_mixed, rhi_frames_shown);
   rhi_frames_mixed = rhi_frames_shown = 0;

   link_sci_detach();
   link_cable_attached = false;
   SS_SCI_SetEnabled(false);

   if(!MDFNGameInfo)
      return;

   MDFN_FlushGameCheats();

   CloseGame();

   MDFNMP_Kill();

   MDFNGameInfo = NULL;

   disc_cleanup();

   retro_cd_base_directory[0] = '\0';
   retro_cd_path[0]           = '\0';
   retro_cd_base_name[0]      = '\0';

   // The save-state size cache is keyed on the loaded cart config
   // (cart NV layout, multitap setup, etc.). Different games can yield
   // different sizes, so invalidate on unload to force a fresh
   // measurement on the next load.
   extern size_t serialize_size;
   serialize_size = 0;
}

// current_frame_is_sim is set at the top of retro_run() to indicate
// whether this retro_run call is a run-ahead simulation pass (frame
// the frontend will throw away) vs a real visible frame. MidSync
// consults this to decide whether to re-poll input mid-frame -- see
// MDFN_MidSync below for the full rationale.
static bool current_frame_is_sim = false;

/* RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER: a buffer of the
 * frontend's own that this frame renders into instead of surf, so under
 * threaded video the frame is presented without a full-frame copy.
 *
 * The pointer, width, height and pitch the frontend lends go back to
 * video_cb exactly as lent - libretro leaves anything else undefined,
 * and released frontends do break on an offset pointer or another
 * size. So the loan is asked for at the geometry the frontend will
 * show, which is last frame's output size, and lent_surf is that
 * window of the scanout: row 0 is scanout line linevisfirst, a row is
 * game_width pixels. The renderer clips to the window
 * (MDFN_Surface_Line, surface->w); a frame that comes out at another
 * geometry is duped rather than pushed at a size the loan was not
 * asked for, and the next frame's loan has the new size.
 *
 * An interlaced picture is lent when every row of the output comes
 * from this frame's field: Off and Progressive (the renderer writes
 * both rows of a pair), Bob (the field alone, folded into the loan's
 * consecutive rows by the surface, so the deinterlacer copies nothing)
 * and Bob (Offset) (the deinterlacer fills the other rows from this
 * field, in the loan). Weave and FastMAD show the previous frame's
 * field as well, which only the core's own surface keeps, so those
 * render into surf as before. A loan is made for the interlace state
 * the previous frame settled on; a frame that switches is duped.
 *
 * Declined, and the frame renders into surf, when the frontend has no
 * buffer to lend or offers another format or an unusable pitch; for a
 * run-ahead simulation frame nobody will see; and with a horizontal
 * overscan mask, which would start the window inside a row.
 *
 * With Active Area the window follows the game: it is the last frame's
 * active lines, lent once two frames in a row came out alike. A game
 * that changes its picture on every frame is therefore never lent to
 * and never duped; one that changes it now and then dupes that frame,
 * as a change of width does with Fixed Scanlines. */
static MDFN_Surface lent_surf;
static bool         last_frame_interlaced;
/* The previous frame had two rows for each scanline (2x). */
static bool         last_frame_line_double;
/* The previous frame's interlace state went through the deinterlacer
 * (or was progressive): PrevInterlaced describes its output. */
static bool         last_frame_settled;
static bool         lent_interlaced;
static size_t       lent_pitch;

static bool interlace_lendable(void)
{
#ifdef NEED_DEINTERLACER
   const unsigned dt = Deinterlacer_GetType(&deint);
   return dt == DEINT_OFF || dt == DEINT_BOB || dt == DEINT_BOB_OFFSET;
#else
   return false;
#endif
}

static MDFN_Surface *acquire_lent_surface(unsigned linevisfirst)
{
   struct retro_framebuffer fb;

   /* A frame that misses its loan's geometry is duped. A hardware renderer
    * draws in the frontend's target, not in its memory. */
   if (!surf || !environ_cb || !libretro_can_dupe || current_frame_is_sim || rhi)
      return NULL;
   if (last_frame_interlaced && (!last_frame_settled || !interlace_lendable()))
      return NULL;
   if (active_area != game_active_area || !game_width || !game_height)
      return NULL;
   if (active_area ? !game_steady : h_mask != 0)
      return NULL;
   if (active_area)
      linevisfirst = game_first_line;

   memset(&fb, 0, sizeof(fb));
   fb.width        = game_width;
   fb.height       = game_height;
   /* Read as well as write: the renderer's line mirror and blend
    * read back what it scanned out this frame. */
   fb.access_flags = RETRO_MEMORY_ACCESS_WRITE | RETRO_MEMORY_ACCESS_READ;

   if (   !environ_cb(RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER, &fb)
       || !fb.data
       || fb.format != RETRO_PIXEL_FORMAT_XRGB8888
       || (fb.pitch & (sizeof(uint32_t) - 1))
       || fb.pitch < (size_t)game_width * sizeof(uint32_t)
       || fb.pitch > (size_t)1 << 20
       || !(fb.memory_flags & RETRO_MEMORY_TYPE_CACHED))
      return NULL;

   lent_surf.pixels     = (uint32_t*)fb.data;
   lent_surf.w          = (int32_t)game_width;
   lent_surf.h          = (int32_t)game_height;
   lent_surf.pitchinpix = (int32_t)(fb.pitch / sizeof(uint32_t));
   lent_surf.y0         = (int32_t)(linevisfirst << (PrevInterlaced || last_frame_line_double));
   /* Bob: one field at half height */
   lent_surf.fold       = (last_frame_interlaced && !PrevInterlaced) ? 1 : 0;
   lent_interlaced      = last_frame_interlaced;
   lent_pitch           = fb.pitch;
   return &lent_surf;
}

static void get_geometry(struct retro_game_geometry *geometry, bool pal,
      unsigned width, unsigned height)
{
   geometry->base_width   = width;
   geometry->base_height  = height;
   geometry->max_width    = MEDNAFEN_CORE_GEOMETRY_MAX_W;
   geometry->max_height   = MEDNAFEN_CORE_GEOMETRY_MAX_H;
   if (active_area)
      geometry->aspect_ratio = 4.0f / 3.0f;
   else
   {
      float ar = 352.0f / (pal ? 256.0f : 240.0f);
      ar *= 6.0f / 7.0f;
      ar *= (pal ? 288.0f : 240.0f) / height;
      ar /= 352.0f / (352 - h_mask);
      geometry->aspect_ratio = ar;
   }
}

void retro_run(void)
{
   bool updated = false;
   bool hires_h_mode;
   unsigned overscan_mask;
   unsigned linevisfirst, linevislast;
   unsigned field_height;
   unsigned width_row = 0;
   unsigned frame_width;
   unsigned crop_width;
   bool first_line_kept;
   // width/height/game_width/game_height are file-scope statics now;
   // see comment near their declaration. The previous function-local
   // statics persisted across retro_unload_game / retro_load_game and
   // could prevent a needed SET_GEOMETRY when a new game happened to
   // start with the same dimensions as the previous one.

   // Decide once, up front, whether this retro_run is a run-ahead
   // simulation pass (video disabled => the frame will be discarded).
   // The decision is used in two places: by MDFN_MidSync to decide
   // whether to re-poll input mid-frame (skip on sim frames so the
   // simulated input timeline matches the eventual visible frame's
   // timeline), and by the BRAM / cart-NV flush block at the bottom
   // of this function to skip disk writes during simulation.
   {
      int av_enable = 0x3; /* default: video + audio enabled */
      if (environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &av_enable))
         current_frame_is_sim = !(av_enable & 1);
      else
         current_frame_is_sim = false;
   }

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated)
      check_variables(false);

   linevisfirst = is_pal ? first_sl_pal : first_sl;
   linevislast  = is_pal ? last_sl_pal : last_sl;

   // Keep the counters at 0 so that they don't display a bogus
   // value if this option is enabled later on
   frame_count = 0;

   input_poll_cb();

   if (libretro_supports_bitmasks)
      input_update_with_bitmasks(input_state_cb);
   else
      input_update(input_state_cb);

   // rects is 2.3KB; previously declared 'static' for no good reason
   // (it's fully written by Emulate each frame). Plain stack-local now.
   int32_t rects[MEDNAFEN_CORE_GEOMETRY_MAX_H];
   rects[0] = ~0;

   /* Was `EmulateSpecStruct spec;` relying on the C++ default
    * member initializers in git.h's struct EmulateSpecStruct.  After
    * the factor-out to the C-compat mednafen/emuspec.h those
    * defaults are gone; this explicit zero-init produces the same
    * semantics: surface/LineWidths NULL, InterlaceOn/Field/skip
    * false, sizes/cycles 0. */
   EmulateSpecStruct spec = {0};
   /* The frontend's buffer when it lends one, else the core's own. */
   MDFN_Surface *frame_surf = acquire_lent_surface(linevisfirst);
   const bool lent          = (frame_surf != NULL);
   if (!lent)
      frame_surf = surf;
   spec.surface = frame_surf;
   spec.LineWidths = rects;
   spec.SoundBufSize = 0;
   VDP2REND_SetActiveArea(active_area);
   /* The frame the hardware renderer mixes. A light gun's crosshair is drawn
    * in the surface's pixels, so its frames are mixed in software. */
   if (rhi_ready && !current_frame_is_sim && !input_has_gun())
      spec.RhiFrame = rhi->frame_begin();

   EmulateSpecStruct *espec = (EmulateSpecStruct*)&spec;

   link_sci_frame_begin();
   Emulate(espec);
   link_sci_frame_end();

   field_height = linevislast + 1 - linevisfirst;
   if (active_area)
   {
      const unsigned rows_shift = spec.InterlaceOn || spec.LineDouble;

      linevisfirst = spec.DisplayRect.y >> rows_shift;
      field_height = spec.DisplayRect.h >> rows_shift;
      width_row = spec.DisplayRect.y + (spec.InterlaceOn && spec.InterlaceField);
   }

   /* Before the deinterlacer clears it: next frame's lend decision. */
   last_frame_interlaced = spec.InterlaceOn;
   last_frame_line_double = spec.LineDouble;
   /* The loan was made for this interlace state, and for a folded or
    * full-height picture as the deinterlacer now produces it. */
   last_frame_settled    = !lent || lent_interlaced == spec.InterlaceOn;
#ifdef NEED_DEINTERLACER
   if (lent && spec.InterlaceOn)
      last_frame_settled = last_frame_settled
         && (frame_surf->fold != 0) == (Deinterlacer_GetType(&deint) == DEINT_BOB);

   /* A loan not made for this frame's shape holds a field misplaced:
    * the frame is duped below, and the next one renders into surf
    * with the deinterlacer started fresh. */
   if (spec.InterlaceOn && last_frame_settled)
   {
      if (!PrevInterlaced || active_area != game_active_area ||
          (active_area && (linevisfirst != game_first_line ||
                           rects[width_row] != (int32_t)game_width ||
                           field_height != (game_height >> PrevInterlaced))))
         Deinterlacer_ClearState(&deint);

      Deinterlacer_Process(&deint, spec.surface, &spec.DisplayRect, spec.LineWidths, spec.InterlaceField);

      // PrevInterlaced governs whether the libretro output presents at
      // full interlaced height (true) or half-height (false). WEAVE,
      // BOB_OFFSET, FASTMAD, and OFF all produce a full-height surface;
      // only BOB compacts to half-height.
      {
         const unsigned dt = Deinterlacer_GetType(&deint);
         PrevInterlaced = (dt == DEINT_WEAVE
                        || dt == DEINT_BOB_OFFSET
                        || dt == DEINT_FASTMAD
                        || dt == DEINT_OFF);
      }

      spec.InterlaceOn = false;
      spec.InterlaceField = 0;
   }
   else
      PrevInterlaced = false;

#endif
   const void *fb      = NULL;
   const uint32_t *pix = surf->pixels;
   size_t pitch        = FB_WIDTH * sizeof(uint32_t);

   frame_width   = rects[width_row];
   hires_h_mode  = frame_width == 704 || upscale_2x;
   crop_width    = active_area ? 0 : h_mask << hires_h_mode;
   overscan_mask = crop_width ? (h_mask >> 1) << hires_h_mode : 0;
   cur_width     = frame_width - crop_width;
   cur_height    = field_height << (PrevInterlaced || spec.LineDouble);

   /* Where an Active Area loan was made for: the last frame's first line. */
   first_line_kept = !active_area || linevisfirst == game_first_line;
   game_steady     = first_line_kept && cur_width == game_width
      && cur_height == game_height && active_area == game_active_area;

   if (cur_width != game_width || cur_height != game_height || active_area != game_active_area)
   {
      struct retro_game_geometry geometry;

      /* The base size is the native one, 320 or 352 dots by the lines of
       * a field, as with Fixed Scanlines: a frontend that scales by whole
       * numbers of it keeps its scale when the game goes to a 640 or 704
       * wide or an interlaced picture, or at 2x. */
      get_geometry(&geometry, is_pal,
            active_area ? (cur_width > 352 ? cur_width >> 1 : cur_width) : 352 - h_mask,
            field_height);
      if (memcmp(&geometry, &game_geometry, sizeof(geometry)))
      {
         environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geometry);
         game_geometry = geometry;
      }
      game_width  = cur_width;
      game_height = cur_height;
   }
   game_active_area = active_area;
   game_first_line = linevisfirst;
   /* Pointer and gun coordinates use the native height. At 2x it can change
    * while the size of the picture stays the same. */
   input_set_geometry(active_area ? field_height : cur_height >> spec.LineDouble,
         active_area ? (int)linevisfirst
                     : (int)(cur_height >> spec.LineDouble) - 240);

   if (rhi)
   {
      /* Nothing to show without the context, or for a frame nobody sees */
      if (rhi_ready && !current_frame_is_sim)
      {
         rhi_present_t present;

         if (spec.RhiMixed)
            rhi_frames_mixed++;
         else
            rhi_frames_shown++;
         present.pixels = spec.RhiMixed ? NULL : surf->pixels;
         present.origin = RHI_PACK(overscan_mask, linevisfirst << (PrevInterlaced || spec.LineDouble));
         present.size   = RHI_PACK(game_width, game_height);
         rhi->present(&present);
         fb = RETRO_HW_FRAME_BUFFER_VALID;
      }
      video_cb(fb, game_width, game_height, 0);
   }
   else if (lent)
   {
      /* Back as lent, or not at all: a frame at another geometry than
       * the loan's is a dupe. */
      pitch = lent_pitch;
      if (     last_frame_settled
            && first_line_kept
            && cur_width  == (unsigned)frame_surf->w
            && cur_height == (unsigned)frame_surf->h)
         fb = frame_surf->pixels;
      video_cb(fb, (unsigned)frame_surf->w, (unsigned)frame_surf->h, pitch);
   }
   else
   {
      pix += surf->pitchinpix * (linevisfirst << (PrevInterlaced || spec.LineDouble)) + overscan_mask;
      fb   = pix;
      video_cb(fb, game_width, game_height, pitch);
   }
   audio_batch_cb((int16_t*)&IBuffer, spec.SoundBufSize);

   //
   // Periodic Backup-RAM / cart-NV flush, moved out of Emulate().
   //
   // Previously SaveBackupRAM / SaveCartNV were called from inside
   // Emulate() under a master-cycle countdown. That made run-ahead /
   // rewind / netplay fire spurious disk writes on every simulated
   // frame. The replacement: maintain dirty flags inside Emulate(),
   // and flush from here -- once per real retro_run, skipped during
   // run-ahead simulation passes (current_frame_is_sim was set at the
   // top of this function from RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE
   // bit 0). The 3-second batching delay is preserved via a frame
   // counter; ~180 frames at NTSC's 59.83 Hz and PAL's 49.92 Hz both
   // round to roughly 3 seconds, close enough for save batching.
   //
   {
      static unsigned bram_save_counter = 0;
      static unsigned cart_save_counter = 0;
      static const unsigned SAVE_INTERVAL_FRAMES = 180;
      static const unsigned RETRY_INTERVAL_FRAMES = 60; /* used as backoff after a failed write */

      if (!current_frame_is_sim)
      {
         if (BackupRAM_Dirty)
         {
            if (++bram_save_counter >= SAVE_INTERVAL_FRAMES)
            {
               if (SS_FlushBackupRAM())
               {
                  BackupRAM_Dirty = false;
                  bram_save_counter = 0;
               }
               else
               {
                  /* retry sooner; clamp counter so we don't write every frame */
                  bram_save_counter = SAVE_INTERVAL_FRAMES - RETRY_INTERVAL_FRAMES;
               }
            }
         }
         else
         {
            bram_save_counter = 0;
         }

         if (CartNV_Dirty)
         {
            if (++cart_save_counter >= SAVE_INTERVAL_FRAMES)
            {
               if (SS_FlushCartNV())
               {
                  CartNV_Dirty = false;
                  cart_save_counter = 0;
               }
               else
               {
                  cart_save_counter = SAVE_INTERVAL_FRAMES - RETRY_INTERVAL_FRAMES;
               }
            }
         }
         else
         {
            cart_save_counter = 0;
         }
      }
   }

   /* LED interface */
   if (led_state_cb)
      retro_led_interface();
}

void retro_get_system_info(struct retro_system_info *info)
{
#ifndef GIT_VERSION
#define GIT_VERSION ""
#endif
   memset(info, 0, sizeof(*info));
   info->library_name     = MEDNAFEN_CORE_NAME;
   info->library_version  = MEDNAFEN_CORE_VERSION GIT_VERSION;
   info->need_fullpath    = true;
   info->valid_extensions = MEDNAFEN_CORE_EXTENSIONS;
   /* block_extract: tell the frontend NOT to auto-extract .zip
    * content -- our libretro.c handles ST-V .zip directly via the
    * in-tree zip_reader (see identify_stv_zip_content above).
    *
    * With block_extract = false, RetroArch's content layer sees the
    * .zip, decides "core requires uncompressed content", and tries
    * to extract by matching files inside against valid_extensions.
    * MAME-style ST-V ROM names (fpr18914.13, mpr18915.1, ...) don't
    * match any of the cue/ccd/chd/toc/m3u extensions, so RetroArch
    * fails with "Failed to extract content from compressed file"
    * before retro_load_game is called.  block_extract = true bypasses
    * that probe entirely: the .zip path arrives at retro_load_game
    * intact, our zip handler identifies the game via STVGI[], and
    * the cart reads its ROMs straight out of the archive.
    *
    * Bare-file content (.cue/.chd/etc. -- non-zip) is unaffected:
    * block_extract only governs archive handling, and non-archives
    * are passed through to retro_load_game with both flag settings. */
   info->block_extract    = true;
}

void retro_get_system_av_info(struct retro_system_av_info *info)
{
   const bool pal_region = (retro_get_region() == RETRO_REGION_PAL);
   const unsigned field_height = pal_region ? last_sl_pal + 1 - first_sl_pal
                                            : last_sl + 1 - first_sl;

   memset(info, 0, sizeof(*info));
   info->timing.sample_rate    = 44100;

   /* Until a frame is scanned out, use the VDP2's reset height. */
   get_geometry(&info->geometry, pal_region, active_area ? 320 : 352 - h_mask,
         active_area ? 224 : field_height);

   if (pal_region)
      info->timing.fps            = 49.92012779552716;
   else
   {
      /* NTSC refresh = 59.82650314089141 Hz.
       *
       * Do NOT change this to MAME's commonly-cited 59.764802 Hz
       * without also adjusting beetle's internal timing chain
       * (MasterClock / HTimings / VTimings / cur_clock_div 61|65).
       *
       * The 59.8265... value matches beetle's actual emulated frame
       * rate. It is derived from the timestamp domain:
       *
       *   ts_freq         = MasterClock / cur_clock_div
       *                   = 1746818182 / 61   (352-dot, Clock28M)
       *                   = 28,636,363.6 Hz
       *                   = 8x NTSC color subcarrier exactly.
       *   HCounter unit   = 4 timestamps          (vdp2.c, "clocks = ... >> 2")
       *   line length     = HTimings[1][2] = 0x1C7 = 455 HCounter units
       *   frame length    = VTimings[NTSC][0][5] = 0x107 = 263 lines
       *   frame in ts     = 455 * 4 * 263 = 478,660
       *   fps             = 28,636,363.6 / 478,660 = 59.826105...
       *
       * The 320-dot path uses HTimings[0][2]=427 and cur_clock_div=65,
       * which gives the SAME 59.826105 Hz: the divisor and line-length
       * switches cancel exactly, so beetle emulates both dotsel modes
       * at one rate. The hardcoded 59.82650314089141 sits 0.0007% above
       * that, the gap being integer-rounding of MasterClock from the
       * exact 8x subcarrier x 61 = 1,746,818,181.818...
       *
       * MAME reports 59.764802 (53,693,174 / 8 / (427 * 263)) for every
       * saturn/saturnjp/stv romset, but that is MAME's screen device
       * being pinned to MASTER_CLOCK_320/8 in both 320- and 352-dot
       * mode (see saturn.cpp / stv.cpp set_raw, both feed
       * MASTER_CLOCK_320/8 even though dotsel actually switches the
       * pixel-generating crystal). Real Saturn / ST-V hardware does
       * switch crystals (see the PLL 315-5746) and beetle's value
       * follows that. Tracking MAME's number here would re-introduce a
       * 0.1% report-vs-internal skew (~16.730 ms wallclock per frame
       * for 16.715 ms of emulated game time) that beetle has never
       * had. The trade is one decimal of MAME-display agreement
       * against a constant audio-clock drift the libretro frontend
       * would absorb silently. Not worth it. */
      info->timing.fps            = 59.82650314089141;
   }
}

void retro_deinit(void)
{
   MDFN_Surface_Delete(surf);
   surf = NULL;

#ifdef NEED_DEINTERLACER
   Deinterlacer_Cleanup(&deint);
#endif

   libretro_supports_bitmasks          = false;
   libretro_can_dupe                   = false;
   last_frame_interlaced               = false;
   last_frame_settled                  = false;

   memset(&calendar_rtc_iface, 0, sizeof(calendar_rtc_iface));
}

unsigned retro_get_region(void)
{
   return (is_pal) ? RETRO_REGION_PAL : RETRO_REGION_NTSC;
}

unsigned retro_api_version(void)
{
   return RETRO_API_VERSION;
}

void retro_set_environment(retro_environment_t cb)
{
   struct retro_led_interface led_interface;
   /* libretro_set_core_options early-returns on NULL out-arg, so we
    * pass a function-local instead of a real out-arg.  The boolean
    * it writes (frontend supports v2 categorised core options) is
    * not consumed by anything in this fork. */
   bool option_categories_supported = false;
   environ_cb = cb;

   libretro_set_core_options(environ_cb,
           &option_categories_supported);

#ifndef STATIC_LINKING
   /*
      Hybrid VFS replaces the wholesale adoption (ported from
      beetle-psx): plain paths - disc images, BIOS, saves - serve
      through the local implementation with no per-read frontend
      indirection, and the local VFS can map disc images for the
      cdstream and CHD zero-copy paths; the frontend covers URI paths
      and sandboxed-platform fallback plus dirent/stat coverage the
      old wiring lacked. Compiled out for statically linked frontends,
      which share one libretro-common with the core.

      Fetch the log interface here rather than passing NULL: most
      frontends answer GET_LOG_INTERFACE at set_environment time, and
      the hybrid's dispatch/fallback diagnostics are exactly the kind
      of thing that is invisible without it.  retro_init refreshes
      log_cb again later as before.
   */
   {
      struct retro_log_callback hybrid_log;
      if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &hybrid_log))
         log_cb = hybrid_log.log;
      vfs_hybrid_init(environ_cb, log_cb);
   }
#endif

   if(environ_cb(RETRO_ENVIRONMENT_GET_LED_INTERFACE, &led_interface))
   if (led_interface.set_led_state && !led_state_cb)
      led_state_cb = led_interface.set_led_state;

   input_set_env(cb);
}

void retro_set_audio_sample(retro_audio_sample_t cb)
{
   audio_cb = cb;
}

void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb)
{
   audio_batch_cb = cb;
}

void retro_set_input_poll(retro_input_poll_t cb)
{
   input_poll_cb = cb;
}

void retro_set_input_state(retro_input_state_t cb)
{
   input_state_cb = cb;
}

void retro_set_video_refresh(retro_video_refresh_t cb)
{
   video_cb = cb;
}

// serialize_size is cached at file scope (not function-static or static
// file-scope) so retro_unload_game can invalidate it across games.
size_t serialize_size = 0;

size_t retro_serialize_size(void)
{
   // Don't know yet?
   if (serialize_size == 0)
   {
      // Do a fake save to see.
      StateMem st;

      st.data_frontend  = NULL;
      st.data           = NULL;
      st.loc            = 0;
      st.len            = 0;
      st.malloced       = 0;
      st.initial_malloc = 0;

      /* Sized for the largest state, so a feature switched on later
       * still fits; smaller states are padded (see retro_serialize). */
      MDFNSS_SizingPass = true;
      if (MDFNSS_SaveSM(&st, MEDNAFEN_CORE_VERSION_NUMERIC))
      {
         // Cache and tidy up.
         serialize_size = st.len;
         if (st.data)
            free(st.data);
      }
      MDFNSS_SizingPass = false;
   }

   // Return cached value.
   return serialize_size;
}

bool retro_serialize(void *data, size_t size)
{
   StateMem st;
   bool ret          = false;

   st.data_frontend  = (uint8_t*)data;
   st.data           = st.data_frontend;
   st.loc            = 0;
   st.len            = 0;
   st.malloced       = size;
   st.initial_malloc = 0;

   /* MDFNSS_SaveSM will malloc separate memory for st.data to complete
    * the save if the passed-in size is too small */
   ret               = MDFNSS_SaveSM(&st, MEDNAFEN_CORE_VERSION_NUMERIC);

   if (st.data != st.data_frontend)
   {
      log_cb(RETRO_LOG_WARN, "Save state size has changed.\n");
      free(st.data);
      serialize_size = st.len;
      ret            = false;
   }
   else if (st.len < size)
      memset((uint8_t*)data + st.len, 0, size - st.len);

   return ret;
}

bool retro_unserialize(const void *data, size_t size)
{
   StateMem st;

   st.data_frontend  = (uint8_t*)data;
   st.data           = st.data_frontend;
   st.loc            = 0;
   st.len            = size;
   st.malloced       = 0;
   st.initial_malloc = 0;

   if (!MDFNSS_LoadSM(&st, MEDNAFEN_CORE_VERSION_NUMERIC))
      return false;
   link_sci_loaded();
   return true;
}

void *retro_get_memory_data(unsigned type)
{
   switch (type & RETRO_MEMORY_MASK)
   {
      case RETRO_MEMORY_SYSTEM_RAM:
         return WorkRAM;
      // Backup RAM is exposed to the frontend (.srm) only in Libretro
      // save mode. In Mednafen mode the core owns the .bkr file and must
      // NOT expose a parallel buffer -- otherwise the frontend's post-load
      // .srm copy clobbers the .bkr the core just read. The two modes are
      // mutually exclusive; see use_mednafen_save_method.
      case RETRO_MEMORY_SAVE_RAM:
         if (!use_mednafen_save_method)
            return BackupRAM;
         break;
   }

   // not supported
   return NULL;
}

size_t retro_get_memory_size(unsigned type)
{
   switch (type & RETRO_MEMORY_MASK)
   {
      case RETRO_MEMORY_SYSTEM_RAM:
         return sizeof(WorkRAM);
      case RETRO_MEMORY_SAVE_RAM:
         if (!use_mednafen_save_method)
            return sizeof(BackupRAM);
         break;
   }

   // not supported
   return 0;
}

/* Maximum number of write operations that can be packed into a
 * single libretro slot via '+'-joined multi-line codes.  Saturn
 * databases occasionally chain ~16 ops onto one cheat; 32 is
 * comfortable headroom without making the on-stack buffer huge. */
#define SS_CHEAT_OPS_MAX 32

/* Lex two hex fields (the address part and the value part) separated
 * by space, tab, or colon (any combination, repeated).  Leading and
 * trailing whitespace are tolerated.  Anything trailing the value
 * field other than whitespace causes a failure.  On success:
 *   *addr_out / *val_out  - the two 64-bit accumulators
 *   *addr_n / *val_n      - number of hex digits actually consumed
 *                           in each field (used by the caller to
 *                           disambiguate PAR-type-prefix codes vs
 *                           raw addresses).
 * Both fields cap at 8 hex digits; longer fields are rejected. */
static bool ss_cheat_lex(const char *s,
                         uint64_t *addr_out, int *addr_n,
                         uint64_t *val_out,  int *val_n)
{
   const char *p = s;
   uint64_t acc;
   int n;

   if (!p)
      return false;

   while (*p == ' ' || *p == '\t')
      p++;

   acc = 0; n = 0;
   while (*p)
   {
      int d;
      if      (*p >= '0' && *p <= '9') d = *p - '0';
      else if (*p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
      else if (*p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
      else break;
      if (++n > 8) return false;
      acc = (acc << 4) | (uint64_t)d;
      p++;
   }
   if (n == 0)
      return false;
   *addr_out = acc;
   *addr_n   = n;

   if (*p != ' ' && *p != '\t' && *p != ':')
      return false;
   while (*p == ' ' || *p == '\t' || *p == ':')
      p++;

   acc = 0; n = 0;
   while (*p)
   {
      int d;
      if      (*p >= '0' && *p <= '9') d = *p - '0';
      else if (*p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
      else if (*p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
      else break;
      if (++n > 8) return false;
      acc = (acc << 4) | (uint64_t)d;
      p++;
   }
   if (n == 0)
      return false;
   *val_out = acc;
   *val_n   = n;

   while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
      p++;
   if (*p != '\0')
      return false;

   return true;
}

/* Decode one cheat sub-code (no '+' inside) into a write operation.
 *
 * Two accepted forms, distinguished by inspecting the address field:
 *
 *   1. Saturn Pro Action Replay (PAR) type-prefix
 *      ----------------------------------------------
 *      "TTAAAAAA VVVV[VVVV]"   - 8-hex address whose high byte
 *                                TT is a known PAR type encoding
 *                                width + workram region:
 *
 *        0x14 -> 8-bit  write at 0x06000000 + AAAAAA  (WorkRAM High)
 *        0x16 -> 16-bit write at 0x06000000 + AAAAAA
 *        0x18 -> 32-bit write at 0x06000000 + AAAAAA
 *        0x34 -> 8-bit  write at 0x00200000 + AAAAAA  (WorkRAM Low)
 *        0x36 -> 16-bit write at 0x00200000 + AAAAAA
 *        0x38 -> 32-bit write at 0x00200000 + AAAAAA
 *
 *      Bit 5 of TT selects the region (set -> Low at 0x00200000,
 *      clear -> High at 0x06000000); bits 1-2 encode the byte width
 *      (1/2/3 -> 1/2/4 bytes).  Other PAR type bytes (master codes,
 *      conditionals, ROM patches, find-and-replace, disable-when,
 *      etc.) are not supported and fall through to raw mode, which
 *      will then reject them as out-of-range raw addresses.
 *
 *      For 8-bit writes the value field is masked to the low byte
 *      (PAR databases write 8-bit codes both as "00YY" and as
 *      "YY"; either parses identically here).
 *
 *   2. Raw 32-bit address
 *      ----------------------------------------------
 *      "AAAAAAAA VVVV"        - up to 8-hex address (any value,
 *                                so long as it fits in 32 bits)
 *                                and up to 4-hex 16-bit value.
 *      The 16-bit width is the default for the raw path; users
 *      who want 8-bit or 32-bit access should use the PAR form.
 *
 * Saturn cheats are big-endian by community convention; that flag
 * is set unconditionally on the output op. */
static bool ss_cheat_parse_one(const char *s, MDFNCheatOp *out)
{
   uint64_t a64, v64;
   int      a_n,  v_n;

   if (!ss_cheat_lex(s, &a64, &a_n, &v64, &v_n))
      return false;

   /* PAR type-prefix: address must be a full 8 hex digits so the
    * high byte sits where the type code is expected. */
   if (a_n == 8)
   {
      uint8_t  tt   = (uint8_t)(a64 >> 24);
      uint32_t aoff = (uint32_t)(a64 & 0xFFFFFFu);
      uint32_t base = 0;
      unsigned len  = 0;

      switch (tt)
      {
         case 0x14: base = 0x06000000u; len = 1; break;
         case 0x16: base = 0x06000000u; len = 2; break;
         case 0x18: base = 0x06000000u; len = 4; break;
         case 0x34: base = 0x00200000u; len = 1; break;
         case 0x36: base = 0x00200000u; len = 2; break;
         case 0x38: base = 0x00200000u; len = 4; break;
         default:   break;
      }

      if (len != 0)
      {
         if (len == 1)
            v64 &= 0xFFu;
         else if (len == 2 && v64 > 0xFFFFull)
            return false;
         else if (len == 4 && v64 > 0xFFFFFFFFull)
            return false;

         out->addr      = base + aoff;
         out->val       = v64;
         out->length    = len;
         out->bigendian = true;
         return true;
      }
   }

   /* Raw 32-bit address + 16-bit value fallback. */
   if (a64 > 0xFFFFFFFFull)
      return false;
   if (v64 > 0xFFFFull)
      return false;
   out->addr      = (uint32_t)a64;
   out->val       = v64;
   out->length    = 2;
   out->bigendian = true;
   return true;
}

/* Split `code` on '+' separators, parse each sub-code, accumulate
 * into ops[].  Whitespace surrounding the '+' is tolerated, as are
 * trailing '+' (which produce an empty trailing segment that's
 * silently skipped).  Returns the number of ops parsed (>= 1) on
 * success, or -1 if any sub-code fails to parse or the op count
 * would exceed ops_max. */
static int ss_cheat_parse(const char *code,
                          MDFNCheatOp *ops, size_t ops_max)
{
   size_t count = 0;
   const char *p = code;

   if (!p)
      return -1;

   while (*p)
   {
      char        scratch[64];
      const char *q = p;
      size_t      len;
      const char *trim;

      /* Run to the next '+' or end of string. */
      while (*q && *q != '+')
         q++;

      len = (size_t)(q - p);
      if (len >= sizeof(scratch))
         return -1;
      memcpy(scratch, p, len);
      scratch[len] = '\0';

      /* Tolerate whitespace-only / empty segments (e.g. "a + + b"
       * or a trailing '+').  The lexer would reject them as
       * malformed, so screen them out here. */
      trim = scratch;
      while (*trim == ' ' || *trim == '\t')
         trim++;
      if (*trim != '\0')
      {
         if (count >= ops_max)
            return -1;
         if (!ss_cheat_parse_one(scratch, &ops[count]))
            return -1;
         count++;
      }

      p = (*q == '+') ? q + 1 : q;
   }

   if (count == 0)
      return -1;
   return (int)count;
}

void retro_cheat_reset(void)
{
   /* Flush frees all per-cheat strings and resets cheats_count to 0;
    * the subsequent RecomputeCheatsActive call inside Flush flips
    * CheatsActive back to false. */
   MDFN_FlushGameCheats();
}

void retro_cheat_set(unsigned index, bool enabled, const char *code)
{
   MDFNCheatOp ops[SS_CHEAT_OPS_MAX];
   int n = ss_cheat_parse(code, ops, SS_CHEAT_OPS_MAX);

   if (n < 0)
   {
      if (log_cb)
         log_cb(RETRO_LOG_WARN,
                "[Cheats] Ignoring malformed code at slot %u: '%s'\n"
                "[Cheats] Accepted forms (sub-codes joined with '+'):\n"
                "[Cheats]   TTAAAAAA VVVV         PAR type-prefix\n"
                "[Cheats]     TT = 0x14/16/18 -> 8/16/32-bit @ 0x06000000+AAAAAA\n"
                "[Cheats]     TT = 0x34/36/38 -> 8/16/32-bit @ 0x00200000+AAAAAA\n"
                "[Cheats]   AAAAAAAA VVVV         raw 32-bit addr, 16-bit val\n",
                index, code ? code : "(null)");
      /* Drop any prior occupants of the slot so the frontend's view
       * of "slot is set" matches our view of "slot is empty". */
      MDFNMP_SetCheat(index, false, NULL, 0);
      return;
   }

   /* MDFNMP_SetCheat handles slot bookkeeping: it compact-removes any
    * prior entries that belonged to this libretro slot and then
    * appends the n new ones, all tagged with frontend_slot == index.
    * RecomputeCheatsActive runs at the tail so the per-frame apply
    * path picks up the new state on the next VBlank-In. */
   MDFNMP_SetCheat(index, enabled, ops, (size_t)n);
}

// Use a simpler approach to make sure that things go right for libretro.
// Caller-allocated buffer rather than a function-static return area.
// The previous signature returned a pointer to a 4KB function-static
// buffer that was clobbered by every subsequent call from any thread.
// All current callers used the result immediately so the bug was
// latent, but it was the kind of footgun that bites the moment a
// future caller stashes the pointer or another thread calls in
// between. Caller-allocated buffer eliminates the class of bug; we
// return the buf parameter so the call still flows into a single
// expression (`cdstream_open_write(&f, MDFN_MakeFName(buf, sizeof buf, ...))`).
//
// On unknown MakeFName_Type, log and return an empty string in buf.
char *MDFN_MakeFName(char *buf, size_t buflen, MakeFName_Type type, int id1, const char *cd1)
{
   if (buflen)
      buf[0] = '\0';

   switch (type)
   {
      case MDFNMKF_SAV:
         snprintf(buf, buflen, "%s" RETRO_SLASH "%s.%s",
               retro_save_directory,
               (!shared_intmemory) ? retro_cd_base_name : "mednafen_saturn_libretro_shared",
               cd1);
         break;
      case MDFNMKF_CART:
         snprintf(buf, buflen, "%s" RETRO_SLASH "%s.%s",
               retro_save_directory,
               (!shared_backup) ? retro_cd_base_name : "mednafen_saturn_libretro_shared",
               cd1);
         break;
      case MDFNMKF_FIRMWARE:
         snprintf(buf, buflen, "%s" RETRO_SLASH "%s", retro_base_directory, cd1);
         break;
      default:
         log_cb(RETRO_LOG_WARN, "MDFN_MakeFName called with unknown type %d\n", (int)type);
         break;
   }

   return buf;
}

void MDFN_MidSync(void)
{
   // Mid-frame input re-poll. This is what hooks the freshest available
   // user input into the SMPC cache right before the emulated VBLANK
   // (where most Saturn games run their INTBACK), shaving roughly half
   // a frame off input-to-response latency.
   //
   // Mid-frame polling is, however, fundamentally at odds with features
   // that re-execute frames to compute input-to-pixel paths -- run-ahead,
   // rewind, netplay rollback, movie replay. Those features all assume
   // a given retro_run() produces the same output for the same inputs;
   // a fresh poll mid-frame can return different OS-side input state on
   // the simulation pass versus the visible pass, breaking that
   // assumption.
   //
   // Resolution: skip the re-poll on simulation frames (video disabled,
   // detected via RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE bit 0 at the
   // top of retro_run). Visible frames still get the latency reduction;
   // run-ahead simulation frames see exactly the same input timeline
   // the visible frame will, so input determinism holds.
   if (current_frame_is_sim)
      return;

   input_poll_cb();
   if (libretro_supports_bitmasks)
      input_update_with_bitmasks(input_state_cb);
   else
      input_update(input_state_cb);
}
