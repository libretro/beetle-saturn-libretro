/* host.h for Metal ("metal"), without a Mac: a stand-in for the Objective-C
 * runtime and for what rhi/rhi_metal.c uses of Metal, in software.
 *
 * It takes the messages the renderer sends, holds them to what Metal asks
 * of its caller, and does what comes of them by running the shaders:
 * tools/rhi/metal/air_native.py turns the AIR of rhi/shaders/air.h, the very
 * bytes the core hands to newLibraryWithData:, into this machine's code.
 * Whether Apple's Metal takes that AIR, and what its compiler makes of it,
 * only shows on a Mac: passing here proves the arithmetic of the shaders
 * and the renderer's use of the interface, nothing more.
 *
 * What it holds a renderer to, and fails the test for when the host closes:
 *  - a message an object does not have, or one to nil that returns something
 *  - an object that is not given back (alloc, new and retain against
 *    release), and an autoreleased one made with no pool open
 *  - a texture used as what its descriptor did not say (shader read, render
 *    target), a slice or a region outside it, a copy that reads outside its
 *    buffer or whose rows are not whole pixels
 *  - a draw whose pipeline's colour format is not the target's, whose
 *    function is given no buffer or texture it takes, one of another kind
 *    (2D, array; unsigned), or a buffer shorter than it reads; a read
 *    outside a texture; a target that is also an input
 *  - an encoder left open at another one or at commit, a command buffer
 *    committed twice or waited for without having been
 *  - a picture that is no 2D texture a shader may read
 *  - a buffer copied from again before the core has seen the command
 *    buffer of its last copy completed (its status, or waitUntilCompleted):
 *    that memory is the GPU's until then. Where the core writes it is not
 *    the stand-in's to see: only that it asks.
 * A pass that loads nothing starts from rubbish, so a target that is not
 * drawn all over shows.
 * Command buffers run in the order they were committed, when somebody waits
 * or the picture is read: what one reads is read when it runs, so a buffer
 * written again too early shows.
 *
 * The sync index alternates. x86-64 only: objc_msgSend takes its arguments
 * as that ABI passes them.
 */
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <boolean.h>
#include <libretro.h>
#include <libretro_metal.h>

#include "host.h"
#include "metal/host_metal.h"

enum
{
   KIND_CLASS = 1, KIND_STRING, KIND_DATA, KIND_DEVICE, KIND_QUEUE, KIND_TEXTURE_DESC, KIND_TEXTURE, KIND_LIBRARY,
   KIND_FUNCTION, KIND_PIPELINE_DESC, KIND_ATTACHMENTS, KIND_ATTACHMENT, KIND_PIPELINE, KIND_SAMPLER_DESC,
   KIND_SAMPLER, KIND_BUFFER, KIND_COMMANDS, KIND_BLIT, KIND_PASS_DESC, KIND_RENDER
};

#define FORMAT_RGBA8_UNORM  70
#define FORMAT_RG32_UINT    103
#define FORMAT_RGBA32_UINT  123
#define USAGE_SHADER_READ   1
#define USAGE_RENDER_TARGET 4
#define SLOTS 8

typedef struct object object_t;

typedef struct
{
   int what;   /* 0 copy, 1 draw, 2 a pass that loads nothing begins */
   /* a copy */
   object_t *buffer, *texture;
   size_t offset, pitch;
   unsigned slice, x, y, width, height;
   /* a draw */
   object_t *pipeline, *target;
   object_t *textures[SLOTS];
   uint8_t bytes[SLOTS][64];
   unsigned bytes_length[SLOTS];
   unsigned vertices;
} step_t;

struct object
{
   int kind;
   int refs;
   const char *name;                /* a class */
   /* a texture, its descriptor, an attachment */
   unsigned type, format, width, height, layers, usage, storage;
   uint8_t *texels;
   unsigned load, store;
   object_t *texture;               /* an attachment's */
   object_t *attachments, *attachment;   /* a descriptor's array, the array's one */
   /* a library, a function, a pipeline, its descriptor */
   const sim_function_t *function;
   object_t *vertex, *fragment;
   /* a buffer, data */
   uint8_t *bytes;
   size_t length;
   /* a command buffer and its encoders */
   step_t *steps;
   unsigned num_steps;
   bool committed, done, seen;      /* seen: the core knows it is done */
   unsigned unseen;                 /* a buffer: copies of it the core has not seen done */
   object_t *commands, *open;       /* an encoder's buffer; a buffer's open encoder */
   step_t draw;                     /* what a render encoder has bound */
   object_t *next;                  /* the queue's committed ones */
};

