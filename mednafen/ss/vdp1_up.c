/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* vdp1_up.c - VDP1 drawing at twice the resolution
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
** Draws every VDP1 command a second time, at 2x, into the framebuffers in
** VDP1_UpFB. They are for display only. Emulation does not read them or count
** time for them, and save states leave them out.
**
** A quad is drawn in step with the native one, because a game can swap the
** framebuffers or change the texture while the quad is half drawn. Lines and
** polylines are drawn whole when VDP1 starts on them.
**
** The method is VDP1's own. A quad is a series of lines from one edge to the
** opposite edge, here at twice the coordinates. A native dot becomes a block of
** 2x2 dots. A quad covers the whole block of each corner, so an unscaled sprite
** is exactly doubled and quads that share an edge still meet.
**
** An 8 bpp framebuffer already has 1024 dots across, so it is drawn at twice the
** height only. A native word holds two dots and becomes a block of 2x2 words.
** The two words side by side in a block hold the same two dots.
**
** A double-density command already has a coordinate for each row at 2x, so it is
** drawn at twice the width only. The native framebuffer keeps one field's rows.
** The 2x one keeps both, so a picture shown for two fields has all its lines.
**
** Rotated framebuffers are not drawn here, and neither are 8 bpp ones in double
** density, which already have every dot of the 2x picture. A command for one of
** these marks the 2x framebuffer stale, and the native one is shown instead.
*/

#include "vdp1_common.h"
#include "../math_ops.h"

/* Limit on the dots drawn at 2x in a frame, several times what VDP1 has time
 * for. Only quads much larger than the screen reach it. */
enum { UP_BUDGET = 8 << 20 };

bool VDP1_UpEnabled = false;
bool VDP1_UpStale[2];
uint16_t VDP1_UpFB[2][VDP1_UP_W * VDP1_UP_H];

static unsigned Which;		/* Index of the framebuffer being drawn */
static bool CanSync;		/* It can be rebuilt from the native one if it is stale */
static unsigned ShiftX;		/* Log2 of the horizontal scale: 1, or 0 in 8 bpp */
static unsigned ShiftY;		/* Log2 of the vertical scale: 1, or 0 in double density */
static int32_t Budget;

static struct
{
 int32_t x0, y0, x1, y1;	/* Clip area, bounds included */
 int32_t ux0, uy0, ux1, uy1;	/* User clip area, not drawn in if outside is set */
 bool outside;
 bool mesh;
} Clip;

static uint32_t (MDFN_FASTCALL *TexFn)(uint32_t);

typedef struct
{
 int32_t d_error, d_error_inc, d_error_adj, d_error_cmp;
 int32_t x, x_inc, x_error, x_error_inc, x_error_cmp;
 int32_t y, y_inc, y_error, y_error_inc, y_error_cmp;
 int32_t error_adj;
 GourauderTheTerrible g;
} up_edge;

typedef void (*up_line_fn)(const line_vertex*, const line_vertex*, const uint16_t);

/* The quad that VDP1_Up_Advance() is drawing. */
static struct
{
 bool active;
 bool gouraud;
 bool textured;
 uint16_t mode;
 uint32_t tex_base;
 int32_t lines, done, native_lines;
 bool flat_x, flat_y;		/* The quad is one native dot wide, or one high */
 int32_t row_lo, row_hi;	/* Range of texture rows that the native quad shows */
 up_line_fn fn;
 line_vertex l0, l1;
 up_edge e0, e1;
 VileTex row;
} Quad;

/* Rebuilds a 2x framebuffer from the native one. SetupCommand() does it for
 * the first command that is drawn at 2x, so a framebuffer that gets none is
 * not written to. */
void VDP1_Up_Sync(const unsigned which)
{
 uint32_t i;

 for(i = 0; i < 0x20000; i++)
  VDP1_Up_Poke(which, i, VDP1_FB[which][i]);

 VDP1_UpStale[which] = false;
}

/* sync: the native framebuffer has nothing that a command is still drawing. */
void VDP1_Up_SetDraw(const unsigned which, const bool sync)
{
 Which = which;
 CanSync = sync;
 Quad.active = false;
}

void VDP1_Up_StartDrawing(void)
{
 Budget = UP_BUDGET;
 Quad.active = false;
}

/* Turning 2x on takes effect after the next VDP1_Up_SetDraw(), as VDP1 can be
 * within a command now. */
