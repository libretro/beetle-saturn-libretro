/* Checks that the gun and pointer code gets the same height and first line at
 * 2x as at native resolution. This includes the implementation to run it on frames of any
 * shape. Link the other core objects, excluding libretro.o. */
#define Emulate test_emulate
#define input_set_geometry test_set_geometry
#include "../libretro.c"
#include <stdio.h>

enum { FRAMES = 8 };

static bool interlaced;
static unsigned height;
static int first_line;

void test_set_geometry(unsigned h, int y_offset)
{
   height     = h;
   first_line = y_offset;
}

/* Returns a 352 wide frame with the shape that VDP2REND_StartFrame() gives it. */
void test_emulate(struct EmulateSpecStruct *spec)
{
   unsigned i;

   spec->InterlaceOn = interlaced;
   spec->LineDouble = upscale_2x && !interlaced;
   spec->DisplayRect.x = 0;
   spec->DisplayRect.y = 0;
   spec->DisplayRect.w = 704;
   spec->DisplayRect.h = 240 << (spec->InterlaceOn || spec->LineDouble);
   for (i = 0; i < MEDNAFEN_CORE_GEOMETRY_MAX_H; i++)
      spec->LineWidths[i] = upscale_2x ? 704 : 352;
}

static bool test_environ(unsigned cmd, void *data)
{
   (void)cmd;
   (void)data;
   return false;
}

static void test_video(const void *data, unsigned width, unsigned h, size_t pitch)
{
   (void)data;
   (void)width;
   (void)h;
   (void)pitch;
}

static size_t test_audio(const int16_t *data, size_t frames)
{
   (void)data;
   return frames;
}

static void test_poll(void)
{
}

static int16_t test_state(unsigned port, unsigned device, unsigned index, unsigned id)
{
   (void)port;
   (void)device;
   (void)index;
   (void)id;
   return 0;
}

static void run_frames(bool upscale, unsigned *heights, int *first_lines)
{
   static const bool interlace[FRAMES] = { false, false, true, true, true, false, false, true };
   unsigned i;

   upscale_2x = upscale;
   game_width = 0;
   game_height = 0;
   for (i = 0; i < FRAMES; i++)
   {
      interlaced = interlace[i];
      retro_run();
      heights[i]     = height;
      first_lines[i] = first_line;
   }
}

int main(void)
{
   unsigned native[FRAMES], up[FRAMES];
   int native_first[FRAMES], up_first[FRAMES];

   environ_cb = test_environ;
   video_cb = test_video;
   audio_batch_cb = test_audio;
   input_poll_cb = test_poll;
   input_state_cb = test_state;
   alloc_surface();
   if (!surf)
      return 2;
#ifdef NEED_DEINTERLACER
   Deinterlacer_Init(&deint);
#endif

   run_frames(false, native, native_first);
   run_frames(true, up, up_first);
   MDFN_Surface_Delete(surf);

#ifdef NEED_DEINTERLACER
   if (native[1] != 240 || native[4] != 480)
   {
      fprintf(stderr, "libretro_geometry_test: the native height does not follow the interlace\n");
      return 1;
   }
#endif
   if (memcmp(native, up, sizeof(native)) || memcmp(native_first, up_first, sizeof(native_first)))
   {
      fprintf(stderr, "libretro_geometry_test: the height or first line at 2x is not the native one\n");
      return 1;
   }
   printf("Gun and pointer height at 2x PASS\n");
   return 0;
}
