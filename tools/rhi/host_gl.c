/* host.h for OpenGL, on Mesa's OSMesa: a context that draws into memory. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <GL/osmesa.h>

#include "host.h"

#define HOST_W 704
#define HOST_H 576

static OSMesaContext context;
static uint8_t *target;          /* RGBA, bottom row first */
static uint32_t *picture;
static enum retro_hw_context_type kind;
static bool opened;

void host_log(enum retro_log_level level, const char *fmt, ...)
{
   va_list args;

   if (level < RETRO_LOG_WARN && !getenv("RHI_TEST_VERBOSE"))
      return;
   va_start(args, fmt);
   vfprintf(stderr, fmt, args);
   va_end(args);
}

static uintptr_t host_framebuffer(void)
{
   return 0;
}

static retro_proc_address_t host_proc(const char *name)
{
   return (retro_proc_address_t)OSMesaGetProcAddress(name);
}

#ifdef HOST_VULKAN
bool host_vulkan_open(void);
void host_vulkan_close(void);
bool host_vulkan_environment(unsigned cmd, void *data);
const uint32_t *host_vulkan_read(unsigned width, unsigned height);
static bool vulkan;
#endif

bool host_open(const char *api)
{
   int attribs[16], n = 0, version_major, version_minor;

#ifdef HOST_VULKAN
   vulkan = !strcmp(api, "vulkan");
   if (vulkan)
      return host_vulkan_open();
#endif

   /* Mesa says the version it is told to: the tiers below the mix are
    * contexts of an older OpenGL to the backend */
   unsetenv("MESA_GL_VERSION_OVERRIDE");
   unsetenv("MESA_EXTENSION_OVERRIDE");
   version_minor = 3;
   version_major = 3;
   if (!strcmp(api, "gl"))
   {
      kind = RETRO_HW_CONTEXT_OPENGL_CORE;
      /* (a 3.3 context is the newest the library has unless told so) */
      setenv("MESA_EXTENSION_OVERRIDE", "-GL_ARB_buffer_storage", 1);
   }
   else if (!strcmp(api, "gl4"))
   {
      kind = RETRO_HW_CONTEXT_OPENGL_CORE;
      version_major = 4;
      version_minor = 5;
   }
   else if (!strcmp(api, "gl2"))
   {
      kind = RETRO_HW_CONTEXT_OPENGL;
      setenv("MESA_GL_VERSION_OVERRIDE", "2.1", 1);
   }
   else if (!strcmp(api, "glarb"))
   {
      kind = RETRO_HW_CONTEXT_OPENGL;
      setenv("MESA_GL_VERSION_OVERRIDE", "1.4", 1);
   }
   else if (!strcmp(api, "gl1"))
   {
      kind = RETRO_HW_CONTEXT_OPENGL;
      setenv("MESA_GL_VERSION_OVERRIDE", "1.4", 1);
      setenv("MESA_EXTENSION_OVERRIDE", "-GL_ARB_fragment_program", 1);
   }
   else
      return false;

   attribs[n++] = OSMESA_FORMAT;
   attribs[n++] = OSMESA_RGBA;
   attribs[n++] = OSMESA_DEPTH_BITS;
   attribs[n++] = 0;
   attribs[n++] = OSMESA_PROFILE;
   attribs[n++] = (kind == RETRO_HW_CONTEXT_OPENGL_CORE) ? OSMESA_CORE_PROFILE : OSMESA_COMPAT_PROFILE;
   if (kind == RETRO_HW_CONTEXT_OPENGL_CORE)
   {
      attribs[n++] = OSMESA_CONTEXT_MAJOR_VERSION;
      attribs[n++] = version_major;
      attribs[n++] = OSMESA_CONTEXT_MINOR_VERSION;
      attribs[n++] = version_minor;
   }
   attribs[n++] = 0;

   target  = (uint8_t*)calloc(HOST_W * HOST_H, 4);
   picture = (uint32_t*)calloc(HOST_W * HOST_H, 4);
   context = OSMesaCreateContextAttribs(attribs, NULL);
   if (!target || !picture || !context || !OSMesaMakeCurrent(context, target, 0x1401 /* GL_UNSIGNED_BYTE */, HOST_W, HOST_H))
   {
      host_close();
      return false;
   }
   opened = true;
   return true;
}

void host_close(void)
{
#ifdef HOST_VULKAN
   if (vulkan)
   {
      host_vulkan_close();
      return;
   }
#endif
   if (context)
      OSMesaDestroyContext(context);
   free(target);
   free(picture);
   context = NULL;
   target  = NULL;
   picture = NULL;
   opened  = false;
}

bool host_environment(unsigned cmd, void *data)
{
#ifdef HOST_VULKAN
   if (vulkan)
      return host_vulkan_environment(cmd, data);
#endif
   switch (cmd)
   {
      case RETRO_ENVIRONMENT_SET_HW_RENDER:
      {
         struct retro_hw_render_callback *cb = (struct retro_hw_render_callback*)data;

         if (!opened || cb->context_type != kind)
            return false;
         cb->get_current_framebuffer = host_framebuffer;
         cb->get_proc_address        = host_proc;
         return true;
      }
      case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
         *(unsigned*)data = kind;
         return true;
   }
   return false;
}

const uint32_t *host_read(unsigned width, unsigned height)
{
   void (*finish)(void) = (void (*)(void))OSMesaGetProcAddress("glFinish");
   unsigned x, y;

#ifdef HOST_VULKAN
   if (vulkan)
      return host_vulkan_read(width, height);
#endif
   if (!opened || width > HOST_W || height > HOST_H)
      return NULL;
   finish();
   /* The viewport is at the target's bottom left, and so is its first row */
   for (y = 0; y < height; y++)
   {
      const uint8_t *row = target + (size_t)(height - 1 - y) * HOST_W * 4;

      for (x = 0; x < width; x++)
         picture[y * width + x] = ((uint32_t)row[x * 4] << 16) | ((uint32_t)row[x * 4 + 1] << 8) | row[x * 4 + 2];
   }
   return picture;
}