static unsigned errors, alive;
static object_t *device, *queue, *queue_first, *queue_last;
static object_t **pool[16];
static unsigned pool_count[16], pool_room[16], pools;
static struct retro_hw_render_interface_metal interface_metal;
static object_t *shown;
static unsigned sync_index;
static uint32_t *picture;

void host_log(enum retro_log_level level, const char *fmt, ...)
{
   va_list args;

   if (level < RETRO_LOG_WARN && !getenv("RHI_TEST_VERBOSE"))
      return;
   va_start(args, fmt);
   vfprintf(stderr, fmt, args);
   va_end(args);
}

static void wrong(const char *fmt, ...)
{
   va_list args;

   fprintf(stderr, "host: ");
   va_start(args, fmt);
   vfprintf(stderr, fmt, args);
   va_end(args);
   fprintf(stderr, "\n");
   errors++;
}

/* ---- objects ---- */

static object_t *make(int kind)
{
   object_t *object = (object_t*)calloc(1, sizeof(*object));

   if (!object)
      abort();
   object->kind = kind;
   object->refs = 1;
   alive++;
   return object;
}

static void let_go(object_t *object);

static void retain(object_t *object)
{
   if (object)
      object->refs++;
}

static void let_go(object_t *object)
{
   unsigned i, k;

   if (!object)
      return;
   if (object->refs <= 0)
   {
      wrong("an object released more often than it was kept");
      return;
   }
   if (--object->refs)
      return;
   let_go(object->texture);
   let_go(object->attachments);
   let_go(object->attachment);
   let_go(object->vertex);
   let_go(object->fragment);
   let_go(object->commands);
   for (i = 0; i < object->num_steps; i++)
   {
      let_go(object->steps[i].buffer);
      let_go(object->steps[i].texture);
      let_go(object->steps[i].pipeline);
      let_go(object->steps[i].target);
      for (k = 0; k < SLOTS; k++)
         let_go(object->steps[i].textures[k]);
   }
   for (k = 0; k < SLOTS; k++)
      let_go(object->draw.textures[k]);
   let_go(object->draw.pipeline);
   free(object->steps);
   free(object->texels);
   free(object->bytes);
   free(object);
   alive--;
}

/* Given to the caller without a reference of its own */
static object_t *autoreleased(object_t *object)
{
   if (!pools)
   {
      wrong("an autoreleased object with no pool open: it is never let go of");
      return object;
   }
   if (pool_count[pools - 1] == pool_room[pools - 1])
   {
      pool_room[pools - 1] = pool_room[pools - 1] ? pool_room[pools - 1] * 2 : 16;
      pool[pools - 1]      = (object_t**)realloc(pool[pools - 1], pool_room[pools - 1] * sizeof(object_t*));
   }
   pool[pools - 1][pool_count[pools - 1]++] = object;
   return object;
}

void *objc_autoreleasePoolPush(void)
{
   if (pools == 16)
      abort();
   pool_count[pools] = 0;
   return (void*)(size_t)(++pools);
}

void objc_autoreleasePoolPop(void *token)
{
   unsigned i;

   if ((size_t)token != pools)
   {
      wrong("a pool popped that is not the newest");
      return;
   }
   pools--;
   for (i = 0; i < pool_count[pools]; i++)
      let_go(pool[pools][i]);
}

const char *sel_registerName(const char *name)
{
   return name;
}

void *objc_getClass(const char *name)
{
   static object_t classes[8];
   unsigned i;

   for (i = 0; i < 8 && classes[i].kind; i++)
   {
      if (!strcmp(classes[i].name, name))
         return &classes[i];
   }
   if (i == 8)
      abort();
   classes[i].kind = KIND_CLASS;
   classes[i].name = name;
   classes[i].refs = 1;
   return &classes[i];
}