void VDP1_SetUpscale(const bool enabled)
{
 if(enabled && !VDP1_UpEnabled)
 {
  VDP1_UpStale[0] = true;
  VDP1_UpStale[1] = true;
  CanSync = false;
  Quad.active = false;
 }
 VDP1_UpEnabled = enabled;
}

/* DrawLineT's op is the command's color calculation bits (0 to 7) or one of
 * these. 8 bpp has no color calculation. */
enum { OP_MSB = 8, OP_8BPP = 9, OP_8BPP_MSB = 10 };

static INLINE unsigned CommandOp(const uint16_t mode)
{
 if(VDP1_TVMR & VDP1_TVMR_8BPP)
  return (mode & 0x8000) ? OP_8BPP_MSB : OP_8BPP;

 return (mode & 0x8000) ? OP_MSB : (mode & 0x7);
}

/* p points to the first of the two words that hold the dot. */
static MDFN_FORCE_INLINE void PlotDot8(uint16_t* const p, const int32_t x, const uint16_t pix, const int op)
{
 const unsigned shift = (x & 1) ? 0 : 8;
 uint16_t word = *p;

 if(op == OP_8BPP_MSB)
  word |= 0x8000 & (0xFF << shift);
 else
  word = (word & (0xFF00 >> shift)) | ((pix & 0xFF) << shift);

 p[0] = word;
 p[1] = word;
}

static MDFN_FORCE_INLINE void PlotDot(uint16_t* const p, uint16_t pix, const int op, const GourauderTheTerrible* g)
{
 const uint16_t bg = *p;

 if(op == OP_MSB)
  pix = bg | 0x8000;
 else if(op & 0x1)
 {
  if(op & 0x2)
  {
   if(op & 0x4)
    pix = Gourauder_Apply(g, pix);
   if(bg & 0x8000)
    pix = ((pix + bg) - ((pix ^ bg) & 0x8421)) >> 1;
  }
  else if(op & 0x4)
   pix = 0;
  else
   pix = (bg & 0x8000) ? (((bg & 0x7BDE) >> 1) | 0x8000) : bg;
 }
 else
 {
  if(op & 0x4)
   pix = Gourauder_Apply(g, pix);
  if(op & 0x2)
   pix = ((pix & 0x7BDE) >> 1) | (pix & 0x8000);
 }

 *p = pix;
}

static INLINE bool DotMasked(const int32_t x, const int32_t y)
{
 if(Clip.mesh && ((x ^ y) & 1))
  return true;

 return Clip.outside && x >= Clip.ux0 && x <= Clip.ux1 && y >= Clip.uy0 && y <= Clip.uy1;
}

/* Returns how many steps t has taken when the line reaches a dot. */
static INLINE int32_t TexSteps(const VileTex* t, const int32_t dot)
{
 const int32_t error = t->error + dot * t->error_inc;

 return (error < 0) ? 0 : (error / t->error_adj + 1);
}

/* The clip area can be larger than a framebuffer. A dot past the right or
 * the bottom edge goes to the other side, as in the native framebuffer. */
#define UP_ROW(y) (((y) & (VDP1_UP_H - 1)) * VDP1_UP_W)

/* Draws a dot if it is inside the clip area. A line that leaves the area does
 * not enter it again, so the macro then returns from DrawLineT. */
#define UP_PLOT(px, py)								\
 {										\
  const int32_t qx = (px);							\
  const int32_t qy = (py);							\
										\
  if((uint32_t)(qx - Clip.x0) > clip_w || (uint32_t)(qy - Clip.y0) > clip_h)	\
  {										\
   if(drawn)									\
    return;									\
  }										\
  else										\
  {										\
   drawn = true;								\
   if(!transparent && !(masked && DotMasked(qx, qy)))				\
   {										\
    if(op >= OP_8BPP)								\
     PlotDot8(&fb[UP_ROW(qy) + (qx & (VDP1_UP_W - 2))], qx, pix, op);		\
    else									\
     PlotDot(&fb[UP_ROW(qy) + (qx & (VDP1_UP_W - 1))], pix, op, &g);		\
   }										\
  }										\
 }

/* Floor of a / b, for b > 0. */
static INLINE int64_t FloorDiv(const int64_t a, const int64_t b)
{
 return (a >= 0) ? (a / b) : -((-a + b - 1) / b);
}

