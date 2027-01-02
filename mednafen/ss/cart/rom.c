/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* rom.c - ROM cart emulation
**  Copyright (C) 2016-2017 Mednafen Team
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

/* Converted from cart/rom.cpp. The original had no C++ constructs
   beyond its includes; the conversion is just the include trim and
   the c->CS01_SetRW8W16 member call becoming a free-function call. */

#include <stdint.h>
#include <boolean.h>

#include <streams/file_stream.h>

#include "../../mednafen-types.h"   /* MDFN_HOT */
#include "../cart.h"
#include "rom.h"

/* SS_SetPhysMemMap is defined in ss.c; its declaration lives in
   ss.h (uses SH7095 struct), so it should not be included
   here. Mirror the prototype -- the trailing is_writeable argument
   had a C++ default of false, dropped here, so callers pass it
   explicitly. */
void SS_SetPhysMemMap(uint32_t Astart, uint32_t Aend, uint16_t *ptr, uint32_t length, bool is_writeable);

static uint16_t ROM[0x100000];

/* One reader a ROM size, each with its mask a constant, so a read
   loads nothing but the ROM's word. */
static MDFN_HOT void ROM_Read_2M(uint32_t A, uint16_t *DB)
{
   /* TODO: Check mirroring. */
   *DB = *(uint16_t*)((uint8_t*)ROM + (A & 0x1FFFFE));
}

static MDFN_HOT void ROM_Read_512K(uint32_t A, uint16_t *DB)
{
   *DB = *(uint16_t*)((uint8_t*)ROM + (A & 0x07FFFE));
}

bool CART_ROM_Init(struct CartInfo *c, RFILE *str, uint32_t size)
{
   unsigned i;

   if(size != 0x80000 && size != 0x200000)
      return false;

   /* A file shorter than the ROM is not the ROM: the slot is left
    * as it was rather than mapped with part of a file, or with what
    * a cart loaded before it left in the buffer. */
   if(filestream_read(str, ROM, size) != (int64_t)size)
      return false;

   for(i = 0; i < size / 2; i++)
   {
      /* MDFN_de16msb<true> folded: aligned BE 16-bit decode.
       * On MSB_FIRST host: ROM[i] = ROM[i] (no-op). On LE host:
       * byteswap each ROM[i] to convert BE-on-disk to host-endian. */
#ifndef MSB_FIRST
      ROM[i] = (uint16_t)((ROM[i] << 8) | (ROM[i] >> 8));
#endif
   }

   SS_SetPhysMemMap(0x02000000, 0x03FFFFFF, ROM, size, false);
   CartInfo_CS01_SetRW8W16(c, 0x02000000, 0x03FFFFFF,
         (size == 0x80000) ? ROM_Read_512K : ROM_Read_2M, NULL, NULL);
   return true;
}