void *dispatch_data_create(const void *buffer, size_t size, void *queue_unused, void *destructor)
{
   object_t *data = make(KIND_DATA);

   (void)queue_unused; (void)destructor;
   data->bytes  = (uint8_t*)malloc(size);
   data->length = size;
   memcpy(data->bytes, buffer, size);
   return data;
}

void dispatch_release(void *object)
{
   let_go((object_t*)object);
}

/* ---- textures ---- */

static unsigned texel_bytes(unsigned format)
{
   return (format == FORMAT_RGBA8_UNORM) ? 4 : (format == FORMAT_RG32_UINT) ? 8 : (format == FORMAT_RGBA32_UINT) ? 16 : 0;
}

/* What a shader reads: air_native.py's way into a texture */
void sim_read(void *handle, int x, int y, int slice, int level, int as_uint, void *out)
{
   const object_t *texture = (const object_t*)handle;
   const uint8_t *texel;
   uint32_t words[4] = { 0, 0, 0, 1 };
   float values[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

   if (     !texture
         || level
         || x < 0 || y < 0 || (unsigned)x >= texture->width || (unsigned)y >= texture->height
         || (slice >= 0 && (unsigned)slice >= texture->layers))
   {
      static bool said;

      if (!said)
         wrong("a shader reads outside a texture (%d, %d, slice %d, level %d)", x, y, slice, level);
      said = true;
      errors++;
      memset(out, 0, 16);
      return;
   }
   texel = texture->texels + ((size_t)((slice > 0) ? slice : 0) * texture->height + y) * texture->width * texel_bytes(texture->format)
      + (size_t)x * texel_bytes(texture->format);
   switch (texture->format)
   {
      case FORMAT_RG32_UINT:
         memcpy(words, texel, 8);
         break;
      case FORMAT_RGBA32_UINT:
         memcpy(words, texel, 16);
         break;
      default:
         values[0] = texel[0] / 255.0f;
         values[1] = texel[1] / 255.0f;
         values[2] = texel[2] / 255.0f;
         values[3] = texel[3] / 255.0f;
         break;
   }
   if (as_uint)
      memcpy(out, words, 16);
   else
      memcpy(out, values, 16);
}

/* ---- running a command buffer ---- */

static float edge(const float *a, const float *b, float x, float y)
{
   return (b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0]);
}

static void run_draw(const step_t *step)
{
   const sim_function_t *vertex = step->pipeline->vertex->function, *fragment = step->pipeline->fragment->function;
   object_t *target = step->target;
   void *bound[16];
   float corner[3][4], area;
   unsigned i, x, y;

   memset(bound, 0, sizeof(bound));
   if (step->vertices != 3)
   {
      wrong("a draw of %u vertices: the stand-in draws one triangle", step->vertices);
      return;
   }
   for (i = 0; i < 3; i++)
   {
      float position[4];

      ((void (*)(void*, int, float*))vertex->run)(bound, (int)i, position);
      /* (clip space's y goes up, a texture's rows go down) */
      corner[i][0] = (position[0] / position[3] * 0.5f + 0.5f) * (float)target->width;
      corner[i][1] = (0.5f - position[1] / position[3] * 0.5f) * (float)target->height;
   }
   area = edge(corner[0], corner[1], corner[2][0], corner[2][1]);

   for (i = 0; i < fragment->num_args; i++)
   {
      const sim_arg_t *arg = &fragment->args[i];

      if (arg->kind == SIM_ARG_BUFFER)
      {
         if (arg->index >= SLOTS || step->bytes_length[arg->index] < (unsigned)arg->size)
         {
            wrong("a draw whose fragment function reads %d bytes of buffer %d, which has %u", arg->size, arg->index,
                  arg->index < SLOTS ? step->bytes_length[arg->index] : 0);
            return;
         }
         bound[i] = (void*)step->bytes[arg->index];
      }
      else if (arg->kind == SIM_ARG_TEXTURE)
      {
         object_t *texture = (arg->index < SLOTS) ? step->textures[arg->index] : NULL;

         if (!texture)
         {
            wrong("a draw whose fragment function takes texture %d, which is not bound", arg->index);
            return;
         }
         if (     (texture->type == 3) != (arg->shape == 1)
               || (texture->format != FORMAT_RGBA8_UNORM) != (arg->is_uint != 0))
         {
            wrong("a draw with texture %d of another kind than its fragment function takes", arg->index);
            return;
         }
         if (texture == target)
         {
            wrong("a draw that reads the texture it draws into");
            return;
         }
         bound[i] = texture;
      }
   }

   for (y = 0; y < target->height; y++)
   {
      for (x = 0; x < target->width; x++)
      {
         const float px = (float)x + 0.5f, py = (float)y + 0.5f;
         const float e0 = edge(corner[0], corner[1], px, py), e1 = edge(corner[1], corner[2], px, py), e2 = edge(corner[2], corner[0], px, py);
         uint8_t *texel = target->texels + ((size_t)y * target->width + x) * 4;
         float colour[4];
         unsigned k;

         if (area > 0.0f ? (e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) : (e0 > 0.0f || e1 > 0.0f || e2 > 0.0f))
            continue;
         ((void (*)(void*, float, float, float*))fragment->run)(bound, px, py, colour);
         for (k = 0; k < 4; k++)
         {
            const float value = (colour[k] < 0.0f) ? 0.0f : (colour[k] > 1.0f) ? 1.0f : colour[k];

            texel[k] = (uint8_t)floor((double)(value * 255.0f + 0.5f));
         }
      }
   }
}

