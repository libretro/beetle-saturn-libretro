/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* rhi_metal.c - the Metal renderer
**
** This program is free software; you can redistribute it and/or
** modify it under the terms of the GNU General Public License
** as published by the Free Software Foundation; either version 2
** of the License, or (at your option) any later version.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with this program; if not, write to the Free Software Foundation, Inc.,
** 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/

/*
** Metal on the frontend's device and queue: macOS 10.13, iOS and tvOS 11.
**
** It is C, as the rest: Metal is reached through the Objective-C runtime
** (objc_msgSend called as what the method is). There is no Objective-C
** here, no Metal source and no compiler: the shaders are Metal libraries
** (rhi/shaders/air.h) that rslc made of the GLSL the other renderers have,
** one a stage, for macOS and for iOS and tvOS. A sampler at binding n is
** texture n, the push block is buffer 1 of the fragment stage.
**
** The lent frame is a buffer of shared memory: the render thread writes the
** layers' dots where the GPU copies them from. There is one such buffer, so
** a frame waits for the command buffer of the one before it to have
** completed (metal_idle) before it is written again.
**
** The picture is a texture of our own for each sync index. Command buffers
** of the frontend's queue run in the order they were committed, so nothing
** waits for the frontend.
**
** The core links libobjc and nothing of Metal.
*/

#include <stdlib.h>
#include <string.h>

#include "rhi.h"

#include <TargetConditionals.h>
#include <objc/message.h>
#include <objc/runtime.h>

#include <libretro_metal.h>

#include "shaders/air.h"

#if TARGET_OS_IPHONE
#define METAL_LIBRARY(name) rhi_air_ios_##name
#else
#define METAL_LIBRARY(name) rhi_air_macos_##name
#endif

/* libdispatch, which every Apple system's libSystem has */
extern id dispatch_data_create(const void *buffer, size_t size, void *queue, void *destructor);
extern void dispatch_release(id object);
extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *pool);

/* Metal's numbers */
#define METAL_FORMAT_RGBA8_UNORM    70
#define METAL_FORMAT_RG32_UINT      103
#define METAL_FORMAT_RGBA32_UINT    123
#define METAL_TEXTURE_2D            2
#define METAL_TEXTURE_2D_ARRAY      3
#define METAL_USAGE_SHADER_READ     1
#define METAL_USAGE_RENDER_TARGET   4
#define METAL_STORAGE_PRIVATE       2
#define METAL_RESOURCE_SHARED       0
#define METAL_LOAD_DONT_CARE        0
#define METAL_STORE_STORE           1
#define METAL_PRIMITIVE_TRIANGLE    3
#define METAL_STATUS_COMPLETED      4

#define METAL_SYNC_INDICES 32

/* The shared buffer: the layers, the lines, the software renderer's pixels */
#define METAL_LAYER_BYTES    ((size_t)RHI_FRAME_W * RHI_FRAME_H * sizeof(uint64_t))
#define METAL_LINES_BYTES    ((size_t)RHI_FRAME_H * RHI_LINE_WORDS * sizeof(uint32_t))
#define METAL_LINES_OFFSET   (METAL_LAYER_BYTES * RHI_LAYERS)
#define METAL_PICTURE_OFFSET (METAL_LINES_OFFSET + METAL_LINES_BYTES)
#define METAL_PICTURE_BYTES  ((size_t)RHI_FRAME_W * RHI_FRAME_H * sizeof(uint32_t))
#define METAL_BUFFER_BYTES   (METAL_PICTURE_OFFSET + METAL_PICTURE_BYTES)

typedef struct { unsigned long x, y, z; } metal_origin_t;
typedef struct { unsigned long width, height, depth; } metal_size_t;

typedef struct
{
   id texture;
   uint32_t size;
} metal_target_t;

static struct retro_hw_render_callback metal_hw;
static const struct retro_hw_render_interface_metal *metal_interface;
static retro_log_printf_t metal_log;
static id metal_device, metal_queue;
static bool metal_ready;
static id metal_layers, metal_lines, metal_picture;
static id metal_mix, metal_blit;       /* render pipeline states */
static id metal_sampler;
static id metal_buffer;
static uint8_t *metal_buffer_map;
static id metal_last;                  /* the command buffer that reads the buffer */
static metal_target_t metal_targets[METAL_SYNC_INDICES];
static rhi_frame_t metal_frame;

