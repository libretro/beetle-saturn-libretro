/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* backup.h - Backup memory(512KiB) cart emulation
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

#ifndef __MDFN_SS_CART_ROM_H
#define __MDFN_SS_CART_ROM_H

#include <stdint.h>
#include <boolean.h>

#include "../../mednafen-types.h"  /* MDFN_COLD */
#include <streams/file_stream.h>   /* RFILE */

#ifdef __cplusplus
extern "C" {
#endif

struct CartInfo;

/* size: the ROM's in bytes, a power of two up to 2MiB.  False, and
   nothing mapped, when the file is shorter than that. */
bool CART_ROM_Init(struct CartInfo* c, RFILE* str, uint32_t size) MDFN_COLD;

#ifdef __cplusplus
}
#endif

#endif