/* Moves g on by count steps. */
static void SkipGouraud(GourauderTheTerrible* g, const int32_t count)
{
 uint32_t delta = g->intinc * (uint32_t)count;
 unsigned cc;

 for(cc = 0; cc < 3; cc++)
 {
  const int64_t error = (int64_t)g->error[cc] - (int64_t)count * g->error_inc[cc];

  if(error < 0)
  {
   const int64_t steps = FloorDiv(-error + g->error_adj[cc] - 1, g->error_adj[cc]);

   delta += (uint32_t)g->ginc[cc] * (uint32_t)steps;
   g->error[cc] = (int32_t)(error + steps * g->error_adj[cc]);
  }
  else
   g->error[cc] = (int32_t)error;
 }
 g->g += delta;
}

/* VDP1_SetupDrawLine() and VDP1_DrawLine_impl() without the cycle count, the
 * suspension, and the hardware's register widths.
 *
 * Only the part of the line that can reach the clip area is walked. The dots
 * before it are skipped in one step, and so a line costs no more than the dots
 * it has near the screen and the texels it has before them. */
static MDFN_FORCE_INLINE void DrawLineT(line_vertex p0, line_vertex p1, const uint16_t mode, const int aa, const int textured, const int op)
{
 const bool gouraud = op < 8 && (op & 0x4);
 const bool masked = Clip.mesh || Clip.outside;
 const uint32_t clip_w = Clip.x1 - Clip.x0;
 const uint32_t clip_h = Clip.y1 - Clip.y0;
 uint16_t* const fb = VDP1_UpFB[Which];
 GourauderTheTerrible g;
 VileTex t;
 uint32_t texel = 0;
 uint16_t pix = VDP1_LineData.color;
 bool transparent = false;
 bool drawn = false;
 int32_t dx, dy, abs_dx, abs_dy, x_inc, y_inc, x, y;
 int32_t major_x, major_y, minor_x, minor_y, aa_x, aa_y;
 int32_t error, error_inc, error_adj, error_cmp;
 int32_t tex_step = 0, tex_first = 0, tex_last = 0x7FFFFFFF;
 int32_t n, i, first, last;

 if((p0.x < Clip.x0 && p1.x < Clip.x0) || (p0.x > Clip.x1 && p1.x > Clip.x1) ||
    (p0.y < Clip.y0 && p1.y < Clip.y0) || (p0.y > Clip.y1 && p1.y > Clip.y1))
  return;

 /* The end that the line starts from decides which end codes stop it. */
 if(!(mode & 0x800) && p0.y == p1.y && (p0.x > Clip.x1 || p0.x < Clip.x0))
 {
  const line_vertex tmp = p0;

  p0 = p1;
  p1 = tmp;
 }

 dx = p1.x - p0.x;
 dy = p1.y - p0.y;
 abs_dx = abs(dx);
 abs_dy = abs(dy);
 x_inc = (dx >= 0) ? 1 : -1;
 y_inc = (dy >= 0) ? 1 : -1;
 n = ((abs_dx > abs_dy) ? abs_dx : abs_dy) + 1;
 first = 0;
 last = n - 1;

 if(abs_dy > abs_dx)
 {
  major_x = 0;
  major_y = y_inc;
  minor_x = x_inc;
  minor_y = 0;
  aa_x = (y_inc < 0) ? ((x_inc < 0) ? -1 : 0) : ((x_inc < 0) ? 0 : 1);
  aa_y = -aa_x;
  error_inc = 2 * abs_dx;
  error_adj = 2 * abs_dy;
  error = -abs_dy - 1;
  error_cmp = (dy < 0 && !aa) ? -1 : 0;
 }
 else
 {
  major_x = x_inc;
  major_y = 0;
  minor_x = 0;
  minor_y = y_inc;
  aa_x = (x_inc < 0) ? ((y_inc < 0) ? 0 : 1) : ((y_inc < 0) ? -1 : 0);
  aa_y = aa_x;
  error_inc = 2 * abs_dy;
  error_adj = 2 * abs_dx;
  error = -abs_dx - 1;
  error_cmp = (dx < 0 && !aa) ? -1 : 0;
 }

 if(aa)
 {
  error++;
  error_cmp++;
 }

 error -= error_inc;

 /* The first and the last dot that can be in the clip area, or next to it
  * for the dot that an anti-aliased line adds at a step. */
 if(n > 1)
 {
  const bool y_major = (abs_dy > abs_dx);
  const int32_t major = y_major ? p0.y : p0.x;
  const int32_t minor = y_major ? p0.x : p0.y;
  const int32_t major_lo = (y_major ? Clip.y0 : Clip.x0) - 2;
  const int32_t major_hi = (y_major ? Clip.y1 : Clip.x1) + 2;
  const int32_t minor_lo = (y_major ? Clip.x0 : Clip.y0) - 2;
  const int32_t minor_hi = (y_major ? Clip.x1 : Clip.y1) + 2;
  const bool major_up = ((y_major ? dy : dx) >= 0);
  const bool minor_up = ((y_major ? dx : dy) >= 0);
  /* How many steps it takes to come in, and how many to go out again. */
  const int32_t major_in = major_up ? (major_lo - major) : (major - major_hi);
  const int32_t major_out = major_up ? (major_hi - major) : (major - major_lo);
  const int32_t minor_in = minor_up ? (minor_lo - minor) : (minor - minor_hi);
  const int32_t minor_out = minor_up ? (minor_hi - minor) : (minor - minor_lo);

  if(major_in > first)
   first = major_in;
  if(major_out < last)
   last = major_out;

  /* After j dots the line has taken FloorDiv(error + j * error_inc - error_cmp,
   * error_adj) + 1 steps sideways. */
  if(minor_out < 0)
   return;

  if(error_inc)
  {
   const int64_t base = (int64_t)error_cmp - error;

   if(minor_in > 0)
   {
    const int64_t j = FloorDiv((int64_t)(minor_in - 1) * error_adj + base, error_inc) - 1;

    if(j > first)
     first = (int32_t)j;
   }

   {
    const int64_t j = FloorDiv((int64_t)minor_out * error_adj + base, error_inc) + 1;

    if(j < last)
     last = (int32_t)j;
   }
  }
  else if(minor_in > 0)
   return;

  if(first > last)
   return;
 }

 Budget -= last - first + 1;

 if(gouraud)
  Gourauder_Setup(&g, n, p0.g, p1.g);

 if(textured)
 {
  const int32_t abs_dt = abs(p1.t - p0.t);
  const int32_t native_dx = abs_dx >> ShiftX;
  const int32_t native_dy = abs_dy >> ShiftY;
  const int32_t native_n = ((native_dx > native_dy) ? native_dx : native_dy) + 1;
  const bool eos = (bool)(VDP1_FBCR & VDP1_FBCR_EOS);

  VDP1_LineData.ec_count = 2;

  /* High speed shrink skips every other texel and ignores end codes if the line
   * is shorter than its texture. At 2x a line that fits all texels keeps them. */
  if((mode & 0x1000) && native_n <= abs_dt)
   VDP1_LineData.ec_count = 0x7FFFFFFF;

  if((mode & 0x1000) && (n - 1) < abs_dt)
   VileTex_Setup(&t, n, p0.t >> 1, p1.t >> 1, 2, eos);
  else
   VileTex_Setup(&t, n, p0.t, p1.t, 1, 0);

  texel = TexFn(VileTex_Current(&t));

  /* When the native drawing shrinks a texture, it skips texels at both ends.
   * Games leave border texels there that are not meant to be seen, so the 2x
   * line stays between the first and the last texel that the native line shows. */
  if(native_n <= abs_dt)
  {
   VileTex nt;

   if(mode & 0x1000)
    VileTex_Setup(&nt, native_n, p0.t >> 1, p1.t >> 1, 2, eos);
   else
    VileTex_Setup(&nt, native_n, p0.t, p1.t, 1, 0);

   tex_first = (nt.t + nt.tinc * TexSteps(&nt, 0) - t.t) / t.tinc;
   tex_last = (nt.t + nt.tinc * TexSteps(&nt, native_n - 1) - t.t) / t.tinc;

   /* The texels before the first are still read, because their end codes count. */
   for(i = 1; i <= tex_first; i++)
   {
    texel = TexFn(t.t + i * t.tinc);

    if(!(mode & 0x80) && VDP1_LineData.ec_count <= 0)
     return;
   }
  }
 }

 x = p0.x - major_x;
 y = p0.y - major_y;

 if(first > 0)
 {
  /* The state that the loop below has after the dots before first. */
  const int64_t raw = (int64_t)error + (int64_t)first * error_inc;
  const int64_t steps = FloorDiv(raw - error_cmp, error_adj) + 1;

  error = (int32_t)(raw - steps * error_adj);
  x += first * major_x + (int32_t)steps * minor_x;
  y += first * major_y + (int32_t)steps * minor_y;

  if(gouraud)
   SkipGouraud(&g, first);

  if(textured)
  {
   /* Their texels are still read, because their end codes count. */
   const int32_t count = TexSteps(&t, first - 1);

   Budget -= count;

   for(i = 1; i <= count; i++)
   {
    tex_step++;
    if(tex_step <= tex_first || tex_step > tex_last)
     continue;

    texel = TexFn(t.t + i * t.tinc);

    if(!(mode & 0x80) && VDP1_LineData.ec_count <= 0)
     return;
   }
   t.t += count * t.tinc;
   t.error += first * t.error_inc - count * t.error_adj;
  }
 }

 for(i = first; i <= last; i++)
 {
  if(textured)
  {
   while(VileTex_IncPending(&t))
   {
    const int32_t tex = VileTex_DoPendingInc(&t);

    tex_step++;
    if(tex_step <= tex_first || tex_step > tex_last)
     continue;

    texel = TexFn(tex);

    if(!(mode & 0x80) && VDP1_LineData.ec_count <= 0)
     return;
   }
   VileTex_AddError(&t);
   transparent = ((mode & 0xC0) == 0xC0) ? false : (texel >> 31);
   pix = texel;
  }

  x += major_x;
  y += major_y;
  error += error_inc;

  if(error >= error_cmp)
  {
   error -= error_adj;

   if(aa)
    UP_PLOT(x + aa_x, y + aa_y);

   x += minor_x;
   y += minor_y;
  }

  UP_PLOT(x, y);

  if(gouraud)
   Gourauder_Step(&g);
 }
}