/* ---- messages, each called as what its method is ---- */

#define METAL_SEL(name) sel_registerName(name)

static id metal_send(id object, const char *name)
{
   return ((id (*)(id, SEL))objc_msgSend)(object, METAL_SEL(name));
}

static void metal_send_void(id object, const char *name)
{
   ((void (*)(id, SEL))objc_msgSend)(object, METAL_SEL(name));
}

static id metal_send_id(id object, const char *name, id argument)
{
   return ((id (*)(id, SEL, id))objc_msgSend)(object, METAL_SEL(name), argument);
}

static void metal_set(id object, const char *name, unsigned long value)
{
   ((void (*)(id, SEL, unsigned long))objc_msgSend)(object, METAL_SEL(name), value);
}

static void metal_set_id(id object, const char *name, id value)
{
   ((void (*)(id, SEL, id))objc_msgSend)(object, METAL_SEL(name), value);
}

static void metal_set_at(id object, const char *name, id value, unsigned long index)
{
   ((void (*)(id, SEL, id, unsigned long))objc_msgSend)(object, METAL_SEL(name), value, index);
}

static void metal_release(id *object)
{
   if (*object)
      metal_send_void(*object, "release");
   *object = NULL;
}

/* The command buffer that reads the shared buffer has completed */
static void metal_idle(void)
{
   if (!metal_last)
      return;
   if (((unsigned long (*)(id, SEL))objc_msgSend)(metal_last, METAL_SEL("status")) < METAL_STATUS_COMPLETED)
      metal_send_void(metal_last, "waitUntilCompleted");
   metal_release(&metal_last);
}

static void metal_destroy(void)
{
   unsigned i;

   if (metal_ready)
   {
      /* The frontend has its own reference to a picture it still shows */
      metal_idle();
      metal_interface->set_texture(metal_interface->handle, NULL);
   }
   metal_ready = false;
   metal_release(&metal_last);

   for (i = 0; i < METAL_SYNC_INDICES; i++)
   {
      metal_release(&metal_targets[i].texture);
      metal_targets[i].size = 0;
   }
   metal_release(&metal_buffer);
   metal_release(&metal_sampler);
   metal_release(&metal_blit);
   metal_release(&metal_mix);
   metal_release(&metal_picture);
   metal_release(&metal_lines);
   metal_release(&metal_layers);
   metal_buffer_map = NULL;
   metal_interface  = NULL;
   metal_device     = NULL;
   metal_queue      = NULL;
   memset(&metal_frame, 0, sizeof(metal_frame));
}

static id metal_texture_create(unsigned long format, unsigned width, unsigned height, unsigned layers, unsigned long usage)
{
   id descriptor = metal_send((id)objc_getClass("MTLTextureDescriptor"), "new");
   id texture;

   if (!descriptor)
      return NULL;
   metal_set(descriptor, "setTextureType:", layers ? METAL_TEXTURE_2D_ARRAY : METAL_TEXTURE_2D);
   metal_set(descriptor, "setPixelFormat:", format);
   metal_set(descriptor, "setWidth:", width);
   metal_set(descriptor, "setHeight:", height);
   if (layers)
      metal_set(descriptor, "setArrayLength:", layers);
   metal_set(descriptor, "setUsage:", usage);
   metal_set(descriptor, "setStorageMode:", METAL_STORAGE_PRIVATE);
   texture = metal_send_id(metal_device, "newTextureWithDescriptor:", descriptor);
   metal_send_void(descriptor, "release");
   return texture;
}

/* The one function of a library, which is a stage */
static id metal_function(const uint32_t *library)
{
   /* (a library's own byte count is the 64-bit word at its 16th byte) */
   id data = dispatch_data_create(library, library[4], NULL, NULL);
   id error = NULL, made, function = NULL;

   if (!data)
      return NULL;
   made = ((id (*)(id, SEL, id, id*))objc_msgSend)(metal_device, METAL_SEL("newLibraryWithData:error:"), data, &error);
   dispatch_release(data);
   if (made)
   {
      id name = ((id (*)(id, SEL, const char*))objc_msgSend)((id)objc_getClass("NSString"), METAL_SEL("stringWithUTF8String:"), "main0");

      function = metal_send_id(made, "newFunctionWithName:", name);
      metal_send_void(made, "release");
   }
   return function;
}