static void run(object_t *commands)
{
   unsigned i;

   for (i = 0; i < commands->num_steps; i++)
   {
      const step_t *step = &commands->steps[i];

      if (step->what == 0)
      {
         const unsigned size = texel_bytes(step->texture->format);
         unsigned row;

         for (row = 0; row < step->height; row++)
            memcpy(step->texture->texels + (((size_t)step->slice * step->texture->height + step->y + row) * step->texture->width + step->x) * size,
                  step->buffer->bytes + step->offset + (size_t)row * step->pitch, (size_t)step->width * size);
      }
      else if (step->what == 1)
         run_draw(step);
      else
      {
         /* A pass that loads nothing: what the target had is gone */
         memset(step->target->texels, 0xA5, (size_t)step->target->width * step->target->height * 4);
      }
   }
   commands->done = true;
}

/* The core has been told that a command buffer is done */
static void see(object_t *commands)
{
   unsigned i;

   if (commands->seen)
      return;
   commands->seen = true;
   for (i = 0; i < commands->num_steps; i++)
   {
      if (commands->steps[i].what == 0)
         commands->steps[i].buffer->unseen--;
   }
}

/* The GPU gets to all the queue has, or as far as one of them */
static void advance(object_t *until)
{
   while (queue_first)
   {
      object_t *commands = queue_first;

      queue_first = commands->next;
      if (!queue_first)
         queue_last = NULL;
      run(commands);
      let_go(commands);
      if (commands == until)
         break;
   }
}

static step_t *add_step(object_t *commands)
{
   commands->steps = (step_t*)realloc(commands->steps, (commands->num_steps + 1) * sizeof(step_t));
   memset(&commands->steps[commands->num_steps], 0, sizeof(step_t));
   return &commands->steps[commands->num_steps++];
}

/* ---- messages ---- */

#define IS(text) (!strcmp(sel, text))

/* As the x86-64 ABI passes what rhi_metal.c calls it with: four words in
 * registers after the receiver and the selector, the rest (structures of
 * three words among them) on the stack in order */
