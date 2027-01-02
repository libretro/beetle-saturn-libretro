/* A frontend for the tests of rhi/: runs the core for some frames with a
 * renderer and prints a hash of the last picture it showed.
 *
 *    core_test <core> <system directory> <frames> <software|api of host.h> [key=value]...
 *
 * With an api of host.h the "Renderer" option is that api's and the core is
 * given its context; the picture is read back from the target. The other
 * arguments are core options. tools/rhi/test.sh holds the hashes of the
 * renderers to the software renderer's.
 *
 * For a run on a game, with its BIOS in the system directory:
 *    RHI_TEST_CONTENT=<cue>   the content to load
 *    RHI_TEST_EVERY=N         also print the hash of every Nth frame
 *    RHI_TEST_PRESS=B:N       hold joypad button B of port 0 for 10 frames
 *                             every N frames, to get past the title screens
 *    RHI_TEST_SHOTS=DIR       write the frames RHI_TEST_EVERY prints to
 *                             DIR/<frame>.ppm
 */
#ifdef _WIN32
#include <windows.h>
#define dlopen(path, flags) ((void*)LoadLibraryA(path))
#define dlsym(library, name) ((void*)GetProcAddress((HMODULE)(library), name))
#define dlerror()            "the core does not load"
#else
#include <dlfcn.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"

static const char *system_directory;
static struct { const char *key, *value; } variables[32];
static unsigned variable_count;
static struct retro_hw_render_callback hw;
static bool hardware, hw_set;
static uint64_t last_hash;
static unsigned last_size, shown, duped;
static int frame_now, press_button = -1, press_every, shot_every;
static const char *shot_directory;

static bool environment(unsigned cmd, void *data)
{
   unsigned i;

   switch (cmd)
   {
      case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
      case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
         *(const char**)data = system_directory;
         return true;
      case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
         return *(enum retro_pixel_format*)data == RETRO_PIXEL_FORMAT_XRGB8888;
      case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
         ((struct retro_log_callback*)data)->log = host_log;
         return true;
      case RETRO_ENVIRONMENT_GET_VARIABLE:
      {
         struct retro_variable *variable = (struct retro_variable*)data;

         variable->value = NULL;
         for (i = 0; i < variable_count; i++)
         {
            if (!strcmp(variables[i].key, variable->key))
            {
               variable->value = variables[i].value;
               return true;
            }
         }
         return false;
      }
      case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
         *(bool*)data = false;
         return true;
      case RETRO_ENVIRONMENT_GET_CAN_DUPE:
         *(bool*)data = true;
         return true;
      case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
         *(unsigned*)data = 2;
         return true;
      case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
      case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2:
      case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL:
      case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
      case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
      case RETRO_ENVIRONMENT_SET_GEOMETRY:
      case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
      case RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO:
      case RETRO_ENVIRONMENT_SET_MEMORY_MAPS:
      case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY:
      case RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE:
      case RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE:
      case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL:
         return true;
      case RETRO_ENVIRONMENT_SET_HW_RENDER:
         if (!hardware || !host_environment(cmd, data))
            return false;
         hw     = *(struct retro_hw_render_callback*)data;
         hw_set = true;
         return true;
      case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
         return hardware && host_environment(cmd, data);
      default:
         break;
   }
   return hardware && host_environment(cmd, data);
}

static void video(const void *data, unsigned width, unsigned height, size_t pitch)
{
   uint64_t hash = 1469598103934665603ull;
   unsigned x, y;

   if (!data)
   {
      duped++;
      return;
   }
   if (data == RETRO_HW_FRAME_BUFFER_VALID)
   {
      data  = host_read(width, height);
      pitch = (size_t)width * 4;
      if (!data)
      {
         fprintf(stderr, "core_test: the target cannot be read\n");
         exit(2);
      }
   }
   else if (hw_set)
   {
      fprintf(stderr, "core_test: a frame of pixels from a core with a context\n");
      exit(1);
   }

   for (y = 0; y < height; y++)
   {
      const uint32_t *row = (const uint32_t*)((const uint8_t*)data + y * pitch);

      for (x = 0; x < width; x++)
         hash = (hash ^ (row[x] & 0xFFFFFF)) * 1099511628211ull;
   }
   last_hash = hash;
   last_size = (width << 16) | height;
   shown++;

   if (shot_directory && shot_every && (frame_now + 1) % shot_every == 0)
   {
      char path[1024];
      FILE *f;

      snprintf(path, sizeof(path), "%s/%06d.ppm", shot_directory, frame_now + 1);
      f = fopen(path, "wb");
      if (f)
      {
         fprintf(f, "P6\n%u %u\n255\n", width, height);
         for (y = 0; y < height; y++)
         {
            const uint32_t *row = (const uint32_t*)((const uint8_t*)data + y * pitch);

            for (x = 0; x < width; x++)
            {
               fputc((int)((row[x] >> 16) & 0xFF), f);
               fputc((int)((row[x] >> 8) & 0xFF), f);
               fputc((int)(row[x] & 0xFF), f);
            }
         }
         fclose(f);
      }
   }
}

