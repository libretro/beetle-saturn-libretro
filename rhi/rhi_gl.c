/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* rhi_gl.c - the OpenGL renderer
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
** One backend for every OpenGL the frontend can give, in four tiers that the
** context's version picks (gl_tier):
**
**   mix    OpenGL 3.3 and OpenGL ES 3.0 on: shaders with integers, so frames
**          are mixed (rhi/shaders/mix.frag).
**   glsl   OpenGL 2.0 to 3.2 and OpenGL ES 2.0: a program that shows the
**          software renderer's picture.
**   arb    OpenGL 1.x with ARB_fragment_program: the same picture through
**          an assembly program, which puts the bytes of a pixel in order (an
**          OpenGL before 1.2 has no BGRA to be sent them as).
**   fixed  OpenGL 1.x: the same picture on a textured quad, with no program.
**
** In the mix tier, OpenGL 4.4 (or ARB_buffer_storage) lends the frame as a
** buffer that stays mapped: the render thread writes the layers' dots where
** the GPU copies them from, and a fence says when they may be written
** again. Without it the lent frame is memory of our own that is sent to the
** textures when it is presented, one copy more.
**
** The programs are built when the context comes, never in a frame. The
** functions are the frontend's (get_proc_address), and the few names of
** OpenGL that are used are declared here: the core is built without OpenGL's
** headers or libraries.
*/

#include <stdlib.h>
#include <string.h>

#include "rhi.h"
#include "shaders/glsl.h"

#if defined(_WIN32) && !defined(_WIN64)
#define RHI_GLAPI __stdcall
#else
#define RHI_GLAPI
#endif

typedef unsigned int  GLenum;
typedef unsigned int  GLuint;
typedef int           GLint;
typedef int           GLsizei;
typedef unsigned char GLboolean;
typedef unsigned char GLubyte;
typedef float         GLfloat;
typedef char          GLchar;
typedef ptrdiff_t     GLsizeiptr;
typedef ptrdiff_t     GLintptr;
typedef unsigned int  GLbitfield;
typedef uint64_t      GLuint64;
typedef void         *GLsync;

#define GL_TRIANGLES              0x0004
#define GL_QUADS                  0x0007
#define GL_CULL_FACE              0x0B44
#define GL_LIGHTING               0x0B50
#define GL_FOG                    0x0B60
#define GL_DEPTH_TEST             0x0B71
#define GL_STENCIL_TEST           0x0B90
#define GL_ALPHA_TEST             0x0BC0
#define GL_DITHER                 0x0BD0
#define GL_BLEND                  0x0BE2
#define GL_SCISSOR_TEST           0x0C11
#define GL_UNPACK_ROW_LENGTH      0x0CF2
#define GL_UNPACK_SKIP_ROWS       0x0CF3
#define GL_UNPACK_SKIP_PIXELS     0x0CF4
#define GL_UNPACK_ALIGNMENT       0x0CF5
#define GL_TEXTURE_2D             0x0DE1
#define GL_UNSIGNED_BYTE          0x1401
#define GL_UNSIGNED_INT           0x1405
#define GL_FLOAT                  0x1406
#define GL_MODELVIEW              0x1700
#define GL_PROJECTION             0x1701
#define GL_TEXTURE                0x1702
#define GL_RGBA                   0x1908
#define GL_REPLACE                0x1E01
#define GL_VERSION                0x1F02
#define GL_EXTENSIONS             0x1F03
#define GL_TEXTURE_ENV_MODE       0x2200
#define GL_TEXTURE_ENV            0x2300
#define GL_NEAREST                0x2600
#define GL_TEXTURE_MAG_FILTER     0x2800
#define GL_TEXTURE_MIN_FILTER     0x2801
#define GL_TEXTURE_WRAP_S         0x2802
#define GL_TEXTURE_WRAP_T         0x2803
#define GL_CLAMP                  0x2900
#define GL_RGBA8                  0x8058
#define GL_BGRA                   0x80E1
#define GL_CLAMP_TO_EDGE          0x812F
#define GL_TEXTURE_MAX_LEVEL      0x813D
#define GL_RG_INTEGER             0x8228
#define GL_RG32UI                 0x823C
#define GL_TEXTURE0               0x84C0
#define GL_ARRAY_BUFFER           0x8892
#define GL_STATIC_DRAW            0x88E4
#define GL_PIXEL_UNPACK_BUFFER    0x88EC
#define GL_FRAGMENT_SHADER        0x8B30
#define GL_VERTEX_SHADER          0x8B31
#define GL_COMPILE_STATUS         0x8B81
#define GL_LINK_STATUS            0x8B82
#define GL_TEXTURE_2D_ARRAY       0x8C1A
#define GL_FRAMEBUFFER            0x8D40
#define GL_RGBA32UI               0x8D70
#define GL_RGBA_INTEGER           0x8D99
#define GL_FRAMEBUFFER_SRGB       0x8DB9
#define GL_NUM_EXTENSIONS         0x821D
#define GL_FRAGMENT_PROGRAM_ARB   0x8804
#define GL_PROGRAM_ERROR_POSITION_ARB 0x864B
#define GL_PROGRAM_FORMAT_ASCII_ARB 0x8875
#define GL_MAP_WRITE_BIT          0x0002
#define GL_MAP_PERSISTENT_BIT     0x0040
#define GL_MAP_COHERENT_BIT       0x0080
#define GL_SYNC_FLUSH_COMMANDS_BIT 0x0001
#define GL_SYNC_GPU_COMMANDS_COMPLETE 0x9117
#define GL_ALREADY_SIGNALED       0x911A
#define GL_CONDITION_SATISFIED    0x911C

