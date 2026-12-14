/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* stv.h - ST-V cart emulation
**  Copyright (C) 2022 Mednafen Team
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

#ifndef __MDFN_SS_CART_STV_H
#define __MDFN_SS_CART_STV_H

#include <stdint.h>
#include <boolean.h>

#include "../../mednafen-types.h"   /* MDFN_COLD */

#ifdef __cplusplus
extern "C" {
#endif

struct CartInfo;
struct STVGameInfo;

struct STVROMSource;

// libretro-fork adaptation of upstream Mednafen's CART_STV_Init.
//
// Upstream opens sibling ROM image files through its VirtualFS (ZIP
// archives included).  Here `rom_src` reads them: from a directory
// (CART_STV_ReadROMFromDir) or straight out of a .zip (libretro.c), each
// file read in place into the cart's ROM where its layout allows.
//
// `main_fname`: filename of the ROM the user actually loaded, for context.
// `sgi`:        STVGameInfo entry returned by DB_LookupSTV.
//
// Returns true on success, false on I/O error (short read, missing
// sibling file, etc.); CartInfo's resources are cleaned up on the
// failure path before returning.
bool CART_STV_Init(struct CartInfo* c, const struct STVROMSource* rom_src, const char* main_fname, const struct STVGameInfo* sgi) MDFN_COLD;

// STVROMSource reader for ROM files in a directory: `dir` is the
// directory's path, a trailing slash allowed.
bool CART_STV_ReadROMFromDir(void* dir, const char* fname, uint8_t* dst, uint32_t size) MDFN_COLD;
// view_rom / unview_rom for the same: the file's mapping, where it can
// be mapped.
const uint8_t* CART_STV_ViewROMFromDir(void* dir, const char* fname, uint32_t size, void** hold) MDFN_COLD;
void CART_STV_UnviewROMFromDir(void* dir, void* hold) MDFN_COLD;

// Peek a byte from STV ROM, byte-addressed.  Used by stvio.c's InitEEPROM
// to read the game's onboard ROM header for cabinet detection.
uint8_t CART_STV_PeekROM(uint32_t A);

#ifdef __cplusplus
}
#endif

#endif