static id metal_pipeline(id vertex, id fragment)
{
   id descriptor = metal_send((id)objc_getClass("MTLRenderPipelineDescriptor"), "new");
   id error = NULL, attachment, state;

   if (!descriptor)
      return NULL;
   metal_set_id(descriptor, "setVertexFunction:", vertex);
   metal_set_id(descriptor, "setFragmentFunction:", fragment);
   attachment = ((id (*)(id, SEL, unsigned long))objc_msgSend)(metal_send(descriptor, "colorAttachments"),
         METAL_SEL("objectAtIndexedSubscript:"), 0);
   metal_set(attachment, "setPixelFormat:", METAL_FORMAT_RGBA8_UNORM);
   state = ((id (*)(id, SEL, id, id*))objc_msgSend)(metal_device, METAL_SEL("newRenderPipelineStateWithDescriptor:error:"),
         descriptor, &error);
   metal_send_void(descriptor, "release");
   return state;
}

static bool metal_create(void)
{
   id quad, mix, blit, descriptor;
   unsigned i;

   metal_layers  = metal_texture_create(METAL_FORMAT_RG32_UINT, RHI_FRAME_W, RHI_FRAME_H, RHI_LAYERS, METAL_USAGE_SHADER_READ);
   metal_lines   = metal_texture_create(METAL_FORMAT_RGBA32_UINT, RHI_LINE_WORDS / 4, RHI_FRAME_H, 0, METAL_USAGE_SHADER_READ);
   metal_picture = metal_texture_create(METAL_FORMAT_RGBA8_UNORM, RHI_FRAME_W, RHI_FRAME_H, 0, METAL_USAGE_SHADER_READ);
   if (!metal_layers || !metal_lines || !metal_picture)
      return false;

   quad = metal_function(METAL_LIBRARY(quad_vert));
   mix  = metal_function(METAL_LIBRARY(mix_frag));
   blit = metal_function(METAL_LIBRARY(blit_frag));
   if (quad && mix && blit)
   {
      metal_mix  = metal_pipeline(quad, mix);
      metal_blit = metal_pipeline(quad, blit);
   }
   metal_release(&blit);
   metal_release(&mix);
   metal_release(&quad);
   if (!metal_mix || !metal_blit)
      return false;

   /* (what a new descriptor says: the nearest texel, clamped) */
   descriptor = metal_send((id)objc_getClass("MTLSamplerDescriptor"), "new");
   if (!descriptor)
      return false;
   metal_sampler = metal_send_id(metal_device, "newSamplerStateWithDescriptor:", descriptor);
   metal_send_void(descriptor, "release");

   metal_buffer = ((id (*)(id, SEL, unsigned long, unsigned long))objc_msgSend)(metal_device,
         METAL_SEL("newBufferWithLength:options:"), METAL_BUFFER_BYTES, METAL_RESOURCE_SHARED);
   if (!metal_sampler || !metal_buffer)
      return false;
   metal_buffer_map = (uint8_t*)((void *(*)(id, SEL))objc_msgSend)(metal_buffer, METAL_SEL("contents"));
   if (!metal_buffer_map)
      return false;
   /* A row of a frame before the first has no line */
   memset(metal_buffer_map, 0, METAL_BUFFER_BYTES);
   for (i = 0; i < RHI_LAYERS; i++)
      metal_frame.layer[i] = (uint64_t*)(metal_buffer_map + METAL_LAYER_BYTES * i);
   metal_frame.lines = (uint32_t*)(metal_buffer_map + METAL_LINES_OFFSET);
   return true;
}

