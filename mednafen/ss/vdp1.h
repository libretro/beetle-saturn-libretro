/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* vdp1.h:
**  Copyright (C) 2015-2019 Mednafen Team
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

#ifndef __MDFN_SS_VDP1_H
#define __MDFN_SS_VDP1_H

#include <stdint.h>
#include <boolean.h>

#include <retro_inline.h>
#include "../mednafen-types.h"
#include "../state.h"

/* Formerly `namespace VDP1`. Converted to C: the namespace is removed
   and every exported symbol gets a VDP1_ prefix. sscpu_timestamp_t
   is defined in the no longer used ss.h as `typedef int32_t
   sscpu_timestamp_t;` -- mirror that here rather than pulling in
   ss.h. */
#ifndef SS_SSCPU_TIMESTAMP_T_DEFINED
#define SS_SSCPU_TIMESTAMP_T_DEFINED
typedef int32_t sscpu_timestamp_t;
#endif

#ifdef __cplusplus
extern "C" {
#endif

void VDP1_Init(void) MDFN_COLD;
void VDP1_Kill(void) MDFN_COLD;
void VDP1_StateAction(StateMem* sm, const unsigned load, const bool data_only) MDFN_COLD;

void VDP1_Reset(bool powering_up) MDFN_COLD;

sscpu_timestamp_t VDP1_Update(sscpu_timestamp_t timestamp);
void VDP1_AdjustTS(const int32_t delta);

MDFN_FASTCALL void VDP1_Write_CheckDrawSlowdown(uint32_t A, sscpu_timestamp_t time_thing) MDFN_HOT;
MDFN_FASTCALL void VDP1_Read_CheckDrawSlowdown(uint32_t A, sscpu_timestamp_t time_thing) MDFN_HOT;
MDFN_FASTCALL void VDP1_Write8_DB(uint32_t A, uint16_t DB) MDFN_HOT;
MDFN_FASTCALL void VDP1_Write16_DB(uint32_t A, uint16_t DB) MDFN_HOT;
MDFN_FASTCALL uint16_t VDP1_Read16_DB(uint32_t A) MDFN_HOT;

void VDP1_SetHBVB(const sscpu_timestamp_t event_timestamp, const bool new_hb_status, const bool new_vb_status);

/* If up_valid is set on return, up_buf has the line's two 2x rows, 704 words apart. */
bool VDP1_GetLine(const int line, uint16_t* buf, uint16_t* mesh_buf, uint16_t* alt_buf, uint16_t* alt_mesh_buf, bool* alt_valid, uint16_t* up_buf, bool* up_valid, unsigned w, uint32_t rot_x, uint32_t rot_y, uint32_t rot_xinc, uint32_t rot_yinc);

/* Turns VDP1's 2x drawing on or off. Call it from the emulation thread. */
void VDP1_SetUpscale(const bool enabled) MDFN_COLD;

/* Toggle the "improved mesh transparency" mode for VDP1 mesh-bit
   primitives (mode bit 8 / MSH). When false (default), mesh
   primitives use the hardware-accurate (x ^ y) & 1 stipple, which
   looks like a visible checker pattern on a flat-panel display.
   When true, mesh primitives instead get routed to a parallel side-
   buffer (MeshFB) and VDP2's MixIt path blends them 50% over the
   final composited surface -- a CPU port of Kronos's GL "improved
   mesh" mechanism (outMeshSurface side-buffer + composite-time
   blend).

   Setter is called from the libretro option-update path on the
   emulator main thread; the same thread runs SH-2 / VDP1
   rasterisation, so no synchronisation is needed. */
void VDP1_SetMeshImproved(bool improved) MDFN_COLD;

/* Enable capture of the complementary VDP1 double-interlace field for
   progressive output.  This follows VDP2's current output mode and TVMD
   interlace setting, so it can change while emulation is running. */
void VDP1_SetAltFieldCapture(bool enabled);

/* "Improved mesh transparency" toggle storage (libretro core
   option). Defined in vdp1.c; read directly by vdp2_render. */
MDFN_HIDE extern bool VDP1_MeshImproved;

/*
**
**
*/

MDFN_HIDE extern uint16_t VDP1_VRAM[0x40000];
MDFN_HIDE extern uint16_t VDP1_FB[2][0x20000];
MDFN_HIDE extern uint16_t VDP1_AltFB[2][0x20000];

#ifdef __cplusplus
}
#endif

#endif
