/* Checks the picture that VDP2 makes from VDP1's 2x rows. This includes the
 * implementation to set the rows of a line directly. Link the other core
 * objects, excluding vdp2_render.o. */
#include "../mednafen/ss/vdp2_render.c"
#include <stdio.h>

enum
{
   RED = 0x801F, GREEN = 0x83E0, BLUE = 0xFC00, WHITE = 0xFFFF,
   VDP2_CRAM = 0x100000, VDP2_REGS = 0x180000,
   TVMD_352 = 0x8001, TVMD_704 = 0x8003, TVMD_SINGLE_INTERLACE = 0x0080
};

static MDFN_Surface *surface;
static int32_t widths[576];
static unsigned failures;

static void check(bool passed, const char *what)
{
   if (passed)
      return;
   fprintf(stderr, "vdp2_up_test: %s\n", what);
   failures++;
}

static void reg(uint32_t offset, uint16_t value)
{
   VDP2REND_Write16_DB(VDP2_REGS + offset, value);
}

/* Draws the first line of a picture. field is -1 for a progressive picture. */
static void draw(int field)
{
   EmulateSpecStruct spec;

   memset(&spec, 0, sizeof(spec));
   spec.surface = surface;
   spec.LineWidths = widths;
   VDP2REND_StartFrame(&spec, false, field);
   VDP2REND_DrawLine(0, 0, field > 0);
   VDP2REND_EndFrame();
}

static bool shows(unsigned x, unsigned row, uint16_t color)
{
   const uint32_t c = rgb15_to_rgb24(color);
   const uint32_t pixel = MAKECOLOR((uint8_t)c, (uint8_t)(c >> 8), (uint8_t)(c >> 16), 0);

   return ((surface->pixels[row * surface->pitchinpix + x] ^ pixel) &
           MAKECOLOR(0xFFu, 0xFFu, 0xFFu, 0)) == 0;
}

/* A 704 wide line shows both 2x rows of a 16 bpp framebuffer. In an interlaced
 * picture each field shows its own row. */
static void test_rows(void)
{
   struct VDP2Rend_LIB *lib = VDP2REND_GetLIB(0);
   unsigned x, row, wrong = 0;
   int field;

   memset(lib, 0, sizeof(*lib));
   lib->vdp1_up_valid = true;
   for (x = 0; x < 352; x++)
      lib->vdp1_line[x] = GREEN;
   for (x = 0; x < 704; x++)
   {
      lib->vdp1_up[0][x] = (x & 1) ? RED : BLUE;
      lib->vdp1_up[1][x] = (x & 1) ? BLUE : WHITE;
   }

   VDP2REND_Reset(true);
   reg(0xE0, 0x0020); /* SPCTL: sprite type 0, palette and RGB dots */
   reg(0xF0, 0x0707); /* PRISA */

   reg(0x00, TVMD_704);
   draw(-1);
   for (row = 0; row < 2; row++)
      for (x = 0; x < 704; x++)
         wrong += !shows(x, row, lib->vdp1_up[row][x]);
   check(!wrong, "rows: a 704 wide line does not show VDP1's 2x rows");

   wrong = 0;
   reg(0x00, TVMD_352 | TVMD_SINGLE_INTERLACE);
   for (field = 0; field < 2; field++)
   {
      draw(field);
      for (x = 0; x < 704; x++)
         wrong += !shows(x, field, lib->vdp1_up[field][x]);
   }
   check(!wrong, "rows: an interlaced field does not show its own 2x row");
}

/* A layer that the sprite window cuts ends where the 2x sprite starts. No dot of
 * the back screen shows between them. */
static void test_sprite_window(void)
{
   struct VDP2Rend_LIB *lib = VDP2REND_GetLIB(0);
   unsigned x, row, i, wrong = 0;

   memset(lib, 0, sizeof(*lib));
   lib->vdp1_up_valid = true;
   /* Color 2 with the window bit. At 2x, row 0 is 1 dot shorter at each end, row 1 is 2. */
   for (x = 100; x < 200; x++)
      lib->vdp1_line[x] = 0x8002;
   for (row = 0; row < 2; row++)
      for (x = 201 + row; x < 399 - row; x++)
         lib->vdp1_up[row][x] = 0x8002;

   VDP2REND_Reset(true);
   for (i = 0; i < 0x40000; i++)
      VDP2REND_Write16_DB(i * 2, 0);
   VDP2REND_Write16_DB(0x7FFFE, RED);
   VDP2REND_Write16_DB(VDP2_CRAM + 0, GREEN);
   VDP2REND_Write16_DB(VDP2_CRAM + 4, BLUE);
   reg(0x00, TVMD_352);
   reg(0x10, 0x44FF); /* CYCA0L: NBG0's bitmap in T0 and T1 */
   for (i = 0x12; i < 0x20; i += 2)
      reg(i, 0xFFFF);
   reg(0x20, 0x0101); /* BGON: NBG0 on, color 0 is shown */
   reg(0x28, 0x001E); /* CHCTLA: NBG0 is a 1024x512 bitmap, 256 colors */
   reg(0x78, 0x0001); /* ZMXIN0: no zoom */
   reg(0x7C, 0x0001); /* ZMYIN0 */
   reg(0xAC, 0x0003); /* BKTAU: the back screen's color is at the end of VRAM */
   reg(0xAE, 0xFFFF); /* BKTAL */
   reg(0xD0, 0x0020); /* WCTLA: NBG0 is cut inside the sprite window */
   reg(0xE0, 0x0012); /* SPCTL: sprite type 2, sprite window on */
   reg(0xF0, 0x0707); /* PRISA */
   reg(0xF8, 0x0006); /* PRINA */

   draw(-1);
   for (row = 0; row < 2; row++)
      for (x = 0; x < 704; x++)
         wrong += !shows(x, row, lib->vdp1_up[row][x] ? BLUE : GREEN);
   check(!wrong, "sprite window: a layer is not cut in the 2x sprite's shape");
}

int main(void)
{
   surface = MDFN_Surface_New(704, 576, 704);
   if (!surface || !VDP2REND_Init(false, 0))
      return 2;
   ShowHOverscan = true;
   VDP2REND_SetUpscale(true);

   test_rows();
   test_sprite_window();

   VDP2REND_Kill();
   MDFN_Surface_Delete(surface);
   if (failures)
      return 1;
   printf("VDP2 2x rows PASS\n");
   return 0;
}
