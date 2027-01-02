/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* rhi.h - the hardware renderers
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
** What the core draws through when the "Renderer" option is not Software.
**
** VDP2 still draws each scanline's layers into its line buffers, on the
** render thread. Where the software renderer then mixes them into a row of
** pixels, a hardware renderer is given the layers' dots as they are, in a
** frame the backend lends (rhi_frame_t), and mixes them in a shader with the
** same integers: the picture is the software renderer's, bit for bit. That is
** a mixed frame.
**
** A frame the shader has no form of yet (an interlaced one, one with the
** horizontal blend or with the improved mesh) is mixed in software as ever,
** and the backend shows those pixels. A backend whose context has no
** integers in its shaders shows every frame that way.
**
** The order of a frame, all on the thread that calls retro_run:
** frame_begin, the emulation of the frame (the render thread fills the
** lent frame, and is done before the emulation returns), present, and then
** the frontend's retro_video_refresh_t with RETRO_HW_FRAME_BUFFER_VALID.
** A context has one renderer: backends keep their state in statics.
*/

#ifndef SS_RHI_H
#define SS_RHI_H

#include <stddef.h>
#include <stdint.h>
#include <boolean.h>
#include <libretro.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The picture: as many pixels as the software renderer's surface has */
#define RHI_FRAME_W 704
#define RHI_FRAME_H 576

/* A pixel or a size of our own: x (or width) low, y (or height) high */
#define RHI_PACK(x, y) (((uint32_t)(x) & 0xFFFFu) | ((uint32_t)(y) << 16))
#define RHI_X(p)       ((unsigned)((p) & 0xFFFFu))
#define RHI_Y(p)       ((unsigned)((p) >> 16))

/* The layers of a frame, in the order of their priority among dots of one
 * priority number. A dot is the 64 bits VDP2's line buffers have for it. */
enum
{
   RHI_LAYER_NBG3 = 0,
   RHI_LAYER_NBG2,
   RHI_LAYER_NBG1,
   RHI_LAYER_NBG0,         /* or RBG1 */
   RHI_LAYER_RBG0,
   RHI_LAYER_SPRITE,
   RHI_LAYER_LINE_COLOUR,  /* the line colour screen's colour at each dot, in the high word */
   RHI_LAYERS
};

/* The words of a row's line (rhi_frame_t.lines) */
enum
{
   RHI_LINE_SPAN = 0,      /* RHI_PACK(first mixed pixel, how many) */
   RHI_LINE_BORDER_SPAN,   /* RHI_PACK(first pixel, one past the last) of what the border colour fills around them */
   RHI_LINE_FLAGS,
   RHI_LINE_ROW,           /* the row that has the layers' dots: another one for a row that repeats it */
   RHI_LINE_BACK_LO,       /* the back screen's dot */
   RHI_LINE_BACK_HI,
   RHI_LINE_LC,            /* the low word of the line colour screen's dots */
   RHI_LINE_BORDER,        /* red in the low byte, then green and blue */
   RHI_LINE_OFFS,          /* the two colour offsets: red, green << 8, blue << 16 of A, then of B */
   RHI_LINE_WORDS = 16
};

/* RHI_LINE_FLAGS: MixIt's special mode in the low three bits, then */
#define RHI_FLAG_CCRTMD      (1u << 3)
#define RHI_FLAG_CCMD        (1u << 4)
#define RHI_FLAG_DUALEN      (1u << 5)   /* RBG0 and RBG1 are on: no NBG1 to NBG3 */
#define RHI_FLAG_BLUR_SHIFT  6           /* the layer the gradation blurs, three bits */
#define RHI_FLAG_BLUR_STEP2  (1u << 9)   /* its dots are two pixels apart */
#define RHI_FLAG_VALID       (1u << 10)  /* the row has a line: black otherwise */
#define RHI_FLAG_LAYER_SHIFT 16          /* one bit for each layer whose dots the row has */

/* A frame's memory, lent by the backend for the render thread to write.
 * Written and never read: it can be memory the GPU reads from. */
typedef struct rhi_frame
{
   uint64_t *layer[RHI_LAYERS]; /* RHI_FRAME_W dots a row, a row's dots from its first mixed pixel on */
   uint32_t *lines;             /* RHI_LINE_WORDS words a row */
} rhi_frame_t;

typedef struct rhi_present
{
   /* The software renderer's picture, XRGB8888 in rows of RHI_FRAME_W
    * pixels, or NULL for a mixed frame */
   const uint32_t *pixels;
   uint32_t origin;             /* RHI_PACK: the first pixel shown */
   uint32_t size;               /* RHI_PACK: how many pixels and rows */
} rhi_present_t;

#define RHI_CAP_MIX (1u << 0)   /* mixes frames: frame_begin can lend one */

typedef struct rhi_backend
{
   const char *name;            /* the core option's value */
   enum retro_hw_context_type context_type;   /* what the frontend prefers, for "auto" */

   /* Asks the frontend for the context (SET_HW_RENDER). False if it has
    * none of the kinds the backend draws with. */
   bool (*setup)(retro_environment_t env, retro_hw_context_reset_t reset, retro_hw_context_reset_t destroy);

   /* The frontend's context came. False if it cannot be drawn with. */
   bool (*reset)(retro_environment_t env, retro_log_printf_t log);

   /* ...and is about to go */
   void (*destroy)(void);

   /* What the context can do: RHI_CAP_. Only after reset. */
   unsigned (*caps)(void);

   /* The frame to fill, or NULL if this one cannot be mixed */
   const rhi_frame_t *(*frame_begin)(void);

   /* Draws the picture into the frontend's target */
   void (*present)(const rhi_present_t *present);
} rhi_backend_t;

#ifdef RHI_OPENGL
extern const rhi_backend_t rhi_backend_gl;
#endif
#ifdef RHI_VULKAN
extern const rhi_backend_t rhi_backend_vulkan;
#endif
#ifdef RHI_METAL
extern const rhi_backend_t rhi_backend_metal;
#endif
#ifdef RHI_D3D9
extern const rhi_backend_t rhi_backend_d3d9;
#endif
#ifdef RHI_D3D11
extern const rhi_backend_t rhi_backend_d3d11;
#endif
#ifdef RHI_D3D12
extern const rhi_backend_t rhi_backend_d3d12;
#endif

/* The renderer a core option's value names: a backend, or NULL for the
 * software renderer. "auto" is the backend of the frontend's video driver,
 * and the software renderer where the build has none for it. */
const rhi_backend_t *rhi_select(const char *option, retro_environment_t env, retro_log_printf_t log);

#ifdef __cplusplus
}
#endif

#endif
