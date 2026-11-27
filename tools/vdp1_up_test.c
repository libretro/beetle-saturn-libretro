/* Compares VDP1's 2x drawing with its native drawing. This includes the
 * implementation to stop within a command and read both framebuffers. Link
 * the other core objects, excluding vdp1.o. */
#include "../mednafen/ss/vdp1.c"
#include <stdio.h>

enum
{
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

int main(void)
{
   VDP1_Init();
   VDP1_Reset(true);
   VDP1_SetUpscale(true);

   test_mesh();

   if (failures)
      return 1;
   printf("VDP1 2x drawing PASS\n");
   return 0;
}