/* How long a frame waits for the one before it to have been read */
#define GL_FENCE_TIMEOUT_NS       2000000000u

/* X(result, name, arguments): the functions of every tier, then those of a
 * program, then the mix tier's */
#define GL_FUNCS_BASE(X) \
   X(const GLubyte *, GetString, (GLenum)) \
   X(void, GenTextures, (GLsizei, GLuint *)) \
   X(void, DeleteTextures, (GLsizei, const GLuint *)) \
   X(void, BindTexture, (GLenum, GLuint)) \
   X(void, TexParameteri, (GLenum, GLenum, GLint)) \
   X(void, TexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
   X(void, TexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *)) \
   X(void, PixelStorei, (GLenum, GLint)) \
   X(void, Viewport, (GLint, GLint, GLsizei, GLsizei)) \
   X(void, Disable, (GLenum)) \
   X(void, Enable, (GLenum)) \
   X(void, ColorMask, (GLboolean, GLboolean, GLboolean, GLboolean)) \
   X(void, GetIntegerv, (GLenum, GLint *)) \
   X(void, DrawArrays, (GLenum, GLint, GLsizei))

#define GL_FUNCS_FIXED(X) \
   X(void, MatrixMode, (GLenum)) \
   X(void, LoadIdentity, (void)) \
   X(void, TexEnvi, (GLenum, GLenum, GLint)) \
   X(void, Begin, (GLenum)) \
   X(void, End, (void)) \
   X(void, TexCoord2f, (GLfloat, GLfloat)) \
   X(void, Vertex2f, (GLfloat, GLfloat))