#define UP_LINE_FN(name, aa, textured, op)						\
 static void name##_##op(const line_vertex* p0, const line_vertex* p1, const uint16_t mode)	\
 { DrawLineT(*p0, *p1, mode, aa, textured, op); }

#define UP_LINE_FNS(name, aa, textured)							\
 UP_LINE_FN(name, aa, textured, 0) UP_LINE_FN(name, aa, textured, 1)			\
 UP_LINE_FN(name, aa, textured, 2) UP_LINE_FN(name, aa, textured, 3)			\
 UP_LINE_FN(name, aa, textured, 4) UP_LINE_FN(name, aa, textured, 5)			\
 UP_LINE_FN(name, aa, textured, 6) UP_LINE_FN(name, aa, textured, 7)			\
 UP_LINE_FN(name, aa, textured, 8) UP_LINE_FN(name, aa, textured, 9)			\
 UP_LINE_FN(name, aa, textured, 10)

#define UP_LINE_TAB(name)								\
 { name##_0, name##_1, name##_2, name##_3, name##_4, name##_5, name##_6, name##_7,	\
   name##_8, name##_9, name##_10 }

UP_LINE_FNS(DrawLine, 0, 0)
UP_LINE_FNS(DrawPolyLine, 1, 0)
UP_LINE_FNS(DrawSpriteLine, 1, 1)

static const up_line_fn LineTab[3][11] =
{
 UP_LINE_TAB(DrawLine), UP_LINE_TAB(DrawPolyLine), UP_LINE_TAB(DrawSpriteLine)
};

/* Returns false if the command is not drawn at 2x. */
static bool SetupCommand(const uint16_t mode)
{
 if(!VDP1_UpEnabled || (VDP1_UpStale[Which] && !CanSync))
  return false;

 ShiftX = (VDP1_TVMR & VDP1_TVMR_8BPP) ? 0 : 1;
 ShiftY = (VDP1_FBCR & VDP1_FBCR_DIE) ? 0 : 1;

 if((VDP1_TVMR & VDP1_TVMR_ROTATE) || !(ShiftX | ShiftY))
 {
  VDP1_UpStale[Which] = true;
  CanSync = false;
  return false;
 }

 if(VDP1_UpStale[Which])
  VDP1_Up_Sync(Which);

 Clip.mesh = (bool)(mode & 0x100);

 if(Clip.mesh && VDP1_MeshImproved && ShiftX)
 {
  /* The native drawing puts these in VDP1_MeshFB, which has no 2x version. */
  if(!(mode & 0x8003))
   return false;
  /* It draws the other mesh commands solid. */
  Clip.mesh = false;
 }

 Clip.x0 = 0;
 Clip.y0 = 0;
 Clip.x1 = ((VDP1_SysClipX & 0x3FF) << ShiftX) + ShiftX;
 Clip.y1 = ((VDP1_SysClipY & 0x3FF) << ShiftY) + ShiftY;

 Clip.ux0 = (VDP1_UserClipX0 & 0x3FF) << ShiftX;
 Clip.uy0 = (VDP1_UserClipY0 & 0x3FF) << ShiftY;
 Clip.ux1 = ((VDP1_UserClipX1 & 0x3FF) << ShiftX) + ShiftX;
 Clip.uy1 = ((VDP1_UserClipY1 & 0x3FF) << ShiftY) + ShiftY;
 Clip.outside = (mode & 0x600) == 0x600;

 if((mode & 0x600) == 0x400)
 {
  if(Clip.x0 < Clip.ux0)
   Clip.x0 = Clip.ux0;
  if(Clip.y0 < Clip.uy0)
   Clip.y0 = Clip.uy0;
  if(Clip.x1 > Clip.ux1)
   Clip.x1 = Clip.ux1;
  if(Clip.y1 > Clip.uy1)
   Clip.y1 = Clip.uy1;
 }

 return Clip.x0 <= Clip.x1 && Clip.y0 <= Clip.y1;
}

/* Whether the native drawing treats an untextured command's color as opaque. */
static bool ColorOpaque(const uint16_t mode)
{
 if(((mode >> 3) & 0x7) >= 0x6)
  return true;

 return (int32_t)(VDP1_TexFetchTab[(mode >> 3) & 0x1F](0xFFFFFFFF)) >= 0;
}

static INLINE bool SamePoint(const line_vertex* a, const line_vertex* b)
{
 return a->x == b->x && a->y == b->y;
}

/* Scales a quad's corners to 2x, each to the outermost dot of its block. */
static void ExpandQuad(line_vertex* p)
{
 /* A quad with two pairs of equal corners is a line, one block thick. */
 const bool pairs_v = SamePoint(&p[0], &p[1]) && SamePoint(&p[3], &p[2]);
 const bool pairs_h = SamePoint(&p[0], &p[3]) && SamePoint(&p[1], &p[2]);
 const int32_t dx = p[2].x - p[0].x;
 const int32_t dy = p[2].y - p[0].y;
 const int32_t sum_x = p[0].x + p[1].x + p[2].x + p[3].x;
 const int32_t sum_y = p[0].y + p[1].y + p[2].y + p[3].y;
 const bool one_row = p[0].y == p[1].y && p[0].y == p[2].y && p[0].y == p[3].y;
 int i;

 /* All the lines of a flat quad cover one another, even if its corners cross.
  * VDP1_Up_Advance() draws each line twice, so that it fills its blocks. */
 Quad.flat_y = one_row && ShiftY;
 Quad.flat_x = !one_row && ShiftX && p[0].x == p[1].x && p[0].x == p[2].x && p[0].x == p[3].x;

 for(i = 0; i < 4; i++)
 {
  const bool right = (i == 1 || i == 2);
  const bool bottom = (i >= 2);
  int32_t ox, oy;

  if(pairs_v != pairs_h)
  {
   const bool side = pairs_v ? right : bottom;
   const bool far_end = pairs_v ? bottom : right;

   if(abs(dx) >= abs(dy))
   {
    ox = far_end ? (dx > 0) : (dx < 0);
    oy = side;
   }
   else
   {
    ox = side;
    oy = far_end ? (dy > 0) : (dy < 0);
   }
  }
  else
  {
   ox = (p[i].x * 4 > sum_x) || (p[i].x * 4 == sum_x && right);
   oy = (p[i].y * 4 > sum_y) || (p[i].y * 4 == sum_y && bottom);
  }

  if(Quad.flat_x)
   ox = 0;
  if(Quad.flat_y)
   oy = 0;

  p[i].x = ShiftX ? (p[i].x * 2 + ox) : p[i].x;
  p[i].y = ShiftY ? (p[i].y * 2 + oy) : p[i].y;
 }
}

/* EdgeStepper_Setup() without the hardware's register widths. */
static void SetupEdge(up_edge* e, const line_vertex* p0, const line_vertex* p1, const int32_t dmax, const bool gouraud)
{
 const int32_t dx = p1->x - p0->x;
 const int32_t dy = p1->y - p0->y;
 const int32_t abs_dx = abs(dx);
 const int32_t abs_dy = abs(dy);
 const int32_t len = (abs_dx > abs_dy) ? abs_dx : abs_dy;

 e->x = p0->x;
 e->x_inc = (dx >= 0) ? 1 : -1;
 e->x_error = -len - 1;
 e->x_error_inc = 2 * abs_dx;
 e->x_error_cmp = (dy < 0) ? -1 : 0;

 e->y = p0->y;
 e->y_inc = (dy >= 0) ? 1 : -1;
 e->y_error = -len - 1;
 e->y_error_inc = 2 * abs_dy;
 e->y_error_cmp = (dx < 0) ? -1 : 0;

 e->error_adj = 2 * len;

 e->d_error = -dmax - 1;
 e->d_error_inc = 2 * len;
 e->d_error_adj = 2 * dmax;
 e->d_error_cmp = (((abs_dy > abs_dx) ? dy : dx) < 0) ? -1 : 0;

 if(gouraud)
  Gourauder_Setup(&e->g, len + 1, p0->g, p1->g);
}

static INLINE void StepEdge(up_edge* e, const bool gouraud)
{
 e->d_error += e->d_error_inc;
 if(e->d_error < e->d_error_cmp)
  return;
 e->d_error -= e->d_error_adj;

 e->x_error += e->x_error_inc;
 if(e->x_error >= e->x_error_cmp)
 {
  e->x += e->x_inc;
  e->x_error -= e->error_adj;
 }

 e->y_error += e->y_error_inc;
 if(e->y_error >= e->y_error_cmp)
 {
  e->y += e->y_inc;
  e->y_error -= e->error_adj;
 }

 if(gouraud)
  Gourauder_Step(&e->g);
}

/* Sets up a quad after the native drawing has set up its own. VDP1_Up_Advance()
 * draws the lines.
 * np: the native corners. rows: a sprite's texture rows at the first and the
 * last line, or NULL for a polygon. */
void VDP1_Up_Quad(const uint16_t* cmd_data, const line_vertex* np, const uint32_t tex_base, const int32_t* rows, const int32_t row_size)
{
 const uint16_t mode = cmd_data[0x2];
 const bool gouraud = CommandOp(mode) < OP_MSB && (mode & 0x4);
 line_vertex p[4];
 int32_t dmax, i;

 Quad.active = false;

 if(!SetupCommand(mode))
  return;

 if(!rows)
 {
  /* The native drawing and save states also use VDP1_LineData. Fetching a
   * texel changes its end code count, and nothing else. */
  const int32_t ec_count = VDP1_LineData.ec_count;
  const bool opaque = ColorOpaque(mode);

  VDP1_LineData.ec_count = ec_count;
  if(!opaque)
   return;
 }

 for(i = 0; i < 4; i++)
 {
  p[i].x = sign_x_to_s32(13, np[i].x);
  p[i].y = sign_x_to_s32(13, np[i].y);
  p[i].g = gouraud ? np[i].g : 0;
  p[i].t = 0;
 }
 ExpandQuad(p);

 dmax = abs(p[3].x - p[0].x);
 if(abs(p[3].y - p[0].y) > dmax)
  dmax = abs(p[3].y - p[0].y);
 if(abs(p[2].x - p[1].x) > dmax)
  dmax = abs(p[2].x - p[1].x);
 if(abs(p[2].y - p[1].y) > dmax)
  dmax = abs(p[2].y - p[1].y);

 SetupEdge(&Quad.e0, &p[0], &p[3], dmax, gouraud);
 SetupEdge(&Quad.e1, &p[1], &p[2], dmax, gouraud);

 Quad.l0 = p[0];
 Quad.l1 = p[1];
 Quad.native_lines = VDP1_PrimData.iter + 1;
 if(rows)
 {
  VileTex native;
  int32_t first, last;

  TexFn = VDP1_TexFetchTab[(mode >> 3) & 0x1F];
  VileTex_Setup(&Quad.row, dmax + 1, rows[0], rows[1], row_size, 0);
  VileTex_Setup(&native, Quad.native_lines, rows[0], rows[1], row_size, 0);
  first = native.t + native.tinc * TexSteps(&native, 0);
  last = native.t + native.tinc * TexSteps(&native, Quad.native_lines - 1);
  Quad.row_lo = (first < last) ? first : last;
  Quad.row_hi = (first < last) ? last : first;
  Quad.l0.t = VDP1_LineData.p[0].t;
  Quad.l1.t = VDP1_LineData.p[1].t;
 }

 Quad.fn = LineTab[rows ? 2 : 1][CommandOp(mode)];
 Quad.mode = mode;
 Quad.gouraud = gouraud;
 Quad.textured = (rows != NULL);
 Quad.tex_base = tex_base;
 Quad.lines = dmax + 1;
 Quad.done = 0;
 Quad.active = true;
}

/* Draws the quad up to the point that the native drawing has reached.
 * native_left: how many lines the native drawing still has to draw. */
void VDP1_Up_Advance(const int32_t native_left)
{
 int32_t ec_count;
 uint32_t tex_base;
 int32_t target;

 if(!Quad.active)
  return;

 target = Quad.lines;
 if(native_left > 0)
  target = Quad.lines * (Quad.native_lines - native_left) / Quad.native_lines;

 if(Quad.done >= target)
  return;

 ec_count = VDP1_LineData.ec_count;
 tex_base = VDP1_LineData.tex_base;

 for(; Quad.done < target && Budget > 0; Quad.done++)
 {
  Quad.l0.x = Quad.e0.x;
  Quad.l0.y = Quad.e0.y;
  Quad.l1.x = Quad.e1.x;
  Quad.l1.y = Quad.e1.y;

  if(Quad.gouraud)
  {
   Quad.l0.g = Gourauder_Current(&Quad.e0.g);
   Quad.l1.g = Gourauder_Current(&Quad.e1.g);
  }

  if(Quad.textured)
  {
   int32_t row = VileTex_PreStep(&Quad.row);

   if(row < Quad.row_lo)
    row = Quad.row_lo;
   if(row > Quad.row_hi)
    row = Quad.row_hi;
   VDP1_LineData.tex_base = Quad.tex_base + row;
  }

  Budget--;
  Quad.fn(&Quad.l0, &Quad.l1, Quad.mode);

  if(Quad.flat_x || Quad.flat_y)
  {
   Quad.l0.x += Quad.flat_x;
   Quad.l0.y += Quad.flat_y;
   Quad.l1.x += Quad.flat_x;
   Quad.l1.y += Quad.flat_y;
   Quad.fn(&Quad.l0, &Quad.l1, Quad.mode);
  }

  StepEdge(&Quad.e0, Quad.gouraud);
  StepEdge(&Quad.e1, Quad.gouraud);
 }

 VDP1_LineData.ec_count = ec_count;
 VDP1_LineData.tex_base = tex_base;

 if(Budget <= 0)
 {
  VDP1_UpStale[Which] = true;
  CanSync = false;
 }

 if(native_left <= 0 || Budget <= 0)
  Quad.active = false;
}

/* Draws each line of the command one block thick, as two lines side by side. */
void VDP1_Up_Line(const uint16_t* cmd_data)
{
 const uint16_t mode = cmd_data[0x2];
 const up_line_fn fn = LineTab[0][CommandOp(mode)];
 const unsigned num_lines = (cmd_data[0] & 0x1) ? 4 : 1;
 int32_t ec_count;
 unsigned n, i;

 Quad.active = false;

 if(!SetupCommand(mode))
  return;

 ec_count = VDP1_LineData.ec_count;

 for(n = 0; n < num_lines && ColorOpaque(mode); n++)
 {
  line_vertex p[2];
  int32_t dx, dy;

  for(i = 0; i < 2; i++)
  {
   const unsigned v = ((n + i) << 1) & 0x7;

   p[i].x = sign_x_to_s32(13, sign_x_to_s32(13, cmd_data[0x6 + v]) + VDP1_LocalX);
   p[i].y = sign_x_to_s32(13, sign_x_to_s32(13, cmd_data[0x7 + v]) + VDP1_LocalY);
   p[i].g = (mode & 0x4) ? VDP1_VRAM[((cmd_data[0xE] << 2) + ((n + i) & 0x3)) & 0x3FFFF] : 0;
   p[i].t = 0;
  }

  dx = p[1].x - p[0].x;
  dy = p[1].y - p[0].y;

  for(i = 0; i < 2; i++)
  {
   line_vertex q0 = p[0];
   line_vertex q1 = p[1];

   q0.x = q0.x * (1 + (int32_t)ShiftX);
   q0.y = q0.y * (1 + (int32_t)ShiftY);
   q1.x = q1.x * (1 + (int32_t)ShiftX);
   q1.y = q1.y * (1 + (int32_t)ShiftY);

   if(abs(dx) >= abs(dy))
   {
    /* In double density a native dot is one row high here. */
    if(i && !ShiftY)
     break;

    if(ShiftX)
    {
     q0.x += (dx < 0);
     q1.x += (dx >= 0);
    }
    q0.y += i;
    q1.y += i;
   }
   else
   {
    /* In 8 bpp a native dot is one dot wide here. */
    if(i && !ShiftX)
     break;

    if(ShiftY)
    {
     q0.y += (dy < 0);
     q1.y += (dy > 0);
    }
    q0.x += i;
    q1.x += i;
   }

   if(Budget > 0)
    fn(&q0, &q1, mode);
  }
 }

 if(Budget <= 0)
 {
  VDP1_UpStale[Which] = true;
  CanSync = false;
 }

 VDP1_LineData.ec_count = ec_count;
}
