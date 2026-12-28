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
   VDP2REND_DrawLine(0, 0, field > 0, true);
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

/* Draws the first lines of a progressive picture. */
static void draw_lines(unsigned lines)
{
   EmulateSpecStruct spec;
   unsigned line;

   memset(&spec, 0, sizeof(spec));
   spec.surface = surface;
   spec.LineWidths = widths;
   VDP2REND_StartFrame(&spec, false, -1);
   for (line = 0; line < lines; line++)
      VDP2REND_DrawLine((int)line, line, false, true);
   VDP2REND_EndFrame();
}

/* The color of the dot at a column and a row of the zoomed layers' bitmap. */
static uint16_t texel_color(unsigned col, unsigned row)
{
   const unsigned i = 1 + (col % 7) + 7 * (row % 5);

   return (uint16_t)(0x8000 | i | ((35 - i) << 5) | (((i * 7) & 31) << 10));
}

/* Writes the first rows of a bitmap of 256 colors to the start of VRAM, and
 * its colors. */
static void write_bitmap(unsigned width)
{
   unsigned col, row, i;

   for (row = 0; row < 16; row++)
      for (col = 0; col < width; col += 2)
         VDP2REND_Write16_DB(row * width + col,
               (uint16_t)(((1 + (col % 7) + 7 * (row % 5)) << 8) | (1 + ((col + 1) % 7) + 7 * (row % 5))));
   for (i = 1; i <= 35; i++)
      VDP2REND_Write16_DB(VDP2_CRAM + i * 2, texel_color(i - 1, (i - 1) / 7));
}

/* A zoomed NBG0 is also drawn between its native dots and lines. Each native
 * dot stays at the even pixel of the even row. */
static void test_zoomed_layer(void)
{
   static const uint16_t modes[2] = { TVMD_352, TVMD_704 };
   unsigned m, x, line, wrong;

   for (m = 0; m < 2; m++)
   {
      const unsigned up_h = (modes[m] == TVMD_352);
      /* The dots up to the bitmap's right edge */
      const unsigned w = up_h ? 352 : 680;

      memset(VDP2REND_GetLIB(0), 0, 4 * sizeof(struct VDP2Rend_LIB));
      VDP2REND_Reset(true);
      write_bitmap(1024);
      reg(0x00, modes[m]);
      reg(0x10, 0x44FF); /* CYCA0L: NBG0's bitmap in T0 and T1 */
      for (x = 0x12; x < 0x20; x += 2)
         reg(x, 0xFFFF);
      reg(0x20, 0x0101); /* BGON: NBG0 on, color 0 is shown */
      reg(0x28, 0x001E); /* CHCTLA: NBG0 is a 1024x512 bitmap, 256 colors */
      reg(0x78, 0x0001); /* ZMXIN0, ZMXDN0: 1.5 bitmap dots for each dot */
      reg(0x7A, 0x8000);
      reg(0x7C, 0x0001); /* ZMYIN0, ZMYDN0: 1.5 bitmap rows for each line */
      reg(0x7E, 0x8000);
      reg(0x98, 0x0001); /* ZMCTL: NBG0 can be reduced to 1/2 */
      reg(0xF8, 0x0006); /* PRINA */

      draw_lines(4);
      wrong = 0;
      for (line = 0; line < 4; line++)
         for (x = 0; x < w; x++)
         {
            /* Position in quarter dots: the dot, and half a dot or a line further */
            const unsigned px = x * 6, py = line * 6;

            if (up_h)
            {
               wrong += !shows(x * 2, line * 2, texel_color(px / 4, py / 4));
               wrong += !shows(x * 2 + 1, line * 2, texel_color((px + 3) / 4, py / 4));
               wrong += !shows(x * 2, line * 2 + 1, texel_color(px / 4, (py + 3) / 4));
               wrong += !shows(x * 2 + 1, line * 2 + 1, texel_color((px + 3) / 4, (py + 3) / 4));
            }
            else
            {
               wrong += !shows(x, line * 2, texel_color(px / 4, py / 4));
               wrong += !shows(x, line * 2 + 1, texel_color(px / 4, (py + 3) / 4));
            }
         }
      check(!wrong, "zoomed layer: NBG0 is not drawn between its dots and lines");
   }
}

/* RBG0 is drawn in four phases: at its native dots, and half a dot and half a
 * line further. Each native dot stays at the even pixel of the even row. With
 * mosaic, a block repeats its first dot in every phase. */
static void test_rotation_layer(void)
{
   static const uint16_t modes[2] = { TVMD_352, TVMD_704 };
   unsigned m, mosaic, x, c, r, line, wrong;

   for (m = 0; m < 2; m++)
   for (mosaic = 0; mosaic < 2; mosaic++)
   {
      VDP2REND_Reset(true);
      write_bitmap(512);
      for (line = 0; line < 4; line++)
      {
         struct VDP2Rend_LIB *lib = VDP2REND_GetLIB(line);

         memset(lib, 0, sizeof(*lib));
         /* 1.5 bitmap dots for each dot, and 1.5 bitmap rows for each line */
         lib->rv[0].dX = 1536;
         lib->rv[0].Ysp = line * 1536;
         lib->rv[0].YspStep = 1536;
         lib->rv[0].kx = 0x10000;
         lib->rv[0].ky = 0x10000;
      }
      reg(0x00, modes[m]);
      reg(0x0E, 0x00FF); /* RAMCTL: every bank has RBG0's bitmap data */
      reg(0x20, 0x1010); /* BGON: RBG0 on, color 0 is shown */
      reg(0x22, mosaic ? 0x0110 : 0); /* MZCTL: RBG0 in blocks of 2 dots */
      reg(0x2A, 0x1200); /* CHCTLB: RBG0 is a 512x256 bitmap, 256 colors */
      reg(0xFC, 0x0006); /* PRIR */

      draw_lines(4);
      wrong = 0;
      for (line = 0; line < 4; line++)
         /* The dots up to the bitmap's right edge */
         for (x = 0; x < 340; x++)
            for (r = 0; r < 2; r++)
               for (c = 0; c < 2; c++)
               {
                  const unsigned px = mosaic ? ((x & ~1U) * 6) : (x * 6 + c * 3);
                  const unsigned py = mosaic ? (line * 6) : (line * 6 + r * 3);

                  wrong += !shows(x * 2 + c, line * 2 + r, texel_color(px / 4, py / 4));
               }
      check(!wrong, mosaic ? "rotation layer: a mosaic block of RBG0 does not repeat its first dot"
                           : "rotation layer: RBG0 is not drawn between its dots and lines");
   }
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
   test_zoomed_layer();
   test_rotation_layer();

   VDP2REND_Kill();
   MDFN_Surface_Delete(surface);
   if (failures)
      return 1;
   printf("VDP2 2x rows PASS\n");
   return 0;
}