#define GL_FUNCS_PROGRAM(X) \
   X(void, ActiveTexture, (GLenum)) \
   X(GLuint, CreateShader, (GLenum)) \
   X(void, ShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) \
   X(void, CompileShader, (GLuint)) \
   X(void, GetShaderiv, (GLuint, GLenum, GLint *)) \
   X(void, GetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
   X(void, DeleteShader, (GLuint)) \
   X(GLuint, CreateProgram, (void)) \
   X(void, AttachShader, (GLuint, GLuint)) \
   X(void, BindAttribLocation, (GLuint, GLuint, const GLchar *)) \
   X(void, LinkProgram, (GLuint)) \
   X(void, GetProgramiv, (GLuint, GLenum, GLint *)) \
   X(void, GetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
   X(void, DeleteProgram, (GLuint)) \
   X(void, UseProgram, (GLuint)) \
   X(GLint, GetUniformLocation, (GLuint, const GLchar *)) \
   X(void, Uniform1i, (GLint, GLint)) \
   X(void, Uniform4i, (GLint, GLint, GLint, GLint, GLint)) \
   X(void, Uniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat)) \
   X(void, GenBuffers, (GLsizei, GLuint *)) \
   X(void, DeleteBuffers, (GLsizei, const GLuint *)) \
   X(void, BindBuffer, (GLenum, GLuint)) \
   X(void, BufferData, (GLenum, GLsizeiptr, const void *, GLenum)) \
   X(void, VertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
   X(void, EnableVertexAttribArray, (GLuint)) \
   X(void, DisableVertexAttribArray, (GLuint))

#define GL_FUNCS_MIX(X) \
   X(void, TexImage3D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
   X(void, TexSubImage3D, (GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const void *)) \
   X(void, GenVertexArrays, (GLsizei, GLuint *)) \
   X(void, DeleteVertexArrays, (GLsizei, const GLuint *)) \
   X(void, BindVertexArray, (GLuint))

/* The assembly program of the arb tier */
#define GL_FUNCS_ARB(X) \
   X(void, GenProgramsARB, (GLsizei, GLuint *)) \
   X(void, DeleteProgramsARB, (GLsizei, const GLuint *)) \
   X(void, BindProgramARB, (GLenum, GLuint)) \
   X(void, ProgramStringARB, (GLenum, GLenum, GLsizei, const void *))

/* The mapped frame of OpenGL 4.4 */
#define GL_FUNCS_MAP(X) \
   X(void, BufferStorage, (GLenum, GLsizeiptr, const void *, GLbitfield)) \
   X(void *, MapBufferRange, (GLenum, GLintptr, GLsizeiptr, GLbitfield)) \
   X(GLboolean, UnmapBuffer, (GLenum)) \
   X(GLsync, FenceSync, (GLenum, GLbitfield)) \
   X(GLenum, ClientWaitSync, (GLsync, GLbitfield, GLuint64)) \
   X(void, DeleteSync, (GLsync)) \
   X(const GLubyte *, GetStringi, (GLenum, GLuint))

#define GL_DECLARE(result, name, arguments) static result (RHI_GLAPI *gl##name) arguments;
GL_FUNCS_BASE(GL_DECLARE)
GL_FUNCS_FIXED(GL_DECLARE)
GL_FUNCS_PROGRAM(GL_DECLARE)
GL_FUNCS_MIX(GL_DECLARE)
GL_FUNCS_ARB(GL_DECLARE)
GL_FUNCS_MAP(GL_DECLARE)
static void (RHI_GLAPI *glBindFramebuffer)(GLenum, GLuint);

enum
{
   GL_TIER_NONE = 0,
   GL_TIER_FIXED,
   GL_TIER_ARB,
   GL_TIER_GLSL,
   GL_TIER_MIX
};

static struct retro_hw_render_callback gl_hw;
static retro_log_printf_t gl_log;
static unsigned gl_tier;
static bool gl_es;

static GLuint gl_picture;        /* the software renderer's pixels */
static GLuint gl_layers;         /* rhi_frame_t.layer */
static GLuint gl_lines;          /* rhi_frame_t.lines */
static GLuint gl_blit_program;
static GLuint gl_mix_program;
static GLuint gl_vao;
static GLuint gl_vbo;            /* the glsl tier's triangle */
static GLuint gl_arb_program;    /* the arb tier's */
static bool gl_can_map;          /* the context has a buffer that stays mapped */
static GLuint gl_frame_buffer;   /* the lent frame, where it is one */
static GLsync gl_frame_fence;    /* the GPU has read it */
static GLint gl_blit_crop;
static GLint gl_mix_crop;

/* The frame that is lent: the context's own memory, which present() sends */
static rhi_frame_t gl_frame;
static void *gl_frame_memory;

/* The glsl tier's program. Its languages have no integers and no
 * gl_VertexID: the triangle is a buffer, and a texel is found by its
 * centre. crop is the picture's first pixel, and in z and w what mix.frag has
 * there. */
static const char gl_glsl_vertex[] =
   "attribute vec2 corner;\n"
   "void main() {\n"
   "   gl_Position = vec4(corner, 0.0, 1.0);\n"
   "}\n";

static const char gl_glsl_fragment[] =
   "uniform sampler2D picture;\n"
   "uniform vec4 crop;\n"
   "void main() {\n"
   "   vec2 target = floor(gl_FragCoord.xy);\n"
   "   vec2 texel = vec2(crop.x + target.x, crop.y + crop.w + crop.z * target.y);\n"
   "   gl_FragColor = vec4(texture2D(picture, (texel + 0.5) / vec2(704.0, 576.0)).bgr, 1.0);\n"
   "}\n";

/* The arb tier's: the bytes of a pixel as they are in memory, in order */
static const char gl_arb_fragment[] =
   "!!ARBfp1.0\n"
   "TEMP pixel;\n"
   "TEX pixel, fragment.texcoord[0], texture[0], 2D;\n"
   "MOV result.color, pixel.zyxw;\n"
   "END\n";

/* name is one of the words of list */
static bool gl_has_word(const char *list, const char *name)
{
   const size_t length = strlen(name);

   while (list && *list)
   {
      const char *end = strchr(list, ' ');
      const size_t word = end ? (size_t)(end - list) : strlen(list);

      if (word == length && !strncmp(list, name, length))
         return true;
      list = end ? end + 1 : NULL;
   }
   return false;
}

static bool gl_load(void)
{
   bool base = true, fixed = true, program = true, mix = true, arb = true, map = true;

#define GL_LOAD(result, name, arguments) \
   gl##name = (result (RHI_GLAPI *) arguments)gl_hw.get_proc_address("gl" #name); \
   if (!gl##name) \
      GL_LOAD_MISSING = false;

#define GL_LOAD_MISSING base
   GL_FUNCS_BASE(GL_LOAD)
#undef GL_LOAD_MISSING
#define GL_LOAD_MISSING fixed
   GL_FUNCS_FIXED(GL_LOAD)
#undef GL_LOAD_MISSING
#define GL_LOAD_MISSING program
   GL_FUNCS_PROGRAM(GL_LOAD)
#undef GL_LOAD_MISSING
#define GL_LOAD_MISSING mix
   GL_FUNCS_MIX(GL_LOAD)
#undef GL_LOAD_MISSING
#define GL_LOAD_MISSING arb
   GL_FUNCS_ARB(GL_LOAD)
#undef GL_LOAD_MISSING
#define GL_LOAD_MISSING map
   GL_FUNCS_MAP(GL_LOAD)
#undef GL_LOAD_MISSING
#undef GL_LOAD

   glBindFramebuffer = (void (RHI_GLAPI *)(GLenum, GLuint))gl_hw.get_proc_address("glBindFramebuffer");

   if (!base)
      return false;

   /* What the context's version allows, as far as its functions are there */
   {
      const char *version = (const char*)glGetString(GL_VERSION);
      unsigned major = 0, minor = 0;

      gl_es = false;
      if (version && !strncmp(version, "OpenGL ES", 9))
      {
         gl_es = true;
         /* "OpenGL ES 3.0", "OpenGL ES-CM 1.1" */
         while (*version && (*version < '0' || *version > '9'))
            version++;
      }
      if (version)
      {
         while (*version >= '0' && *version <= '9')
            major = major * 10 + (unsigned)(*version++ - '0');
         if (*version == '.')
            version++;
         while (*version >= '0' && *version <= '9')
            minor = minor * 10 + (unsigned)(*version++ - '0');
      }

      gl_tier = GL_TIER_NONE;
      if (program && mix && (gl_es ? (major >= 3) : (major > 3 || (major == 3 && minor >= 3))))
         gl_tier = GL_TIER_MIX;
      else if (program && major >= 2)
         gl_tier = GL_TIER_GLSL;
      else if (fixed && arb && !gl_es && gl_has_word((const char*)glGetString(GL_EXTENSIONS), "GL_ARB_fragment_program"))
         gl_tier = GL_TIER_ARB;
      else if (fixed && !gl_es)
         gl_tier = GL_TIER_FIXED;

      gl_can_map = false;
      if (gl_tier == GL_TIER_MIX && !gl_es && map)
      {
         gl_can_map = (major > 4 || (major == 4 && minor >= 4));
         if (!gl_can_map)
         {
            GLint count = 0, i;

            glGetIntegerv(GL_NUM_EXTENSIONS, &count);
            for (i = 0; i < count && !gl_can_map; i++)
            {
               const char *name = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i);

               gl_can_map = name && !strcmp(name, "GL_ARB_buffer_storage");
            }
         }
      }

      if (gl_log)
         gl_log(RETRO_LOG_INFO, "[RHI] OpenGL%s %u.%u: %s.\n", gl_es ? " ES" : "", major, minor,
               (gl_tier == GL_TIER_MIX) ? (gl_can_map ? "frames are mixed, from a mapped buffer" : "frames are mixed")
               : (gl_tier == GL_TIER_NONE) ? "cannot be drawn with"
               : (gl_tier == GL_TIER_GLSL) ? "shows the software renderer's frames with a program"
               : (gl_tier == GL_TIER_ARB) ? "shows the software renderer's frames with an assembly program"
               : "shows the software renderer's frames");
   }

   return gl_tier != GL_TIER_NONE;
}

/* A program of two stages, each of a prefix and a text. Zero if it does not
 * build. */
static GLuint gl_program(const char *vertex_prefix, const char *vertex, const char *fragment_prefix, const char *fragment)
{
   const GLuint program = glCreateProgram();
   GLint ok = 0;
   unsigned i;

   for (i = 0; i < 2; i++)
   {
      const GLchar *text[2];
      const GLuint shader = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);

      text[0] = i ? fragment_prefix : vertex_prefix;
      text[1] = i ? fragment : vertex;
      glShaderSource(shader, 2, text, NULL);
      glCompileShader(shader);
      glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
      if (!ok && gl_log)
      {
         char message[512];

         message[0] = '\0';
         glGetShaderInfoLog(shader, sizeof(message), NULL, message);
         gl_log(RETRO_LOG_ERROR, "[RHI] OpenGL: a %s shader does not compile: %s\n", i ? "fragment" : "vertex", message);
      }
      glAttachShader(program, shader);
      glDeleteShader(shader);
      if (!ok)
      {
         glDeleteProgram(program);
         return 0;
      }
   }

   glBindAttribLocation(program, 0, "corner");
   glLinkProgram(program);
   glGetProgramiv(program, GL_LINK_STATUS, &ok);
   if (!ok)
   {
      if (gl_log)
      {
         char message[512];

         message[0] = '\0';
         glGetProgramInfoLog(program, sizeof(message), NULL, message);
         gl_log(RETRO_LOG_ERROR, "[RHI] OpenGL: a program does not link: %s\n", message);
      }
      glDeleteProgram(program);
      return 0;
   }
   return program;
}

static GLuint gl_texture(GLenum target)
{
   GLuint texture = 0;

   glGenTextures(1, &texture);
   glBindTexture(target, texture);
   glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   glTexParameteri(target, GL_TEXTURE_WRAP_S, (gl_tier <= GL_TIER_ARB) ? GL_CLAMP : GL_CLAMP_TO_EDGE);
   glTexParameteri(target, GL_TEXTURE_WRAP_T, (gl_tier <= GL_TIER_ARB) ? GL_CLAMP : GL_CLAMP_TO_EDGE);
   if (gl_tier == GL_TIER_MIX)
      glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, 0);
   return texture;
}

static void gl_destroy(void)
{
   if (gl_tier != GL_TIER_NONE)
   {
      if (gl_picture)
         glDeleteTextures(1, &gl_picture);
      if (gl_layers)
         glDeleteTextures(1, &gl_layers);
      if (gl_lines)
         glDeleteTextures(1, &gl_lines);
      if (gl_blit_program)
         glDeleteProgram(gl_blit_program);
      if (gl_mix_program)
         glDeleteProgram(gl_mix_program);
      if (gl_vao)
         glDeleteVertexArrays(1, &gl_vao);
      if (gl_vbo)
         glDeleteBuffers(1, &gl_vbo);
      if (gl_arb_program)
         glDeleteProgramsARB(1, &gl_arb_program);
      if (gl_frame_fence)
         glDeleteSync(gl_frame_fence);
      if (gl_frame_buffer)
      {
         glBindBuffer(GL_PIXEL_UNPACK_BUFFER, gl_frame_buffer);
         glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
         glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
         glDeleteBuffers(1, &gl_frame_buffer);
      }
   }
   gl_picture = gl_layers = gl_lines = gl_blit_program = gl_mix_program = gl_vao = gl_vbo = 0;
   gl_arb_program = gl_frame_buffer = 0;
   gl_frame_fence = NULL;
   gl_tier = GL_TIER_NONE;

   free(gl_frame_memory);
   gl_frame_memory = NULL;
   memset(&gl_frame, 0, sizeof(gl_frame));
}

static bool gl_reset(retro_environment_t env, retro_log_printf_t log)
{
   (void)env;
   gl_log = log;

   gl_destroy();
   if (!gl_hw.get_proc_address || !gl_load())
      return false;

   glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

   gl_picture = gl_texture(GL_TEXTURE_2D);
   glTexImage2D(GL_TEXTURE_2D, 0, (gl_tier == GL_TIER_GLSL && gl_es) ? GL_RGBA : GL_RGBA8, RHI_FRAME_W, RHI_FRAME_H, 0,
         GL_RGBA, GL_UNSIGNED_BYTE, NULL);

   if (gl_tier == GL_TIER_MIX)
   {
      const size_t layer_size = (size_t)RHI_FRAME_W * RHI_FRAME_H * sizeof(uint64_t);
      const size_t lines_size = (size_t)RHI_FRAME_H * RHI_LINE_WORDS * sizeof(uint32_t);
      uint8_t *memory = NULL;
      unsigned i;

      gl_blit_program = gl_program("", gl_es ? rhi_glsles300_quad_vert : rhi_glsl330_quad_vert,
            "", gl_es ? rhi_glsles300_blit_frag : rhi_glsl330_blit_frag);
      gl_mix_program = gl_program("", gl_es ? rhi_glsles300_quad_vert : rhi_glsl330_quad_vert,
            "", gl_es ? rhi_glsles300_mix_frag : rhi_glsl330_mix_frag);

      if (gl_can_map)
      {
         const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;

         glGenBuffers(1, &gl_frame_buffer);
         glBindBuffer(GL_PIXEL_UNPACK_BUFFER, gl_frame_buffer);
         glBufferStorage(GL_PIXEL_UNPACK_BUFFER, (GLsizeiptr)(layer_size * RHI_LAYERS + lines_size), NULL, flags);
         memory = (uint8_t*)glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, (GLsizeiptr)(layer_size * RHI_LAYERS + lines_size), flags);
         glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
         if (!memory)
         {
            glDeleteBuffers(1, &gl_frame_buffer);
            gl_frame_buffer = 0;
         }
      }
      if (!memory)
         memory = (uint8_t*)(gl_frame_memory = malloc(layer_size * RHI_LAYERS + lines_size));

      if (gl_blit_program && gl_mix_program && memory)
      {
         /* A row of a frame before the first has no line */
         memset(memory, 0, layer_size * RHI_LAYERS + lines_size);
         for (i = 0; i < RHI_LAYERS; i++)
            gl_frame.layer[i] = (uint64_t*)(memory + layer_size * i);
         gl_frame.lines = (uint32_t*)(memory + layer_size * RHI_LAYERS);

         glGenVertexArrays(1, &gl_vao);

         gl_layers = gl_texture(GL_TEXTURE_2D_ARRAY);
         glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RG32UI, RHI_FRAME_W, RHI_FRAME_H, RHI_LAYERS, 0, GL_RG_INTEGER, GL_UNSIGNED_INT, NULL);
         gl_lines = gl_texture(GL_TEXTURE_2D);
         glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32UI, RHI_LINE_WORDS / 4, RHI_FRAME_H, 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, NULL);

         glUseProgram(gl_mix_program);
         glUniform1i(glGetUniformLocation(gl_mix_program, "layers"), 0);
         glUniform1i(glGetUniformLocation(gl_mix_program, "lines"), 1);
         gl_mix_crop = glGetUniformLocation(gl_mix_program, "push.crop");
         glUseProgram(gl_blit_program);
         glUniform1i(glGetUniformLocation(gl_blit_program, "picture"), 0);
         gl_blit_crop = glGetUniformLocation(gl_blit_program, "push.crop");
         glUseProgram(0);
      }
      else
      {
         /* Without them the context still has the tier below */
         if (gl_blit_program)
            glDeleteProgram(gl_blit_program);
         if (gl_mix_program)
            glDeleteProgram(gl_mix_program);
         gl_blit_program = gl_mix_program = 0;
         if (gl_frame_buffer)
         {
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, gl_frame_buffer);
            glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            glDeleteBuffers(1, &gl_frame_buffer);
            gl_frame_buffer = 0;
         }
         free(gl_frame_memory);
         gl_frame_memory = NULL;
         memset(&gl_frame, 0, sizeof(gl_frame));
         gl_tier = GL_TIER_GLSL;
      }
   }

   if (gl_tier == GL_TIER_GLSL)
   {
      static const GLfloat corners[6] = { -1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f };

      gl_blit_program = gl_program(gl_es ? "" : "#version 110\n", gl_glsl_vertex,
            gl_es ? "precision highp float;\n" : "#version 110\n", gl_glsl_fragment);
      if (gl_blit_program)
      {
         glGenBuffers(1, &gl_vbo);
         glBindBuffer(GL_ARRAY_BUFFER, gl_vbo);
         glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
         glBindBuffer(GL_ARRAY_BUFFER, 0);

         glUseProgram(gl_blit_program);
         glUniform1i(glGetUniformLocation(gl_blit_program, "picture"), 0);
         gl_blit_crop = glGetUniformLocation(gl_blit_program, "crop");
         glUseProgram(0);
      }
      else if (!gl_es && glBegin)
         gl_tier = GL_TIER_FIXED;
      else
      {
         gl_destroy();
         return false;
      }
   }

   if (gl_tier == GL_TIER_ARB)
   {
      GLint error = -1;

      glGenProgramsARB(1, &gl_arb_program);
      glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, gl_arb_program);
      glProgramStringARB(GL_FRAGMENT_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB, (GLsizei)(sizeof(gl_arb_fragment) - 1), gl_arb_fragment);
      glGetIntegerv(GL_PROGRAM_ERROR_POSITION_ARB, &error);
      glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, 0);
      if (error != -1)
      {
         glDeleteProgramsARB(1, &gl_arb_program);
         gl_arb_program = 0;
         gl_tier        = GL_TIER_FIXED;
      }
   }

   glBindTexture(GL_TEXTURE_2D, 0);
   return true;
}