static bool metal_reset(retro_environment_t env, retro_log_printf_t log)
{
   const struct retro_hw_render_interface_metal *iface = NULL;
   void *pool;
   bool made;

   metal_destroy();
   metal_log = log;

   if (     !env(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, (void*)&iface)
         || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_METAL
         || iface->interface_version < RETRO_HW_RENDER_INTERFACE_METAL_VERSION
         || !iface->device
         || !iface->command_queue)
   {
      if (log)
         log(RETRO_LOG_ERROR, "[RHI] Metal: the frontend has no render interface.\n");
      return false;
   }
   metal_interface = iface;
   metal_device    = (id)iface->device;
   metal_queue     = (id)iface->command_queue;

   pool = objc_autoreleasePoolPush();
   made = metal_create();
   objc_autoreleasePoolPop(pool);
   if (!made)
   {
      if (log)
         log(RETRO_LOG_ERROR, "[RHI] Metal: the renderer cannot be made on this device.\n");
      metal_destroy();
      return false;
   }
   metal_ready = true;
   return true;
}

static unsigned metal_caps(void)
{
   return metal_ready ? RHI_CAP_MIX : 0;
}

static const rhi_frame_t *metal_frame_begin(void)
{
   if (!metal_ready)
      return NULL;
   metal_idle();
   return &metal_frame;
}

/* The texture the picture of a sync index is drawn into */
static metal_target_t *metal_target(unsigned index, uint32_t size)
{
   metal_target_t *target = &metal_targets[index];

   if (target->size == size)
      return target;
   /* (the frontend has its own reference to one it still shows) */
   metal_release(&target->texture);
   target->size    = 0;
   target->texture = metal_texture_create(METAL_FORMAT_RGBA8_UNORM, RHI_X(size), RHI_Y(size), 0,
         METAL_USAGE_SHADER_READ | METAL_USAGE_RENDER_TARGET);
   if (!target->texture)
      return NULL;
   target->size = size;
   return target;
}

/* Rows of the shared buffer into a texture */
static void metal_copy(id encoder, id texture, size_t offset, unsigned pitch, unsigned layer, unsigned y, unsigned width, unsigned height)
{
   metal_origin_t origin;
   metal_size_t size;

   origin.x    = 0;
   origin.y    = y;
   origin.z    = 0;
   size.width  = width;
   size.height = height;
   size.depth  = 1;
   ((void (*)(id, SEL, id, unsigned long, unsigned long, unsigned long, metal_size_t, id, unsigned long, unsigned long,
              metal_origin_t))objc_msgSend)(encoder,
      METAL_SEL("copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:"),
      metal_buffer, (unsigned long)offset, (unsigned long)pitch, (unsigned long)pitch * height, size, texture,
      (unsigned long)layer, 0ul, origin);
}

