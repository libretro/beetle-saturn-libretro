/* Compares VDP1's 2x drawing with its native drawing. This includes the
 * implementation to stop within a command and read both framebuffers. Link
 * the other core objects, excluding vdp1.o. */
#include "../mednafen/ss/vdp1.c"
#include <stdio.h>

enum
{
   TEXTURE = 0x8000,             /* VRAM address in words */
   TEXTURE_SRCA = TEXTURE >> 2,
   RGB_OPAQUE = 0xC0 | (5 << 3), /* RGB texels, all drawn, no end codes */
   HIGH_SPEED_SHRINK = 0x1000,
   RED = 0x801F,
   BLUE = 0xFC00
};

static sscpu_timestamp_t now;
static uint16_t clip_y = 255; /* The system clip area's last line */
static unsigned failures;
static uint16_t backdrop;

static uint16_t native_dot(unsigned x, unsigned y)
{
   return VDP1_FB[FBDrawWhich][(y << 9) + x];
}

static uint16_t up_dot(unsigned x, unsigned y)
{
   return VDP1_UpFB[FBDrawWhich][(y * VDP1_UP_W) + x];
}

static void check(bool passed, const char *what)
{
   if (passed)
      return;
   fprintf(stderr, "vdp1_up_test: %s\n", what);
   failures++;
}

static void step(void)
{
   now += 1000;
   VDP1_Update(now);
}

static void finish(void)
{
   while (DrawingActive)
      step();
}

/* Fills both framebuffers with the backdrop and starts VDP1 on a command. */
static void start(const uint16_t *command)
{
   static const uint16_t sysclip[0x10] = { 0x0009, 0, 0, 0, 0, 0, 0, 0, 0, 0, 319, 255 };
   static const uint16_t localc[0x10] = { 0x000A };
   static const uint16_t end[0x10] = { 0x8000 };
   unsigned i;

   memcpy(&VDP1_VRAM[0x00], sysclip, sizeof(sysclip));
   VDP1_VRAM[0x0B] = clip_y;
   memcpy(&VDP1_VRAM[0x10], localc, sizeof(localc));
   memcpy(&VDP1_VRAM[0x20], command, 0x10 * sizeof(uint16_t));
   memcpy(&VDP1_VRAM[0x30], end, sizeof(end));

   for (i = 0; i < 0x20000; i++)
      VDP1_FB[FBDrawWhich][i] = backdrop;
   VDP1_UpStale[FBDrawWhich] = true;
   VDP1_Up_SetDraw(FBDrawWhich, true);
   StartDrawing();
}

/* VDP1 draws mesh with one of these modes solid if the improved mesh option is
 * on, and as a checkerboard if it is off. */
static void test_mesh(void)
{
   /* Shadow, half luminance, half transparency, MSB on */
   static const uint16_t modes[4] = { 0x0101, 0x0102, 0x0103, 0x8100 };
   uint16_t polygon[0x10] = { 0x0004, 0, 0, RED, 0, 0, 10, 10, 29, 10, 29, 29, 10, 29 };
   unsigned improved, i, x, y, wrong = 0;

   for (improved = 0; improved < 2; improved++)
   for (i = 0; i < 4; i++)
   {
      unsigned native = 0, up = 0;

      VDP1_SetMeshImproved(improved != 0);
      backdrop = (modes[i] & 0x8000) ? (BLUE & 0x7FFF) : BLUE;
      polygon[0x2] = RGB_OPAQUE | modes[i];
      start(polygon);
      finish();

      for (y = 0; y < 128; y++)
      for (x = 0; x < 128; x++)
      {
         up += up_dot(x, y) != backdrop;
         if (!((x | y) & 1))
            native += native_dot(x >> 1, y >> 1) != backdrop;
      }
      wrong += native != (improved ? 20 * 20 : 20 * 20 / 2) || up != native * 4;
   }
   check(!wrong, "mesh: 2x is not drawn as solid as the native drawing");

   VDP1_SetMeshImproved(false);
   backdrop = 0;
}

static void fill_texture(uint16_t texel)
{
   unsigned i;
   for (i = 0; i < 64; i++)
      VDP1_VRAM[TEXTURE + i] = texel;
}

/* 32x32 texels. Each one has its column in red and its row in green. */
static void number_texture(void)
{
   unsigned i;
   for (i = 0; i < 32 * 32; i++)
      VDP1_VRAM[TEXTURE + i] = 0x8000 | i;
}

/* A quad is drawn in step with the native one, because a game can swap the
 * framebuffers or change the texture while the quad is half drawn. */
