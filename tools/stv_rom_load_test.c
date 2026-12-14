/* ST-V ROM loading, from a directory and straight out of a zip.
 *
 *   stv_rom_load_test write DIR      writes the ROM files to DIR
 *   stv_rom_load_test check DIR ZIP  loads them both ways
 *
 * tools/check_lockfree.py zips DIR's files in between, some stored
 * and some deflated, and both sources are also tried lending the
 * byte-interleaved file in place.  The layout has a byte-interleaved ROM and its
 * mirror, 16-bit LE and BE ROMs, and a file longer than its slot.
 * The whole cart must read back through CART_STV_PeekROM as the files'
 * bytes in the layout's order, and 0xFF everywhere else, both ways. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <streams/file_stream.h>

#include "../zip_reader.h"
#include "../mednafen/ss/db.h"
#include "../mednafen/ss/cart.h"
#include "../mednafen/ss/cart/stv.h"

bool stv_zip_read_rom(void *ctx, const char *fname, uint8_t *dst, uint32_t size);
const uint8_t *stv_zip_view_rom(void *ctx, const char *fname, uint32_t size, void **hold);

static const struct STVGameInfo stv_test_game =
{
   "ST-V load test", 0, 0, 0, 0, false,
   {
      { 0x0000001, 0x0010000, STV_MAP_BYTE, "prg.13" },
      { 0x0200001, 0x0010000, STV_MAP_BYTE, "prg.13" },
      { 0x0400000, 0x0020000, STV_MAP_16LE, "le.2" },
      { 0x0800000, 0x0020000, STV_MAP_16BE, "be.3" },
      { 0x0C00000, 0x0010000, STV_MAP_16LE, "long.4" },
   }
};

/* The file a slot's name stands for: its length and its bytes. */
static uint32_t stv_test_file_len(unsigned n)
{
   return n == 4 ? 0x18000 : stv_test_game.rom_layout[n].size;
}

static uint8_t stv_test_byte(unsigned n, uint32_t k)
{
   return (uint8_t)((k * 13 + n * 71) ^ (k >> 9) ^ (k >> 3));
}

static unsigned stv_test_file_of(unsigned slot)
{
   return slot == 1 ? 0 : slot;
}

static int stv_test_write(const char *dir)
{
   static const unsigned files[] = { 0, 2, 3, 4 };
   unsigned f;
   for (f = 0; f < sizeof(files) / sizeof(files[0]); f++)
   {
      const unsigned n   = files[f];
      const uint32_t len = stv_test_file_len(n);
      uint8_t       *buf = (uint8_t*)malloc(len);
      char           path[1024];
      RFILE         *fp;
      uint32_t       k;

      for (k = 0; k < len; k++)
         buf[k] = stv_test_byte(n, k);
      snprintf(path, sizeof(path), "%s/%s", dir, stv_test_game.rom_layout[n].fname);
      fp = filestream_open(path, RETRO_VFS_FILE_ACCESS_WRITE, RETRO_VFS_FILE_ACCESS_HINT_NONE);
      if (!fp || filestream_write(fp, buf, len) != (int64_t)len)
         return 2;
      filestream_close(fp);
      free(buf);
   }
   return 0;
}

static int stv_test_check(const struct STVROMSource *src, const char *how)
{
   struct CartInfo cart;
   uint8_t        *exp;
   unsigned        slot;
   uint32_t        A;

   /* The whole cart as its ROM should read, byte-addressed big-endian:
    * 0xFF wherever no slot writes. */
   if (!(exp = (uint8_t*)malloc(0x3000000)))
      return 6;
   memset(exp, 0xFF, 0x3000000);
   for (slot = 0; slot < 5; slot++)
   {
      const struct STVROMLayout *rle = &stv_test_game.rom_layout[slot];
      const unsigned             n   = stv_test_file_of(slot);
      uint32_t                   k;

      for (k = 0; k < rle->size; k++)
      {
         if (rle->map == STV_MAP_BYTE)
            A = rle->offset + (k << 1);
         else if (rle->map == STV_MAP_16LE)
            A = rle->offset + (k ^ 1);
         else
            A = rle->offset + k;
         exp[A] = stv_test_byte(n, k);
      }
   }

   memset(&cart, 0, sizeof(cart));
   if (!CART_STV_Init(&cart, src, "prg.13", &stv_test_game))
   {
      printf("stv_rom_load_test: %s: load failed\n", how);
      free(exp);
      return 3;
   }
   for (A = 0; A < 0x3000000; A++)
   {
      if (CART_STV_PeekROM(A) != exp[A])
      {
         printf("stv_rom_load_test: %s: byte 0x%07X is 0x%02X, not 0x%02X\n",
               how, (unsigned)A, CART_STV_PeekROM(A), exp[A]);
         cart.Kill();
         free(exp);
         return 4;
      }
   }
   cart.Kill();
   free(exp);
   return 0;
}

int main(int argc, char **argv)
{
   struct STVROMSource src;
   zip_archive         za;
   int                 r;

   if (argc == 3 && !strcmp(argv[1], "write"))
      return stv_test_write(argv[2]);
   if (argc != 4 || strcmp(argv[1], "check"))
      return 1;

   /* Each source read whole, then with the byte-interleaved file lent
    * in place: mapped from the directory, stored in the zip. */
   memset(&src, 0, sizeof(src));
   src.read_rom = CART_STV_ReadROMFromDir;
   src.ctx      = argv[2];
   if ((r = stv_test_check(&src, "directory")))
      return r;
   src.view_rom   = CART_STV_ViewROMFromDir;
   src.unview_rom = CART_STV_UnviewROMFromDir;
   {
      void          *hold = NULL;
      const uint8_t *lent = CART_STV_ViewROMFromDir(argv[2], "prg.13", 0x10000, &hold);
      if (!lent)
      {
         printf("stv_rom_load_test: the directory's prg.13 was not lent\n");
         return 7;
      }
      CART_STV_UnviewROMFromDir(argv[2], hold);
   }
   if ((r = stv_test_check(&src, "directory, lent")))
      return r;

   if (!zip_open(&za, argv[3]))
      return 5;
   memset(&src, 0, sizeof(src));
   src.read_rom = stv_zip_read_rom;
   src.ctx      = &za;
   r = stv_test_check(&src, "zip");
   if (!r)
   {
      void *hold = NULL;
      if (!stv_zip_view_rom(&za, "prg.13", 0x10000, &hold))
      {
         printf("stv_rom_load_test: the zip's stored prg.13 was not lent\n");
         zip_close(&za);
         return 8;
      }
      src.view_rom = stv_zip_view_rom;
      r = stv_test_check(&src, "zip, lent");
   }
   zip_close(&za);
   if (r)
      return r;

   printf("stv_rom_load_test: PASS\n");
   return 0;
}