void *objc_msgSend(void *receiver, const char *sel, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d,
      uintptr_t e, uintptr_t f, uintptr_t g, uintptr_t h, uintptr_t i, uintptr_t j, uintptr_t k, uintptr_t l, uintptr_t m)
{
   object_t *self = (object_t*)receiver;

   if (!self)
   {
      wrong("%s sent to nil", sel);
      return NULL;
   }
   if (IS("retain"))
   {
      retain(self);
      return self;
   }
   if (IS("release"))
   {
      if (self->kind != KIND_CLASS && self != device && self != queue)
         let_go(self);
      return NULL;
   }

   switch (self->kind)
   {
      case KIND_CLASS:
         if (IS("new") && !strcmp(self->name, "MTLTextureDescriptor"))
         {
            object_t *made = make(KIND_TEXTURE_DESC);

            made->type   = 2;
            made->layers = 1;
            made->usage  = USAGE_SHADER_READ;
            return made;
         }
         if (IS("new") && !strcmp(self->name, "MTLRenderPipelineDescriptor"))
         {
            object_t *made = make(KIND_PIPELINE_DESC);

            made->attachments             = make(KIND_ATTACHMENTS);
            made->attachments->attachment = make(KIND_ATTACHMENT);
            return made;
         }
         if (IS("new") && !strcmp(self->name, "MTLSamplerDescriptor"))
            return make(KIND_SAMPLER_DESC);
         if (IS("renderPassDescriptor") && !strcmp(self->name, "MTLRenderPassDescriptor"))
         {
            object_t *made = make(KIND_PASS_DESC);

            made->attachments             = make(KIND_ATTACHMENTS);
            made->attachments->attachment = make(KIND_ATTACHMENT);
            made->attachments->attachment->store = 1;
            return autoreleased(made);
         }
         if (IS("stringWithUTF8String:") && !strcmp(self->name, "NSString"))
         {
            object_t *made = make(KIND_STRING);

            made->name = (const char*)a;
            return autoreleased(made);
         }
         break;

      case KIND_TEXTURE_DESC:
         if (IS("setTextureType:"))  { self->type = (unsigned)a; return NULL; }
         if (IS("setPixelFormat:"))  { self->format = (unsigned)a; return NULL; }
         if (IS("setWidth:"))        { self->width = (unsigned)a; return NULL; }
         if (IS("setHeight:"))       { self->height = (unsigned)a; return NULL; }
         if (IS("setArrayLength:"))  { self->layers = (unsigned)a; return NULL; }
         if (IS("setUsage:"))        { self->usage = (unsigned)a; return NULL; }
         if (IS("setStorageMode:"))  { self->storage = (unsigned)a; return NULL; }
         break;

      case KIND_DEVICE:
         if (IS("newTextureWithDescriptor:"))
         {
            const object_t *desc = (const object_t*)a;
            object_t *made;

            if (!desc || desc->kind != KIND_TEXTURE_DESC || !texel_bytes(desc->format) || !desc->width || !desc->height
                  || (desc->type != 2 && desc->type != 3) || (desc->type == 2 && desc->layers != 1) || !desc->layers)
            {
               wrong("a texture of a descriptor the stand-in does not have");
               return NULL;
            }
            if ((desc->usage & USAGE_RENDER_TARGET) && desc->format != FORMAT_RGBA8_UNORM)
            {
               wrong("a render target of a format the stand-in does not draw");
               return NULL;
            }
            made         = make(KIND_TEXTURE);
            made->type   = desc->type;
            made->format = desc->format;
            made->width  = desc->width;
            made->height = desc->height;
            made->layers = desc->layers;
            made->usage  = desc->usage;
            made->texels = (uint8_t*)calloc((size_t)desc->width * desc->height * desc->layers, texel_bytes(desc->format));
            return made;
         }
         if (IS("newLibraryWithData:error:"))
         {
            const object_t *data = (const object_t*)a;
            unsigned n;

            for (n = 0; data && data->kind == KIND_DATA && n < sim_num_functions; n++)
            {
               if (data->length == sim_functions[n].bytes && !memcmp(data->bytes, sim_functions[n].library, data->length))
               {
                  object_t *made = make(KIND_LIBRARY);

                  made->function = &sim_functions[n];
                  return made;
               }
            }
            wrong("a library that is none of rhi/shaders/air.h, or not all of one");
            return NULL;
         }
         if (IS("newRenderPipelineStateWithDescriptor:error:"))
         {
            const object_t *desc = (const object_t*)a;
            object_t *made;

            if (     !desc || desc->kind != KIND_PIPELINE_DESC
                  || !desc->vertex || desc->vertex->function->stage != 0
                  || !desc->fragment || desc->fragment->function->stage != 1
                  || desc->attachments->attachment->format != FORMAT_RGBA8_UNORM)
            {
               wrong("a pipeline state without a vertex and a fragment function, or of a colour format the stand-in does not draw");
               return NULL;
            }
            made           = make(KIND_PIPELINE);
            made->vertex   = desc->vertex;
            made->fragment = desc->fragment;
            made->format   = desc->attachments->attachment->format;
            retain(made->vertex);
            retain(made->fragment);
            return made;
         }
         if (IS("newSamplerStateWithDescriptor:"))
            return make(KIND_SAMPLER);
         if (IS("newBufferWithLength:options:"))
         {
            object_t *made = make(KIND_BUFFER);

            made->length = (size_t)a;
            made->bytes  = (uint8_t*)calloc(1, made->length);
            if (b >> 4)
               wrong("a buffer that is not of shared memory: its contents cannot be written");
            return made;
         }
         break;

      case KIND_LIBRARY:
         if (IS("newFunctionWithName:"))
         {
            const object_t *name = (const object_t*)a;
            object_t *made;

            if (!name || name->kind != KIND_STRING || strcmp(name->name, "main0"))
               return NULL;
            made           = make(KIND_FUNCTION);
            made->function = self->function;
            return made;
         }
         break;

      case KIND_PIPELINE_DESC:
         if (IS("setVertexFunction:") || IS("setFragmentFunction:"))
         {
            object_t **slot = IS("setVertexFunction:") ? &self->vertex : &self->fragment;
            object_t *function = (object_t*)a;

            if (function && function->kind != KIND_FUNCTION)
            {
               wrong("%s with what is no function", sel);
               return NULL;
            }
            retain(function);
            let_go(*slot);
            *slot = function;
            return NULL;
         }
         if (IS("colorAttachments"))
            return self->attachments;
         break;

      case KIND_PASS_DESC:
         if (IS("colorAttachments"))
            return self->attachments;
         break;

      case KIND_ATTACHMENTS:
         if (IS("objectAtIndexedSubscript:"))
         {
            if (a)
               wrong("colour attachment %lu: the stand-in has one", (unsigned long)a);
            return self->attachment;
         }
         break;

      case KIND_ATTACHMENT:
         if (IS("setPixelFormat:"))  { self->format = (unsigned)a; return NULL; }
         if (IS("setLoadAction:"))   { self->load = (unsigned)a; return NULL; }
         if (IS("setStoreAction:"))  { self->store = (unsigned)a; return NULL; }
         if (IS("setTexture:"))
         {
            retain((object_t*)a);
            let_go(self->texture);
            self->texture = (object_t*)a;
            return NULL;
         }
         break;

      case KIND_BUFFER:
         if (IS("contents"))
            return self->bytes;
         break;

      case KIND_QUEUE:
         if (IS("commandBuffer"))
            return autoreleased(make(KIND_COMMANDS));
         break;

      case KIND_COMMANDS:
         if (IS("status"))
         {
            if (self->done)
               see(self);
            return (void*)(size_t)(self->done ? 4 : self->committed ? 2 : 0);
         }
         if (IS("waitUntilCompleted"))
         {
            if (!self->committed)
               wrong("waitUntilCompleted on a command buffer that was not committed: it never returns");
            else
            {
               if (!self->done)
                  advance(self);
               see(self);
            }
            return NULL;
         }
         if (IS("commit"))
         {
            if (self->committed)
               wrong("a command buffer committed twice");
            else if (self->open)
               wrong("a command buffer committed with an encoder open");
            else
            {
               unsigned n;

               for (n = 0; n < self->num_steps; n++)
               {
                  if (self->steps[n].what == 0)
                     self->steps[n].buffer->unseen++;
               }
               self->committed = true;
               retain(self);
               if (queue_last)
                  queue_last->next = self;
               else
                  queue_first = self;
               queue_last = self;
            }
            return NULL;
         }
         if (IS("blitCommandEncoder") || IS("renderCommandEncoderWithDescriptor:"))
         {
            object_t *made;

            if (self->committed || self->open)
            {
               wrong("an encoder of a command buffer that is committed or has one open");
               return NULL;
            }
            if (IS("blitCommandEncoder"))
               made = make(KIND_BLIT);
            else
            {
               const object_t *pass = (const object_t*)a;
               object_t *target = (pass && pass->kind == KIND_PASS_DESC) ? pass->attachments->attachment->texture : NULL;

               if (!target || target->kind != KIND_TEXTURE || !(target->usage & USAGE_RENDER_TARGET))
               {
                  wrong("a pass whose colour attachment is no render target");
                  return NULL;
               }
               if (pass->attachments->attachment->store != 1)
                  wrong("a pass that does not store what it draws");
               made              = make(KIND_RENDER);
               made->draw.target = target;
               if (pass->attachments->attachment->load == 0)
               {
                  /* (nothing is loaded: what was there is gone) */
                  step_t *step = add_step(self);

                  step->what = 2;
                  step->target = target;
                  retain(target);
               }
            }
            made->commands = self;
            retain(self);
            self->open = made;
            return autoreleased(made);
         }
         break;

      case KIND_BLIT:
      case KIND_RENDER:
         if (!self->commands || self->commands->open != self)
         {
            wrong("%s to an encoder that has ended", sel);
            return NULL;
         }
         if (IS("endEncoding"))
         {
            self->commands->open = NULL;
            return NULL;
         }
         if (self->kind == KIND_BLIT
               && IS("copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:"))
         {
            object_t *buffer = (object_t*)a, *texture = (object_t*)h;
            const size_t offset = (size_t)b, pitch = (size_t)c, image = (size_t)d;
            const unsigned width = (unsigned)e, height = (unsigned)f, depth = (unsigned)g;
            const unsigned slice = (unsigned)i, level = (unsigned)j, x = (unsigned)k, y = (unsigned)l, z = (unsigned)m;
            unsigned size;
            step_t *step;

            if (!buffer || buffer->kind != KIND_BUFFER || !texture || texture->kind != KIND_TEXTURE)
            {
               wrong("a copy from what is no buffer or to what is no texture");
               return NULL;
            }
            size = texel_bytes(texture->format);
            if (     !width || !height || depth != 1 || level || z
                  || slice >= texture->layers || x + width > texture->width || y + height > texture->height)
            {
               wrong("a copy to outside its texture (%ux%u at %u,%u of slice %u)", width, height, x, y, slice);
               return NULL;
            }
            if (     (offset % size) || (pitch % size) || pitch < (size_t)width * size || image < pitch * height
                  || offset + pitch * (height - 1) + (size_t)width * size > buffer->length)
            {
               wrong("a copy whose rows are not whole pixels, or that reads outside its buffer");
               return NULL;
            }
            if (buffer->unseen)
            {
               static bool said;

               if (!said)
                  wrong("a buffer copied from again before the core has seen its last copy completed");
               said = true;
               errors++;
            }
            step          = add_step(self->commands);
            step->what    = 0;
            step->buffer  = buffer;
            step->texture = texture;
            step->offset  = offset;
            step->pitch   = pitch;
            step->slice   = slice;
            step->x       = x;
            step->y       = y;
            step->width   = width;
            step->height  = height;
            retain(buffer);
            retain(texture);
            return NULL;
         }
         if (self->kind == KIND_RENDER)
         {
            if (IS("setRenderPipelineState:"))
            {
               object_t *pipeline = (object_t*)a;

               if (!pipeline || pipeline->kind != KIND_PIPELINE)
               {
                  wrong("setRenderPipelineState: with what is none");
                  return NULL;
               }
               retain(pipeline);
               let_go(self->draw.pipeline);
               self->draw.pipeline = pipeline;
               return NULL;
            }
            if (IS("setFragmentTexture:atIndex:"))
            {
               object_t *texture = (object_t*)a;

               if (b >= SLOTS || (texture && (texture->kind != KIND_TEXTURE || !(texture->usage & USAGE_SHADER_READ))))
               {
                  wrong("setFragmentTexture:atIndex: with what no shader may read, or at an index the stand-in has not");
                  return NULL;
               }
               retain(texture);
               let_go(self->draw.textures[b]);
               self->draw.textures[b] = texture;
               return NULL;
            }
            if (IS("setFragmentSamplerState:atIndex:"))
            {
               if (a && ((object_t*)a)->kind != KIND_SAMPLER)
                  wrong("setFragmentSamplerState:atIndex: with what is no sampler state");
               return NULL;
            }
            if (IS("setFragmentBytes:length:atIndex:"))
            {
               if (c >= SLOTS || b > sizeof(self->draw.bytes[0]) || !a)
               {
                  wrong("setFragmentBytes:length:atIndex: with more bytes or at an index the stand-in has not");
                  return NULL;
               }
               memcpy(self->draw.bytes[c], (const void*)a, (size_t)b);
               self->draw.bytes_length[c] = (unsigned)b;
               return NULL;
            }
            if (IS("drawPrimitives:vertexStart:vertexCount:"))
            {
               step_t *step;
               unsigned n;

               if (a != 3 || b)
               {
                  wrong("a draw that is not of triangles from vertex 0");
                  return NULL;
               }
               if (!self->draw.pipeline)
               {
                  wrong("a draw with no pipeline state");
                  return NULL;
               }
               if (self->draw.pipeline->format != self->draw.target->format)
               {
                  wrong("a draw whose pipeline state is of another colour format than the pass's attachment");
                  return NULL;
               }
               step           = add_step(self->commands);
               *step          = self->draw;
               step->what     = 1;
               step->vertices = (unsigned)c;
               retain(step->pipeline);
               retain(step->target);
               for (n = 0; n < SLOTS; n++)
                  retain(step->textures[n]);
               return NULL;
            }
         }
         break;

      default:
         break;
   }
   wrong("an object of kind %d has no %s", self->kind, sel);
   return NULL;
}

