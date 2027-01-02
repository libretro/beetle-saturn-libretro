/* Holds a hardware renderer to the software renderer's picture.
 *
 *    mix_test <api> [states]
 *
 * VDP2 is put in states made of random registers, VRAM, colours and VDP1
 * rows, and draws the first lines of a frame twice: once mixed in software,
 * and once into the frame the backend lends, which the backend then draws.
 * The two pictures have to be the same in every pixel. The frames a backend
 * does not mix (interlaced, with the horizontal blend or the improved mesh,
 * and all of them below the mix tier) are shown through it and held to the
 * same. Some states have the 2x option, the Active Area display or the
 * horizontal overscan cut.
 *
 * This includes the implementation to set VDP2's state directly. Link the
 * other core objects, excluding vdp2_render.o, and a host (host.h).
 */
#include "../../mednafen/ss/vdp2_render.c"
#include <stdio.h>

#include "host.h"

enum { VDP2_CRAM = 0x100000, VDP2_REGS = 0x180000, LINES = 24, ROWS = LINES * 2 };

static MDFN_Surface *surface;
static int32_t widths[576];
static uint64_t rs;
static uint16_t regs[0x90];

static uint32_t rnd(void)
{
   rs ^= rs << 13;
   rs ^= rs >> 7;
   rs ^= rs << 17;
   return (uint32_t)(rs >> 16);
}

static void reg(uint32_t offset, uint16_t value)
{
   regs[offset >> 1] = value;
   VDP2REND_Write16_DB(VDP2_REGS + offset, value);
}

static void setup(unsigned seed, bool interlaced)
{
   unsigned i, line, kind;

   rs = 0x9E3779B97F4A7C15ull * (seed + 1);

   VDP2REND_Reset(true);
   kind = rnd() % 3;
   for (i = 0; i < 0x40000; i++)
      VDP2REND_Write16_DB(i * 2, kind == 0 ? (uint16_t)rnd() : kind == 1 ? (uint16_t)((i >> 3) * 0x1357 + (i & 7)) : (uint16_t)(rnd() & 0x0FFF));
   for (i = 0; i < 0x800; i++)
      VDP2REND_Write16_DB(VDP2_CRAM + i * 2, (uint16_t)rnd());
   for (i = 0; i < 0x120; i += 2)
      reg(i, (uint16_t)rnd());

   reg(0x00, (uint16_t)(0x8000 | (rnd() & 0x30) | ((rnd() % 8) ? (rnd() & 0x3) : (rnd() & 0x7)) | (interlaced ? 0x00C0 : 0)));
   if (rnd() & 1)
   {
      for (i = 0x10; i < 0x20; i += 2)
         reg(i, (uint16_t)((rnd() & 0x7777) | ((rnd() % 4) ? 0 : 0xF000)));
   }
   if (rnd() % 4)
      reg(0x22, 0);                        /* MZCTL: no mosaic */
   if (rnd() % 3)
      reg(0xEC, regs[0xEC >> 1] & 0x0FFF); /* CCCTL: no gradation, no extended colour calculation */

   for (line = 0; line < LINES; line++)
   {
      struct VDP2Rend_LIB *lib = VDP2REND_GetLIB(line);

      memset(lib, 0, sizeof(*lib));
      for (i = 0; i < 2; i++)
      {
         struct VDP2Rend_RotVars *r = &lib->rv[i];

         r->Xsp = rnd() & 0xFFFFFF;
         r->Ysp = rnd() & 0xFFFFFF;
         r->Xp  = rnd() & 0xFFFFF;
         r->Yp  = rnd() & 0xFFFFF;
         r->dX  = 1024 + (rnd() % 512) - 256;
         r->dY  = (rnd() % 512) - 256;
         r->kx  = 0x10000 + (int32_t)(rnd() % 0x8000) - 0x4000;
         r->ky  = 0x10000 + (int32_t)(rnd() % 0x8000) - 0x4000;
         r->KAstAccum = rnd() & 0xFFFFF;
         r->DKAx      = rnd() & 0x3FF;
         r->XspStep   = (int32_t)(rnd() % 2048) - 1024;
         r->YspStep   = (int32_t)(rnd() % 2048);
         r->KAstStep  = rnd() & 0x7FF;
      }
      lib->win_ymet[0] = rnd() & 1;
      lib->win_ymet[1] = rnd() & 1;
      lib->vdp1_hires8 = lib->vdp1_alt_hires8 = !(rnd() % 8);
      for (i = 0; i < 352; i++)
         lib->vdp1_line[i] = (rnd() % 4) ? 0 : (uint16_t)rnd();
      lib->vdp1_up_valid = rnd() & 1;
      for (i = 0; i < 704; i++)
      {
         lib->vdp1_up[0][i] = (rnd() % 4) ? 0 : (uint16_t)rnd();
         lib->vdp1_up[1][i] = (rnd() % 4) ? lib->vdp1_up[0][i] : (uint16_t)rnd();
      }
   }
}

/* Draws the first lines of a frame. Returns whether the frame was filled. */
static int32_t rect_x;

static bool draw(const rhi_frame_t *frame, int field)
{
   EmulateSpecStruct spec;
   unsigned line;

   memset(&spec, 0, sizeof(spec));
   spec.surface    = surface;
   spec.LineWidths = widths;
   spec.RhiFrame   = frame;
   VDP2REND_StartFrame(&spec, false, field);
   for (line = 0; line < LINES; line++)
      VDP2REND_DrawLine((int)line, line, field > 0, true);
   VDP2REND_EndFrame();
   rect_x = spec.DisplayRect.x;
   return spec.RhiMixed;
}