static void audio_sample(int16_t left, int16_t right)
{
   (void)left;
   (void)right;
}

static size_t audio_batch(const int16_t *data, size_t frames)
{
   (void)data;
   return frames;
}

static void input_poll(void)
{
}

static int16_t input_state(unsigned port, unsigned device, unsigned index, unsigned id)
{
   (void)index;
   if (port == 0 && device == RETRO_DEVICE_JOYPAD && press_every > 0 && (frame_now % press_every) >= press_every - 10)
   {
      if (id == RETRO_DEVICE_ID_JOYPAD_MASK)
         return (int16_t)(1 << press_button);
      return id == (unsigned)press_button;
   }
   return 0;
}

#define SYMBOL(type, name) type name = (type)dlsym(core, #name); if (!name) { fprintf(stderr, "core_test: no %s\n", #name); return 2; }

int main(int argc, char **argv)
{
   typedef void (*set_environment_t)(retro_environment_t);
   typedef void (*set_video_t)(retro_video_refresh_t);
   typedef void (*set_audio_t)(retro_audio_sample_t);
   typedef void (*set_batch_t)(retro_audio_sample_batch_t);
   typedef void (*set_poll_t)(retro_input_poll_t);
   typedef void (*set_state_t)(retro_input_state_t);
   typedef void (*plain_t)(void);
   typedef bool (*load_t)(const struct retro_game_info*);
   struct retro_game_info game;
   void *core;
   int frames, every, i;

   if (argc < 5)
   {
      fprintf(stderr, "usage: core_test <core> <system directory> <frames> <software|api of host.h> [key=value]...\n");
      return 2;
   }
   system_directory = argv[2];
   frames           = atoi(argv[3]);
   hardware         = strcmp(argv[4], "software") != 0;
   every            = getenv("RHI_TEST_EVERY") ? atoi(getenv("RHI_TEST_EVERY")) : 0;
   shot_directory   = getenv("RHI_TEST_SHOTS");
   shot_every       = every;
   if (getenv("RHI_TEST_PRESS") && strchr(getenv("RHI_TEST_PRESS"), ':'))
   {
      press_button = atoi(getenv("RHI_TEST_PRESS"));
      press_every  = atoi(strchr(getenv("RHI_TEST_PRESS"), ':') + 1);
   }

   variables[variable_count].key     = "beetle_saturn_renderer";
   variables[variable_count++].value = !hardware ? "software" : host_renderer(argv[4]);
   for (i = 5; i < argc && variable_count < 32; i++)
   {
      char *equals = strchr(argv[i], '=');

      if (!equals)
         return 2;
      *equals = '\0';
      variables[variable_count].key     = argv[i];
      variables[variable_count++].value = equals + 1;
   }

   if (hardware && !host_open(argv[4]))
   {
      fprintf(stderr, "core_test: no %s here\n", argv[4]);
      return 2;
   }

   core = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!core)
   {
      fprintf(stderr, "core_test: %s\n", dlerror());
      return 2;
   }
   {
      SYMBOL(set_environment_t, retro_set_environment)
      SYMBOL(set_video_t, retro_set_video_refresh)
      SYMBOL(set_audio_t, retro_set_audio_sample)
      SYMBOL(set_batch_t, retro_set_audio_sample_batch)
      SYMBOL(set_poll_t, retro_set_input_poll)
      SYMBOL(set_state_t, retro_set_input_state)
      SYMBOL(plain_t, retro_init)
      SYMBOL(plain_t, retro_run)
      SYMBOL(plain_t, retro_unload_game)
      SYMBOL(plain_t, retro_deinit)
      SYMBOL(load_t, retro_load_game)

      retro_set_environment(environment);
      retro_set_video_refresh(video);
      retro_set_audio_sample(audio_sample);
      retro_set_audio_sample_batch(audio_batch);
      retro_set_input_poll(input_poll);
      retro_set_input_state(input_state);
      retro_init();

      memset(&game, 0, sizeof(game));
      game.path = getenv("RHI_TEST_CONTENT") ? getenv("RHI_TEST_CONTENT") : "/nonexistent";
      if (!retro_load_game(&game))
      {
         fprintf(stderr, "core_test: the content does not load\n");
         return 2;
      }
      if (hardware && !hw_set)
      {
         fprintf(stderr, "core_test: the core asked for no context\n");
         return 1;
      }
      if (hw_set)
         hw.context_reset();

      for (i = 0; i < frames; i++)
      {
         frame_now = i;
         retro_run();
         if (every && (i + 1) % every == 0)
            printf("frame %d %016llx %ux%u\n", i + 1, (unsigned long long)last_hash, last_size >> 16, last_size & 0xFFFF);
      }

      if (hw_set)
         hw.context_destroy();
      retro_unload_game();
      retro_deinit();
   }
   if (hardware)
      host_close();

   printf("%016llx %ux%u shown %u duped %u\n", (unsigned long long)last_hash, last_size >> 16, last_size & 0xFFFF, shown, duped);
   return shown ? 0 : 1;
}
