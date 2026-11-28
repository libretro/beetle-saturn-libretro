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
   RED = 0x801F,
   BLUE = 0xFC00
};

static sscpu_timestamp_t now;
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
   memcpy(&VDP1_VRAM[0x10], localc, sizeof(localc));
   memcpy(&VDP1_VRAM[0x20], command, 0x10 * sizeof(uint16_t));
   memcpy(&VDP1_VRAM[0x30], end, sizeof(end));

   for (i = 0; i < 0x20000; i++)
      VDP1_FB[FBDrawWhich][i] = backdrop;
   VDP1_UpStale[FBDrawWhich] = true;
   VDP1_Up_SetDraw(FBDrawWhich);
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

int main(void)
{
   VDP1_Init();
   VDP1_Reset(true);
   VDP1_SetUpscale(true);

   test_mesh();
   test_in_step();

   if (failures)
      return 1;
   printf("VDP1 2x drawing PASS\n");
   return 0;
}