static void metal_present(const rhi_present_t *present)
{
   const unsigned x = RHI_X(present->origin), y = RHI_Y(present->origin);
   const unsigned w = RHI_X(present->size), h = RHI_Y(present->size);
   id commands, encoder, pass, attachment;
   metal_target_t *target;
   unsigned index;
   int32_t crop[4];
   void *pool;

   if (!metal_ready || !w || !h)
      return;
   index = metal_interface->get_sync_index(metal_interface->handle);
   if (index >= METAL_SYNC_INDICES)
      return;

   pool   = objc_autoreleasePoolPush();
   target = metal_target(index, present->size);
   if (!target)
   {
      objc_autoreleasePoolPop(pool);
      return;
   }
   /* (a software frame is written where the last one may still be read) */
   metal_idle();
   commands = metal_send(metal_queue, "commandBuffer");
   encoder  = metal_send(commands, "blitCommandEncoder");

   if (present->pixels)
   {
      memcpy(metal_buffer_map + METAL_PICTURE_OFFSET + (size_t)y * RHI_FRAME_W * sizeof(uint32_t),
            present->pixels + (size_t)y * RHI_FRAME_W, (size_t)h * RHI_FRAME_W * sizeof(uint32_t));
      metal_copy(encoder, metal_picture, METAL_PICTURE_OFFSET + (size_t)y * RHI_FRAME_W * sizeof(uint32_t),
            RHI_FRAME_W * sizeof(uint32_t), 0, y, RHI_FRAME_W, h);
   }
   else
   {
      const uint32_t *line = metal_frame.lines + (y * RHI_LINE_WORDS);
      unsigned layers = 0, width = 0, first = y, last = y, layer, row;

      /* A row can show the dots of one that is not shown itself */
      for (row = 0; row < h; row++, line += RHI_LINE_WORDS)
      {
         if (!(line[RHI_LINE_FLAGS] & RHI_FLAG_VALID) || line[RHI_LINE_ROW] >= RHI_FRAME_H)
            continue;
         layers |= line[RHI_LINE_FLAGS] >> RHI_FLAG_LAYER_SHIFT;
         if (RHI_Y(line[RHI_LINE_SPAN]) > width)
            width = RHI_Y(line[RHI_LINE_SPAN]);
         if (line[RHI_LINE_ROW] < first)
            first = line[RHI_LINE_ROW];
         if (line[RHI_LINE_ROW] > last)
            last = line[RHI_LINE_ROW];
      }

      metal_copy(encoder, metal_lines, METAL_LINES_OFFSET + (size_t)y * RHI_LINE_WORDS * sizeof(uint32_t),
            RHI_LINE_WORDS * sizeof(uint32_t), 0, y, RHI_LINE_WORDS / 4, h);
      for (layer = 0; width && layer < RHI_LAYERS; layer++)
      {
         if ((layers >> layer) & 1)
            metal_copy(encoder, metal_layers, METAL_LAYER_BYTES * layer + (size_t)first * RHI_FRAME_W * sizeof(uint64_t),
                  RHI_FRAME_W * sizeof(uint64_t), layer, first, width, last + 1 - first);
      }
   }
   metal_send_void(encoder, "endEncoding");

   /* The target's first row is the top one */
   crop[0] = (int32_t)x;
   crop[1] = (int32_t)y;
   crop[2] = 1;
   crop[3] = 0;

   /* (all of the target is drawn: nothing of it is loaded) */
   pass       = metal_send((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
   attachment = ((id (*)(id, SEL, unsigned long))objc_msgSend)(metal_send(pass, "colorAttachments"),
         METAL_SEL("objectAtIndexedSubscript:"), 0);
   metal_set_id(attachment, "setTexture:", target->texture);
   metal_set(attachment, "setLoadAction:", METAL_LOAD_DONT_CARE);
   metal_set(attachment, "setStoreAction:", METAL_STORE_STORE);
   encoder = metal_send_id(commands, "renderCommandEncoderWithDescriptor:", pass);
   metal_set_id(encoder, "setRenderPipelineState:", present->pixels ? metal_blit : metal_mix);
   if (present->pixels)
      metal_set_at(encoder, "setFragmentTexture:atIndex:", metal_picture, 0);
   else
   {
      metal_set_at(encoder, "setFragmentTexture:atIndex:", metal_layers, 0);
      metal_set_at(encoder, "setFragmentTexture:atIndex:", metal_lines, 1);
      metal_set_at(encoder, "setFragmentSamplerState:atIndex:", metal_sampler, 1);
   }
   metal_set_at(encoder, "setFragmentSamplerState:atIndex:", metal_sampler, 0);
   ((void (*)(id, SEL, const void*, unsigned long, unsigned long))objc_msgSend)(encoder,
      METAL_SEL("setFragmentBytes:length:atIndex:"), crop, sizeof(crop), 1);
   ((void (*)(id, SEL, unsigned long, unsigned long, unsigned long))objc_msgSend)(encoder,
      METAL_SEL("drawPrimitives:vertexStart:vertexCount:"), METAL_PRIMITIVE_TRIANGLE, 0, 3);
   metal_send_void(encoder, "endEncoding");

   /* Committed before the frame is shown, and kept to be waited for */
   metal_send_void(commands, "commit");
   metal_last = metal_send(commands, "retain");
   metal_interface->set_texture(metal_interface->handle, target->texture);
   objc_autoreleasePoolPop(pool);
}

static bool metal_setup(retro_environment_t env, retro_hw_context_reset_t reset, retro_hw_context_reset_t destroy)
{
   memset(&metal_hw, 0, sizeof(metal_hw));
   metal_hw.context_type    = RETRO_HW_CONTEXT_METAL;
   metal_hw.version_major   = 1;
   metal_hw.version_minor   = 0;
   metal_hw.context_reset   = reset;
   metal_hw.context_destroy = destroy;
   return env(RETRO_ENVIRONMENT_SET_HW_RENDER, &metal_hw);
}

const rhi_backend_t rhi_backend_metal =
{
   "metal",
   RETRO_HW_CONTEXT_METAL,
   metal_setup,
   metal_reset,
   metal_destroy,
   metal_caps,
   metal_frame_begin,
   metal_present
};