/* ---- the frontend ---- */

static void set_texture(void *handle, void *texture)
{
   object_t *object = (object_t*)texture;

   (void)handle;
   if (object && (object->kind != KIND_TEXTURE || !(object->usage & USAGE_SHADER_READ) || object->format != FORMAT_RGBA8_UNORM
            || object->type != 2))
   {
      wrong("a picture that is no 2D texture a shader may read, of a format the frontend shows");
      return;
   }
   retain(object);
   let_go(shown);
   shown = object;
}

static unsigned get_sync_index(void *handle)
{
   (void)handle;
   return sync_index;
}

static unsigned get_sync_index_mask(void *handle)
{
   (void)handle;
   return 3;
}

static void wait_sync_index(void *handle)
{
   (void)handle;
}

bool host_open(const char *api)
{
   if (strcmp(api, "metal"))
      return false;
   picture = (uint32_t*)malloc(704 * 576 * sizeof(uint32_t));
   device  = make(KIND_DEVICE);
   queue   = make(KIND_QUEUE);
   alive   = 0;
   return picture != NULL;
}

void host_close(void)
{
   advance(NULL);
   let_go(shown);
   shown = NULL;
   if (pools)
      wrong("%u pools left open", pools);
   if (alive)
      wrong("%u objects were not given back", alive);
   if (errors)
   {
      fprintf(stderr, "host: %u breaches of what Metal asks\n", errors);
      exit(1);
   }
}