int main(int argc, char **argv)
{
   const char *api = (argc > 1) ? argv[1] : "gl";
   const unsigned states = (argc > 2) ? (unsigned)atoi(argv[2]) : 300;
   static uint32_t reference[ROWS][704];
   const rhi_backend_t *backend;
   unsigned seed, mixed = 0, shown = 0, failed = 0, x, y;

   surface = MDFN_Surface_New(704, 576, 704);
   if (!surface || !VDP2REND_Init(false, 0))
      return 2;

   if (!host_open(api))
   {
      fprintf(stderr, "mix_test: no %s here\n", api);
      return 2;
   }
   backend = rhi_select(!strcmp(api, "vulkan") ? "vulkan" : "opengl", host_environment, host_log);
   if (!backend || !backend->setup(host_environment, NULL, NULL) || !backend->reset(host_environment, host_log))
   {
      fprintf(stderr, "mix_test: the %s renderer does not start\n", api);
      return 1;
   }

   for (seed = 0; seed < states; seed++)
   {
      const bool interlaced = (seed % 11) == 10;
      const rhi_frame_t *frame;
      const uint32_t *picture;
      rhi_present_t present;
      unsigned wrong = 0, fx = 0, fy = 0;
      bool filled;

      ShowHOverscan     = (seed % 5) != 4;
      DoHBlend          = (seed % 13) == 12;
      VDP1_MeshImproved = (seed % 17) == 16;
      VDP2REND_SetUpscale((seed % 3) == 0);
      VDP2REND_SetActiveArea((seed % 7) == 6);

      /* In software. A frame's first line starts from what the frame before
       * left, so each picture is the second frame of its state. */
      setup(seed, interlaced);
      draw(NULL, interlaced ? 0 : -1);
      memset(surface->pixels, 0, (size_t)surface->pitchinpix * 576 * sizeof(uint32_t));
      draw(NULL, interlaced ? 0 : -1);
      for (y = 0; y < ROWS; y++)
         memcpy(reference[y], surface->pixels + y * surface->pitchinpix, sizeof(reference[y]));

      /* Through the backend */
      setup(seed, interlaced);
      draw(NULL, interlaced ? 0 : -1);
      memset(surface->pixels, 0, (size_t)surface->pitchinpix * 576 * sizeof(uint32_t));
      frame  = backend->frame_begin();
      filled = draw(frame, interlaced ? 0 : -1);
      if (filled != (frame && !interlaced && !DoHBlend && !VDP1_MeshImproved))
      {
         fprintf(stderr, "mix_test: state %u: the frame was %s\n", seed, filled ? "filled" : "not filled");
         failed++;
         continue;
      }

      /* Some of them from a pixel inside the picture on */
      present.pixels = filled ? NULL : surface->pixels;
      present.origin = (seed % 4 == 3) ? RHI_PACK(6, 3) : RHI_PACK(0, 0);
      present.size   = RHI_PACK(704 - RHI_X(present.origin) * 2, ROWS - RHI_Y(present.origin));
      backend->present(&present);
      picture = host_read(RHI_X(present.size), RHI_Y(present.size));
      if (!picture)
         return 2;

      /* A row's pixels are the frontend's as far as the row's width says. The
       * software renderer leaves the ones after them as they were. */
      for (y = 0; y < RHI_Y(present.size); y++)
         for (x = 0; x < RHI_X(present.size) && (int32_t)(x + RHI_X(present.origin)) < rect_x + widths[y + RHI_Y(present.origin)]; x++)
         {
            const uint32_t a = reference[y + RHI_Y(present.origin)][x + RHI_X(present.origin)];
            const uint32_t b = picture[y * RHI_X(present.size) + x];

            if ((a ^ b) & 0xFFFFFF)
            {
               if (!wrong)
               {
                  fx = x + RHI_X(present.origin);
                  fy = y + RHI_Y(present.origin);
               }
               wrong++;
            }
         }

      if (wrong)
      {
         if (failed < 8)
            fprintf(stderr, "mix_test: state %u (%s): %u pixels differ, the first at %u,%u: %06x, not %06x; TVMD %04x BGON %04x CCCTL %04x SPCTL %04x\n",
                  seed, filled ? "mixed" : "shown", wrong, fx, fy,
                  (unsigned)(picture[(fy - RHI_Y(present.origin)) * RHI_X(present.size) + fx - RHI_X(present.origin)] & 0xFFFFFF),
                  (unsigned)(reference[fy][fx] & 0xFFFFFF), regs[0], regs[0x20 >> 1], regs[0xEC >> 1], regs[0xE0 >> 1]);
         failed++;
      }
      if (filled)
         mixed++;
      else
         shown++;
   }

   if ((backend->caps() & RHI_CAP_MIX) ? !mixed : mixed)
   {
      fprintf(stderr, "mix_test: %u frames were mixed\n", mixed);
      failed++;
   }

   backend->destroy();
   host_close();
   VDP2REND_Kill();
   MDFN_Surface_Delete(surface);

   if (failed)
      return 1;
   printf("RHI %s PASS: %u frames mixed and %u shown, every pixel the software renderer's\n", api, mixed, shown);
   return 0;
}