static unsigned gl_caps(void)
{
   return (gl_tier == GL_TIER_MIX) ? RHI_CAP_MIX : 0;
}

static const rhi_frame_t *gl_frame_begin(void)
{
   if (gl_tier != GL_TIER_MIX)
      return NULL;
   if (gl_frame_fence)
   {
      /* The GPU copies from the buffer the render thread is about to write */
      const GLenum result = glClientWaitSync(gl_frame_fence, GL_SYNC_FLUSH_COMMANDS_BIT, GL_FENCE_TIMEOUT_NS);

      if (result != GL_ALREADY_SIGNALED && result != GL_CONDITION_SATISFIED)
         return NULL;
      glDeleteSync(gl_frame_fence);
      gl_frame_fence = NULL;
   }
   return &gl_frame;
}

/* With the frame's buffer bound, a texture is sent what is that far into it */
#define GL_FRAME_DATA(data) (gl_frame_buffer \
      ? (const void*)(size_t)((const uint8_t*)(data) - (const uint8_t*)gl_frame.layer[0]) \
      : (const void*)(data))

/* Sends what the rows to show read of the lent frame */
static void gl_upload_frame(unsigned y, unsigned h)
{
   const uint32_t *line = gl_frame.lines + (y * RHI_LINE_WORDS);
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

   if (gl_frame_buffer)
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, gl_frame_buffer);
   glActiveTexture(GL_TEXTURE0 + 1);
   glBindTexture(GL_TEXTURE_2D, gl_lines);
   glTexSubImage2D(GL_TEXTURE_2D, 0, 0, (GLint)y, RHI_LINE_WORDS / 4, (GLsizei)h, GL_RGBA_INTEGER, GL_UNSIGNED_INT,
         GL_FRAME_DATA(gl_frame.lines + (y * RHI_LINE_WORDS)));

   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D_ARRAY, gl_layers);
   if (width)
   {
      glPixelStorei(GL_UNPACK_ROW_LENGTH, RHI_FRAME_W);
      for (layer = 0; layer < RHI_LAYERS; layer++)
      {
         if ((layers >> layer) & 1)
            glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, (GLint)first, (GLint)layer, (GLsizei)width, (GLsizei)(last + 1 - first), 1,
                  GL_RG_INTEGER, GL_UNSIGNED_INT, GL_FRAME_DATA(gl_frame.layer[layer] + ((size_t)first * RHI_FRAME_W)));
      }
      glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
   }
   if (gl_frame_buffer)
   {
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
      if (gl_frame_fence)
         glDeleteSync(gl_frame_fence);
      gl_frame_fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
   }
}