static void test_in_step(void)
{
   /* 8x8 texels on 200x200 dots at 20,10 */
   static const uint16_t sprite[0x10] = { 0x0001, 0, RGB_OPAQUE, 0, TEXTURE_SRCA, 0x0108,
                                          20, 10, 0, 0, 219, 209 };
   unsigned y, native = 0, up = 0, wrong = 0;

   fill_texture(RED);
   start(sprite);
   while (DrawingActive && !native_dot(20, 90))
      step();
   check(DrawingActive, "in step: the sprite was not stopped half drawn");

   for (y = 0; y < 256; y++)
   {
      native += native_dot(20, y) != 0;
      up += (up_dot(40, y * 2) != 0) + (up_dot(40, y * 2 + 1) != 0);
   }
   /* The native line that VDP1 stopped in may not be drawn at 2x yet */
   check(up <= native * 2 && up + 2 >= native * 2, "in step: 2x is not as far as the native drawing");

   fill_texture(BLUE);
   finish();
   for (y = 10; y < 210; y++)
      wrong += up_dot(40, y * 2) != native_dot(20, y) || up_dot(40, y * 2 + 1) != native_dot(20, y);
   check(wrong <= 1, "in step: 2x has another texture than the native drawing");
}

/* The first and last column and row of number_texture() that a framebuffer shows. */
struct texels { unsigned col[2], row[2], count; };

static void add_texel(struct texels *t, uint16_t dot)
{
   const unsigned col = dot & 0x1F, row = (dot >> 5) & 0x1F;

   if (!dot)
      return;
   if (!t->count || col < t->col[0]) t->col[0] = col;
   if (!t->count || col > t->col[1]) t->col[1] = col;
   if (!t->count || row < t->row[0]) t->row[0] = row;
   if (!t->count || row > t->row[1]) t->row[1] = row;
   t->count++;
}

/* A shrunk sprite shows no texel before the first or after the last that the
 * native one shows. Games leave border texels there. */
static void test_shrunk_texture(void)
{
   unsigned size, flip, shrink, x, y, wrong = 0, inside = 0;

   number_texture();
   for (size = 1; size < 32; size++)
   for (flip = 0; flip < 4; flip++)
   for (shrink = 0; shrink < 2; shrink++)
   {
      uint16_t sprite[0x10] = { 0x0001, 0, RGB_OPAQUE, 0, TEXTURE_SRCA, 0x0420, 8, 8 };
      struct texels native = { { 0 } }, up = { { 0 } };

      sprite[0x0] |= flip << 4;
      sprite[0x2] |= shrink ? HIGH_SPEED_SHRINK : 0;
      sprite[0xA] = 8 + size - 1;
      sprite[0xB] = 8 + size - 1;
      start(sprite);
      finish();

      for (y = 0; y < 96; y++)
      for (x = 0; x < 96; x++)
      {
         add_texel(&up, up_dot(x, y));
         if (!((x | y) & 1))
            add_texel(&native, native_dot(x >> 1, y >> 1));
      }
      inside += native.count != 0 && (native.col[1] < 31 || native.col[0] > 0);
      wrong += up.count != native.count * 4 ||
               up.col[0] < native.col[0] || up.col[1] > native.col[1] ||
               up.row[0] < native.row[0] || up.row[1] > native.row[1];
   }
   check(inside != 0, "shrunk texture: the native drawing shows the whole texture at every size");
   check(!wrong, "shrunk texture: 2x shows texels the native drawing does not");
}

/* All the lines of a flat quad cover one another, so the two rows or the two
 * columns of its blocks have to show the same texels. */
static void test_flat_quad(void)
{
   /* The corners cross: C is at the same end as A, and D at the same end as B */
   static const uint16_t row[0x10] = { 0x0002, 0, RGB_OPAQUE, 0, TEXTURE_SRCA, 0x0420,
                                       20, 30, 83, 30, 25, 30, 78, 30 };
   static const uint16_t column[0x10] = { 0x0002, 0, RGB_OPAQUE, 0, TEXTURE_SRCA, 0x0420,
                                          30, 20, 30, 83, 30, 25, 30, 78 };
   unsigned i, drawn = 0, wrong = 0;

   number_texture();
   start(row);
   finish();
   for (i = 0; i < 256; i++)
   {
      drawn += up_dot(i, 60) != 0;
      wrong += up_dot(i, 60) != up_dot(i, 61) || up_dot(i, 59) || up_dot(i, 62);
   }
   check(drawn == 128 && !wrong, "flat quad: the two rows of a flat sprite differ");

   drawn = wrong = 0;
   start(column);
   finish();
   for (i = 0; i < 256; i++)
   {
      drawn += up_dot(60, i) != 0;
      wrong += up_dot(60, i) != up_dot(61, i) || up_dot(59, i) || up_dot(62, i);
   }
   check(drawn == 128 && !wrong, "flat quad: the two columns of a flat sprite differ");
}

/* A double-density command already has a coordinate for each row at 2x. The native
 * framebuffer has the rows of one field, and the 2x framebuffer those of both. */