bool host_environment(unsigned cmd, void *data)
{
   switch (cmd)
   {
      case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
         *(unsigned*)data = RETRO_HW_CONTEXT_METAL;
         return true;
      case RETRO_ENVIRONMENT_SET_HW_RENDER:
         return ((const struct retro_hw_render_callback*)data)->context_type == RETRO_HW_CONTEXT_METAL;
      case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE:
         interface_metal.interface_type      = RETRO_HW_RENDER_INTERFACE_METAL;
         interface_metal.interface_version   = RETRO_HW_RENDER_INTERFACE_METAL_VERSION;
         interface_metal.handle              = &interface_metal;
         interface_metal.device              = device;
         interface_metal.command_queue       = queue;
         interface_metal.set_texture         = set_texture;
         interface_metal.get_sync_index      = get_sync_index;
         interface_metal.get_sync_index_mask = get_sync_index_mask;
         interface_metal.wait_sync_index     = wait_sync_index;
         *(const void**)data = &interface_metal;
         return true;
      default:
         break;
   }
   return false;
}

const uint32_t *host_read(unsigned width, unsigned height)
{
   unsigned x, y;

   sync_index ^= 1;
   if (!shown)
   {
      wrong("a picture without a texture");
      return NULL;
   }
   if (shown->width < width || shown->height < height)
   {
      wrong("a picture smaller than was said");
      return NULL;
   }
   /* The frontend's own commands come after the core's */
   advance(NULL);
   for (y = 0; y < height; y++)
   {
      const uint8_t *row = shown->texels + (size_t)y * shown->width * 4;

      for (x = 0; x < width; x++)
         picture[y * width + x] = ((uint32_t)row[x * 4] << 16) | ((uint32_t)row[x * 4 + 1] << 8) | row[x * 4 + 2];
   }
   return picture;
}