static void gl_present(const rhi_present_t *present)
{
   const unsigned x = RHI_X(present->origin), y = RHI_Y(present->origin);
   const unsigned w = RHI_X(present->size), h = RHI_Y(present->size);

   if (gl_tier == GL_TIER_NONE)
      return;

   if (glBindFramebuffer)
      glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)gl_hw.get_current_framebuffer());
   glViewport(0, 0, (GLsizei)w, (GLsizei)h);
   glDisable(GL_DEPTH_TEST);
   glDisable(GL_STENCIL_TEST);
   glDisable(GL_BLEND);
   glDisable(GL_CULL_FACE);
   glDisable(GL_SCISSOR_TEST);
   glDisable(GL_DITHER);
   if (gl_tier == GL_TIER_MIX && !gl_es)
      glDisable(GL_FRAMEBUFFER_SRGB);
   glColorMask(1, 1, 1, 1);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
   if (gl_tier == GL_TIER_MIX)
   {
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
      glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
      glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
      glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
   }

   if (present->pixels)
   {
      if (gl_tier > GL_TIER_ARB)
         glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, gl_picture);
      /* Whole rows: the tiers below the mix have no row length to skip with. A
       * program, an assembly one too, takes the bytes as they are and puts
       * them in order. */
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, (GLint)y, RHI_FRAME_W, (GLsizei)h, (gl_tier == GL_TIER_FIXED) ? GL_BGRA : GL_RGBA,
            GL_UNSIGNED_BYTE, present->pixels + ((size_t)y * RHI_FRAME_W));
   }
   else if (gl_tier == GL_TIER_MIX)
      gl_upload_frame(y, h);
   else
      return;

   /* The target's first row is the bottom one */
   if (gl_tier == GL_TIER_MIX)
   {
      glUseProgram(present->pixels ? gl_blit_program : gl_mix_program);
      glUniform4i(present->pixels ? gl_blit_crop : gl_mix_crop, (GLint)x, (GLint)y, -1, (GLint)h - 1);
      glBindVertexArray(gl_vao);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      glBindVertexArray(0);
      glUseProgram(0);
      glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
      glActiveTexture(GL_TEXTURE0 + 1);
      glBindTexture(GL_TEXTURE_2D, 0);
      glActiveTexture(GL_TEXTURE0);
   }
   else if (gl_tier == GL_TIER_GLSL)
   {
      glUseProgram(gl_blit_program);
      glUniform4f(gl_blit_crop, (GLfloat)x, (GLfloat)y, -1.0f, (GLfloat)h - 1.0f);
      glBindBuffer(GL_ARRAY_BUFFER, gl_vbo);
      glEnableVertexAttribArray(0);
      glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, NULL);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      glDisableVertexAttribArray(0);
      glBindBuffer(GL_ARRAY_BUFFER, 0);
      glUseProgram(0);
   }
   else
   {
      const GLfloat u0 = (GLfloat)x / RHI_FRAME_W, u1 = (GLfloat)(x + w) / RHI_FRAME_W;
      const GLfloat v0 = (GLfloat)y / RHI_FRAME_H, v1 = (GLfloat)(y + h) / RHI_FRAME_H;

      glDisable(GL_ALPHA_TEST);
      glDisable(GL_LIGHTING);
      glDisable(GL_FOG);
      glMatrixMode(GL_TEXTURE);
      glLoadIdentity();
      glMatrixMode(GL_PROJECTION);
      glLoadIdentity();
      glMatrixMode(GL_MODELVIEW);
      glLoadIdentity();
      if (gl_tier == GL_TIER_ARB)
      {
         glEnable(GL_FRAGMENT_PROGRAM_ARB);
         glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, gl_arb_program);
      }
      else
      {
         glEnable(GL_TEXTURE_2D);
         glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
      }
      glBegin(GL_QUADS);
      glTexCoord2f(u0, v1); glVertex2f(-1.0f, -1.0f);
      glTexCoord2f(u1, v1); glVertex2f(1.0f, -1.0f);
      glTexCoord2f(u1, v0); glVertex2f(1.0f, 1.0f);
      glTexCoord2f(u0, v0); glVertex2f(-1.0f, 1.0f);
      glEnd();
      if (gl_tier == GL_TIER_ARB)
      {
         glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, 0);
         glDisable(GL_FRAGMENT_PROGRAM_ARB);
      }
      else
         glDisable(GL_TEXTURE_2D);
   }

   glBindTexture(GL_TEXTURE_2D, 0);
}