static void test_double_density(void)
{
   static const uint16_t polygon[0x10] = { 0x0004, 0, RGB_OPAQUE, RED, 0, 0,
                                           10, 21, 29, 21, 29, 60, 10, 60 };
   static const uint16_t line[0x10] = { 0x0006, 0, RGB_OPAQUE, RED, 0, 0, 10, 33, 29, 33 };
   unsigned field, x, y;

   for (field = 0; field < 2; field++)
   {
      unsigned native = 0, wrong = 0;

      VDP1_FBCR = VDP1_FBCR_DIE | (field ? VDP1_FBCR_DIL : 0);
      start(polygon);
      finish();
      check(!VDP1_UpStale[FBDrawWhich], "double density: a polygon is not drawn at 2x");
      for (y = 0; y < 128; y++)
      for (x = 0; x < 128; x++)
      {
         wrong += (up_dot(x, y) != 0) != (x >= 20 && x < 60 && y >= 21 && y <= 60);
         if ((y & 1) == field && !(x & 1) && native_dot(x >> 1, y >> 1))
         {
            native++;
            wrong += up_dot(x, y) != native_dot(x >> 1, y >> 1);
         }
      }
      check(native == 20 * 20 && !wrong, "double density: a polygon has other rows at 2x");

      wrong = 0;
      start(line);
      finish();
      check(!VDP1_UpStale[FBDrawWhich], "double density: a line is not drawn at 2x");
      for (y = 0; y < 128; y++)
      for (x = 0; x < 128; x++)
         wrong += (up_dot(x, y) != 0) != (x >= 20 && x < 60 && y == 33);
      check(!wrong, "double density: a line has other rows at 2x");
   }
   VDP1_FBCR = 0;
}

/* A polygon with a corner far to the left of the screen is drawn at 2x like
 * any other. Only its dots near the screen count for the limit on a frame. */
static void test_far_corner(void)
{
   static const uint16_t polygon[0x10] = { 0x0004, 0, RGB_OPAQUE, RED, 0, 0,
                                           (uint16_t)-3000, 50, 200, 40, 220, 180, 30, 200 };
   unsigned x, y, inside = 0, outside = 0;

   start(polygon);
   finish();
   check(!VDP1_UpStale[FBDrawWhich], "far corner: the polygon is not drawn at 2x");

   /* Dots well inside the part on the screen, and dots above and below it */
   for (y = 80; y < 170; y++)
   for (x = 60; x < 190; x++)
      inside += up_dot(x * 2, y * 2) != RED || up_dot(x * 2 + 1, y * 2 + 1) != RED;
   for (x = 0; x < 640; x++)
      outside += (up_dot(x, 2 * 20) != 0) + (up_dot(x, 2 * 215) != 0);
   check(!inside, "far corner: the polygon has holes at 2x");
   check(!outside, "far corner: the polygon has dots outside its corners at 2x");
}

/* The system clip area can be higher than the framebuffer. A dot below the
 * last row is drawn from the first row on, at 2x as in the native drawing. */
static void test_wrap(void)
{
   static const uint16_t polygon[0x10] = { 0x0004, 0, RGB_OPAQUE, RED, 0, 0,
                                           10, 250, 29, 250, 29, 269, 10, 269 };
   unsigned x, y, native = 0, wrong = 0;

   clip_y = 511;
   start(polygon);
   finish();
   clip_y = 255;

   for (y = 0; y < 256; y++)
   for (x = 0; x < 64; x++)
   {
      const uint16_t dot = native_dot(x, y);

      native += dot != 0;
      wrong += up_dot(x * 2, y * 2) != dot || up_dot(x * 2 + 1, y * 2) != dot ||
               up_dot(x * 2, y * 2 + 1) != dot || up_dot(x * 2 + 1, y * 2 + 1) != dot;
   }
   check(native == 20 * 20 && native_dot(10, 0) == RED, "wrap: the native drawing does not go on at the first row");
   check(!wrong, "wrap: 2x does not go on at the first row");
}

/* A stale 2x framebuffer is rebuilt from the native one for the first command
 * that is drawn at 2x. One that gets no command is left alone. */
static void test_rebuild(void)
{
   static const uint16_t end[0x10] = { 0x8000 };
   static const uint16_t polygon[0x10] = { 0x0004, 0, RGB_OPAQUE, RED, 0, 0,
                                           10, 10, 29, 10, 29, 29, 10, 29 };

   backdrop = BLUE;
   start(end);
   finish();
   check(VDP1_UpStale[FBDrawWhich], "rebuild: a framebuffer with no command is rebuilt");

   start(polygon);
   finish();
   check(!VDP1_UpStale[FBDrawWhich] && up_dot(0, 0) == BLUE && up_dot(639, 447) == BLUE && up_dot(20, 20) == RED,
         "rebuild: a framebuffer is not rebuilt for its first command");
   backdrop = 0;
}

int main(void)
{
   VDP1_Init();
   VDP1_Reset(true);
   VDP1_SetUpscale(true);

   test_mesh();
   test_in_step();
   test_shrunk_texture();
   test_flat_quad();
   test_double_density();
   test_far_corner();
   test_wrap();
   test_rebuild();

   if (failures)
      return 1;
   printf("VDP1 2x drawing PASS\n");
   return 0;
}