static bool gl_setup(retro_environment_t env, retro_hw_context_reset_t reset, retro_hw_context_reset_t destroy)
{
   /* The kinds of context, from the one that mixes down */
   static const struct
   {
      enum retro_hw_context_type type;
      unsigned major, minor;
   } kinds[] =
   {
#ifdef HAVE_OPENGLES
      { RETRO_HW_CONTEXT_OPENGLES3, 3, 0 },
      { RETRO_HW_CONTEXT_OPENGLES2, 2, 0 },
#else
      { RETRO_HW_CONTEXT_OPENGL_CORE, 3, 3 },
      { RETRO_HW_CONTEXT_OPENGL, 0, 0 },
      { RETRO_HW_CONTEXT_OPENGLES3, 3, 0 },
      { RETRO_HW_CONTEXT_OPENGLES2, 2, 0 },
#endif
   };
   unsigned i;

   for (i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++)
   {
      memset(&gl_hw, 0, sizeof(gl_hw));
      gl_hw.context_type       = kinds[i].type;
      gl_hw.version_major      = kinds[i].major;
      gl_hw.version_minor      = kinds[i].minor;
      gl_hw.context_reset      = reset;
      gl_hw.context_destroy    = destroy;
      gl_hw.bottom_left_origin = true;
      if (env(RETRO_ENVIRONMENT_SET_HW_RENDER, &gl_hw))
         return true;
   }
   memset(&gl_hw, 0, sizeof(gl_hw));
   return false;
}

const rhi_backend_t rhi_backend_gl =
{
   "opengl",
   RETRO_HW_CONTEXT_OPENGL,
   gl_setup,
   gl_reset,
   gl_destroy,
   gl_caps,
   gl_frame_begin,
   gl_present
};
