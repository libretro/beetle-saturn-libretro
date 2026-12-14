/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* cdb.c - CD Block Emulation
**  Copyright (C) 2016-2021 Mednafen Team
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

/*
 Finicky games:
	Astal
		Play and Seek command nuances.

	Batman Forever
		Seek delay must be high enough, or glitchy batmobile.

	BIOS CD-DA Player
		Play and Seek command nuances; test versions for both Japan
		and North America.

	Break Point
		Aborts out to BIOS CD player screen if CDB ever reports
		PLAY status for a 1-sector read.

	DJ Wars
		Same issue as Break Point.

	Dragon Force II
		When trying to skip an FMV, the game will hang until the initial
		Play command completes if the CDB in in a PAUSE state due to
		buffers being full, and the CDB fails to quickly go into BUSY
		state(due to seek start) immediately after a Reset Selector
		command frees up buffers.

	Gremlin Interactive Demo Disc
		Needs commands during disc authentication to be rejected.

	Hop Step Idol
		Similar issue to Break Point, but fails more spectacularly.

	Independence Day (USA)
		Issues 'Get CD Device Connection' command without waiting for
		the previously-issued 'Reset Selector' command to completely
		finish, expecting the returned value to not be the reset
		value.

	Jung Rhythm
		Seek delay must be high enough, or will hang when trying to
		retry a failed stage.

	Magical Drop III
		Needs resetting of 'is_cdrom' status bit to be delayed by a
		few dozen microseconds after a seek start triggered by the
		Play command.

	NBA Action
		Relies on seek to index 2+ functionality.

	Steam Heart's
		Play and Seek command nuances.  Music should resume where it
		left off after pausing and unpausing in-game.

	Tactics Ogre
		If repeat handling is wrong, will hang when trying to resume
		a suspended game.

	Taito Chase H.Q.
		Relies on seek to index 2+ functionality.

	Tenchi Muyou! Ryououki Gokuraku
		Quirks with running commands during an Init command software
		reset.

	Tennis Arena
		Probably same issue as Break Point.

	World Cup France '98
		Same issues as Dragon Force II

********************************************************************************
 Other interesting games:

	Assault Suit Leynos 2
		Reportedly has unique CD handling code; also uses Change Directory
		command fairly frequently.

	Sega Ages: After Burner 2
	Sega Ages: Fantasy Zone
	Sega Ages: OutRun
	Sega Ages: Space Harrier
		Use Put Sector Data command.
*/

// TODO: Respect auth type with COMMAND_AUTH_DEVICE.

// TODO: Test INIT 0x00 side effects(and see if it affects CD device connection)

// TODO: edc_lec_check_and_correct

// TODO: Some filesys commands(at least change dir, read file) seem to reset the saved command start and end positions(accessed via 0xFFFFFF to PLAY command) to something
// akin to 0.

// TODO: SMPC CD off/on

// TODO: Consider serializing HIRQ_PEND and HIRQ_SCDQ with command execution.

// TODO: Look into weird issue where WAIT status for Change Dir might be set to 1 slightly after CMOK IRQ is triggered...

// TODO: Test state reset on Init with SW reset.

// TODO: assert()s

// TODO: Reject all commands during disc startup?

// TODO:     for(unsigned i = 0; i < 5; i++) DT_ReadIntoFIFO();

// TODO: Auth and auth type.

// TODO: Test play command while filesys op is in progress.

#include <stdlib.h>		/* abs() in Drive_Run seek timing */

#include <libretro.h>		/* log_cb for sector-read warnings */

#include "ss.h"
#include "scu.h"
#include "sound.h"
#include "cdb.h"
#include "mpeg.h"

#include "../settings.h"	/* MDFN_GetSettingB / MDFN_GetSettingS */
#include "../general.h"	/* MDFN_MakeFName, MDFNMKF_FIRMWARE */

#include "../cdrom/CDUtility.h"
#include "../cdrom/cdromif.h"

extern retro_log_printf_t log_cb;

static void CheckBufPauseResume(void);
static void StartSeek(const uint32_t cmd_target, const uint32_t cur_play_end, const uint32_t cur_play_repeat, const uint32_t play_end_irq_type, const bool no_pickup_change);
static void ClearPendingSec(void);

enum
{
 SECLEN__FIRST = 0,

 SECLEN_2048 = 0,
 SECLEN_2336 = 1,
 SECLEN_2340 = 2,
 SECLEN_2352 = 3,

 SECLEN__LAST = 3,
};

static uint8_t GetSecLen, PutSecLen;

static uint8_t AuthDiscType;
enum
{
 COMMAND_GET_CDSTATUS	= 0x00,
 COMMAND_GET_HWINFO	= 0x01,
 COMMAND_GET_TOC	= 0x02,
 COMMAND_GET_SESSINFO	= 0x03,
 COMMAND_INIT		= 0x04,
 COMMAND_OPEN		= 0x05,
 COMMAND_END_DATAXFER	= 0x06,

 COMMAND_PLAY		= 0x10,
 COMMAND_SEEK		= 0x11,
 COMMAND_SCAN		= 0x12,

 COMMAND_GET_SUBCODE	= 0x20,

 COMMAND_SET_CDDEVCONN	= 0x30,
 COMMAND_GET_CDDEVCONN	= 0x31,
 COMMAND_GET_LASTBUFDST	= 0x32,

 COMMAND_SET_FILTRANGE	= 0x40,
 COMMAND_GET_FILTRANGE	= 0x41,
 COMMAND_SET_FILTSUBHC	= 0x42,
 COMMAND_GET_FILTSUBHC	= 0x43,
 COMMAND_SET_FILTMODE	= 0x44,
 COMMAND_GET_FILTMODE	= 0x45,
 COMMAND_SET_FILTCONN	= 0x46,
 COMMAND_GET_FILTCONN	= 0x47,
 COMMAND_RESET_SEL	= 0x48,

 COMMAND_GET_BUFSIZE	= 0x50,
 COMMAND_GET_SECNUM	= 0x51,
 COMMAND_CALC_ACTSIZE	= 0x52,
 COMMAND_GET_ACTSIZE	= 0x53,
 COMMAND_GET_SECINFO	= 0x54,
 COMMAND_EXEC_FADSRCH	= 0x55,
 COMMAND_GET_FADSRCH	= 0x56,

 COMMAND_SET_SECLEN	= 0x60,
 COMMAND_GET_SECDATA	= 0x61,
 COMMAND_DEL_SECDATA	= 0x62,
 COMMAND_GETDEL_SECDATA	= 0x63,
 COMMAND_PUT_SECDATA	= 0x64,
 COMMAND_COPY_SECDATA	= 0x65,
 COMMAND_MOVE_SECDATA	= 0x66,
 COMMAND_GET_COPYERR	= 0x67,

 COMMAND_CHANGE_DIR	= 0x70,
 COMMAND_READ_DIR	= 0x71,
 COMMAND_GET_FSSCOPE	= 0x72,
 COMMAND_GET_FINFO	= 0x73,
 COMMAND_READ_FILE	= 0x74,
 COMMAND_ABORT_FILE	= 0x75,

 COMMAND_AUTH_DEVICE	= 0xE0,
 COMMAND_GET_AUTH	= 0xE1,
 COMMAND_GET_MPEGROM	= 0xE2
};

enum
{
 STATUS_BUSY	 = 0x00,
 STATUS_PAUSE	 = 0x01,
 STATUS_STANDBY	 = 0x02,
 STATUS_PLAY	 = 0x03,
 STATUS_SEEK	 = 0x04,
 STATUS_SCAN	 = 0x05,
 STATUS_OPEN	 = 0x06,
 STATUS_NODISC	 = 0x07,
 STATUS_RETRY	 = 0x08,
 STATUS_ERROR	 = 0x09,
 STATUS_FATAL	 = 0x0A,

 //
 STATUS_PERIODIC = 0x20,
 STATUS_DTREQ	 = 0x40,
 STATUS_WAIT	 = 0x80,

 //
 STATUS_REJECTED = 0xFF
};

enum
{
 HIRQ_CMOK = 0x0001,	// command ok?
 HIRQ_DRDY = 0x0002,	// data transfer ready
 HIRQ_CSCT = 0x0004,	// 1 sector read complete?
 HIRQ_BFUL = 0x0008,	// buffer full
 HIRQ_PEND = 0x0010,	// play end (FIXME: Status must indicate a "Pause" state at the time this is triggered)
 HIRQ_DCHG = 0x0020,	// disc change
 HIRQ_ESEL = 0x0040,	// end of selector something?
 HIRQ_EHST = 0x0080,	// end of host I/O?
 HIRQ_ECPY = 0x0100,	// end of copy/move
 HIRQ_EFLS = 0x0200,	// end of filesystem something?
 HIRQ_SCDQ = 0x0400,	// Sub-channel Q update complete?

 HIRQ_MPED = 0x0800,
 HIRQ_MPCM = 0x1000,
 HIRQ_MPST = 0x2000
};
static uint16_t HIRQ, HIRQ_Mask;
static uint16_t CData[4];
static uint16_t Results[4];
static bool CommandPending;
static uint16_t SWResetHIRQDeferred;
static bool SWResetPending;
static uint8_t ResetSelPending;

static uint8_t CDDevConn;
static uint8_t LastBufDest;

enum { NumBuffers = 0xC8 };
static struct BufferT
{
 uint8_t Data[2352];
 uint8_t Prev;
 uint8_t Next;
} Buffers[NumBuffers];

/* MODE_SEL_X / MODE_INIT lived inside `struct FilterS` as an
 * anonymous enum in the C++ form (accessed as FilterS::MODE_SEL_X).
 * Hoisted to file scope for the C conversion -- C scopes anonymous
 * enums in struct bodies to the enclosing scope anyway, but the
 * empty enum declaration inside the struct generates a "declaration
 * does not declare anything" warning.  Same values, file-scope
 * named-enum form. */
enum
{
 MODE_SEL_FILE    = 0x01,
 MODE_SEL_CHANNEL = 0x02,
 MODE_SEL_SUBMODE = 0x04,
 MODE_SEL_CINFO   = 0x08,
 MODE_SEL_SHREV   = 0x10,	/* Reverse sub-header conditions */
 MODE_SEL_FADR	  = 0x40,
 MODE_INIT	  = 0x80
};

static struct FilterS
{
 uint8_t Mode;
 uint8_t TrueConn;
 uint8_t FalseConn;
 //
 uint32_t FAD;
 uint32_t Range;

 uint8_t Channel;
 uint8_t File;

 uint8_t SubMode;
 uint8_t SubModeMask;

 uint8_t CInfo;
 uint8_t CInfoMask;
} Filters[0x18];

static struct
{
 uint8_t FirstBuf;
 uint8_t LastBuf;
 uint8_t Count;
} Partitions[0x18];

static uint8_t FirstFreeBuf;
static uint8_t FreeBufferCount;

static struct
{
 uint32_t fad;
 uint16_t spos;
 uint8_t pnum;
} FADSearch;

static uint32_t CalcedActualSize;
//
//
//
//
//
static bool TrayOpen;
static CDIF* Cur_CDIF;
static TOC toc;
static sscpu_timestamp_t lastts;
static int32_t CommandPhase;
//static bool CommandYield;
static int64_t CommandClockCounter;
static uint32_t CDB_ClockRatio;

static struct
{
 uint8_t Command;
 uint16_t CD[4];
} CTR;

static struct
{
 bool Active;
 bool Writing;
 bool NeedBufFree;

 unsigned CurBufIndex;
 unsigned BufCount;

 unsigned InBufOffs;
 unsigned InBufCounter;

 unsigned TotalCounter;

 uint8_t FNum;

 uint16_t FIFO[6];
 uint8_t FIFO_RP;
 uint8_t FIFO_WP;
 uint8_t FIFO_In;

 uint8_t BufList[NumBuffers];
} DT;

static uint16_t StandbyTime;
static uint8_t ECCEnable;
static uint8_t RetryCount;

static bool ResultsRead;

static int32_t SeekIndexPhase;
static uint32_t CurSector;
static int32_t DrivePhase;

enum
{
 DRIVEPHASE_STOPPED = 0,
 DRIVEPHASE_PLAY,

 DRIVEPHASE_SEEK_START3,
 DRIVEPHASE_SEEK,
 DRIVEPHASE_SCAN,

 DRIVEPHASE_EJECTED0,
 DRIVEPHASE_EJECTED1,
 DRIVEPHASE_EJECTED_WAITING,
 DRIVEPHASE_STARTUP,

 DRIVEPHASE_RESETTING,

 DRIVEPHASE_SEEK_START1,
 DRIVEPHASE_SEEK_START2,

 DRIVEPHASE_PAUSE
};
static int64_t DriveCounter;
static int64_t PeriodicIdleCounter;
/* PeriodicIdleCounter_Reload was a typed enum (C++ syntax); the
 * value (187065 << 32) overflows a plain int so plain `enum { }` won't
 * hold it.  #define preserves the constant-expression character it
 * had before, which the four assignment sites still need. */
#define PeriodicIdleCounter_Reload ((int64_t)187065 << 32)

static int32_t PauseCounter;
static bool PlaySectorProcessed;
static uint8_t PlayRepeatCounter;
static uint8_t CurPlayRepeat;

static uint32_t CurPlayStart;
static uint32_t CurPlayEnd;
static uint32_t PlayEndIRQType;
//static uint32_t PlayEndIRQPending;

static uint32_t PlayCmdStartPos, PlayCmdEndPos;
static uint8_t PlayCmdRepCnt;

static int8_t ScanMode;
static uint8_t ScanCounter;

enum { CDDABuf_PrefillCount = 4 };
enum { CDDABuf_MaxCount = 4 + 588 + 4 };
static uint16_t CDDABuf[CDDABuf_MaxCount][2];
static uint32_t CDDABuf_RP, CDDABuf_WP;
static uint32_t CDDABuf_Count;

static uint8_t SecPreBuf[2352 + 96];
static int SecPreBuf_In;

static uint8_t TOC_Buffer[(99 + 3) * 4];

static struct
{
 uint8_t status;
 uint32_t fad;
 uint32_t rel_fad;
 uint8_t ctrl_adr;
 uint8_t idx;
 uint8_t tno;

 bool is_cdrom;
 uint8_t repcount;
} CurPosInfo;

// Higher-level:
static uint8_t SubCodeQBuf[10];
static uint8_t SubCodeRWBuf[24];

// SubQBuf for ADR=1 only for now.
static uint8_t SubQBuf[0xC];
static uint8_t SubQBuf_Safe[0xC];
static bool SubQBuf_Safe_Valid;

static bool DecodeSubQ(uint8_t *subpw)
{
 uint8_t tmp_q[0xC];

 memset(tmp_q, 0, 0xC);

 for(int i = 0; i < 96; i++)
  tmp_q[i >> 3] |= ((subpw[i] & 0x40) >> 6) << (7 - (i & 7));

 if((tmp_q[0] & 0xF) == 1)
 {
  memcpy(SubQBuf, tmp_q, 0xC);

  if(subq_check_checksum(tmp_q))
  {
   memcpy(SubQBuf_Safe, tmp_q, 0xC);
   SubQBuf_Safe_Valid = true;
   return(true);
  }
 }

 return(false);
}

static void ResetBuffers(void)
{
 Buffers[0].Prev = 0xFF;
 Buffers[0].Next = 1;
 for(unsigned i = 1; i < (NumBuffers - 1); i++)
 {
  Buffers[i].Prev = i - 1;
  Buffers[i].Next = i + 1;
 }
 Buffers[NumBuffers - 1].Prev = NumBuffers - 1 - 1;
 Buffers[NumBuffers - 1].Next = 0xFF;

 FirstFreeBuf = 0;
 FreeBufferCount = NumBuffers;

 for(unsigned i = 0; i < 0x18; i++)
 {
  Partitions[i].FirstBuf = 0xFF;
  Partitions[i].LastBuf = 0xFF;
  Partitions[i].Count = 0;
 }
}

static void Filter_ResetCond(const unsigned fnum)
{
 struct FilterS *f = &Filters[fnum];

 f->Mode = 0;

 f->FAD = 0;
 f->Range = 0;

 f->Channel = 0;
 f->File = 0;

 f->SubMode = 0;
 f->SubModeMask = 0;

 f->CInfo = 0;
 f->CInfoMask = 0;
}

static uint8_t Buffer_Allocate(const bool zero_clear)
{
 const unsigned bfsidx = FirstFreeBuf;
 assert(bfsidx != 0xFF && FreeBufferCount > 0);

 if(zero_clear)
  memset(Buffers[bfsidx].Data, 0x00, sizeof(Buffers[bfsidx].Data));

 if(Buffers[bfsidx].Prev == 0xFF)
  FirstFreeBuf = Buffers[bfsidx].Next;
 else
  Buffers[Buffers[bfsidx].Prev].Next = Buffers[bfsidx].Next;

 if(Buffers[bfsidx].Next == 0xFF)
 {

 }
 else
  Buffers[Buffers[bfsidx].Next].Prev = Buffers[bfsidx].Prev;

 FreeBufferCount--;

 //
 Buffers[bfsidx].Prev = 0xFF;
 Buffers[bfsidx].Next = 0xFF;
 //

 return bfsidx;
}

// Must not alter "Data" member, as it may be used while "free"'d.
static void Buffer_Free(const uint8_t bfsidx)
{
 assert((FirstFreeBuf == 0xFF && FreeBufferCount == 0) || (FirstFreeBuf != 0xFF && FreeBufferCount > 0));
 assert(Buffers[bfsidx].Next == 0xFF && Buffers[bfsidx].Prev == 0xFF);

 Buffers[bfsidx].Prev = 0xFF;
 Buffers[bfsidx].Next = FirstFreeBuf;

 if(FirstFreeBuf != 0xFF)
 {
  assert(Buffers[FirstFreeBuf].Prev == 0xFF);
  Buffers[FirstFreeBuf].Prev = bfsidx;
 }

 FreeBufferCount++;
 FirstFreeBuf = bfsidx;
}

static void Partition_LinkBuffer(const unsigned pnum, const unsigned bfsidx)
{
 assert(Buffers[bfsidx].Next == 0xFF && Buffers[bfsidx].Prev == 0xFF);

 Buffers[bfsidx].Next = 0xFF;

 if(Partitions[pnum].FirstBuf == 0xFF)
 {
  assert(Partitions[pnum].LastBuf == 0xFF);
  Partitions[pnum].FirstBuf = bfsidx;
  Partitions[pnum].LastBuf = bfsidx;
  Buffers[bfsidx].Prev = 0xFF;
 }
 else
 {
  assert(Partitions[pnum].LastBuf != 0xFF);
  Buffers[Partitions[pnum].LastBuf].Next = bfsidx;
  Buffers[bfsidx].Prev = Partitions[pnum].LastBuf;
 }

 Partitions[pnum].LastBuf = bfsidx;
 Partitions[pnum].Count++;
}

static int Partition_GetBuffer(unsigned pnum, unsigned rbi)
{
 for(unsigned ii = Partitions[pnum].FirstBuf; ii != 0xFF; ii = Buffers[ii].Next)
 {
  if(!rbi)
   return ii;

  rbi--;
 }

 return -1;
}

// Must not alter "Data" member, as it may be used while unlinked.
static void Partition_UnlinkBuffer(unsigned pnum, unsigned bfsidx)
{
 assert(Partitions[pnum].Count > 0);

 Partitions[pnum].Count--;

 if(Buffers[bfsidx].Prev == 0xFF)
 {
  assert(Partitions[pnum].FirstBuf == bfsidx);
  Partitions[pnum].FirstBuf = Buffers[bfsidx].Next;
 }
 else
 {
  assert(Partitions[pnum].FirstBuf != bfsidx);
  Buffers[Buffers[bfsidx].Prev].Next = Buffers[bfsidx].Next;
 }

 if(Buffers[bfsidx].Next == 0xFF)
 {
  assert(Partitions[pnum].LastBuf == bfsidx);
  Partitions[pnum].LastBuf = Buffers[bfsidx].Prev;
 }
 else
 {
  assert(Partitions[pnum].LastBuf != bfsidx);
  Buffers[Buffers[bfsidx].Next].Prev = Buffers[bfsidx].Prev;
 }

 //
 Buffers[bfsidx].Prev = 0xFF;
 Buffers[bfsidx].Next = 0xFF;
}

static void SetCDDeviceConn(const uint8_t fnum)
{
 for(unsigned fs = 0; fs < 0x18; fs++)
  if(Filters[fs].FalseConn == fnum)
   Filters[fs].FalseConn = 0xFF;

 CDDevConn = fnum;
}

static void Filter_SetRange(const uint8_t fnum, const uint32_t fad, const uint32_t range)
{
 Filters[fnum].FAD = fad;
 Filters[fnum].Range = range;
}

static void Filter_SetTrueConn(const uint8_t fnum, const uint8_t tconn)
{
 Filters[fnum].TrueConn = tconn;
}

static void Filter_DisconnectInput(const uint8_t fnum)
{
 if(fnum == 0xFF)
  return;

 if(CDDevConn == fnum)
  CDDevConn = 0xFF;

 for(unsigned fs = 0; fs < 0x18; fs++)
 {
  if(Filters[fs].FalseConn == fnum)
   Filters[fs].FalseConn = 0xFF;
 }
}

static void Filter_SetFalseConn(const uint8_t fnum, const uint8_t fconn)
{
 Filter_DisconnectInput(fconn);
 Filters[fnum].FalseConn = fconn;
}

static void Partition_Clear(const unsigned pnum)
{
 while(Partitions[pnum].Count > 0)
 {
  const unsigned bfi = Partitions[pnum].FirstBuf;

  Partition_UnlinkBuffer(pnum, bfi);
  Buffer_Free(bfi);
 }
}

//
//
//
//
//
static struct FileInfoS
{
 uint8_t fad_be[4];
 uint8_t size_be[4];

 /* `uint32_t fad(void) const` / `uint32_t size(void) const` were
  * inline methods on this struct in the C++ form.  C has no member
  * functions; the same logic lives below as free INLINE helpers
  * taking an explicit `fi` pointer.  Three call sites total. */

 uint8_t unit_size;
 uint8_t gap_size;
 uint8_t fnum;
 uint8_t attr;
} FileInfo[256];

static INLINE uint32_t FileInfoS_fad(const struct FileInfoS *fi)
{
 return ((uint32_t)fi->fad_be[0] << 24) | ((uint32_t)fi->fad_be[1] << 16) | ((uint32_t)fi->fad_be[2] << 8) | (uint32_t)fi->fad_be[3];
}

static INLINE uint32_t FileInfoS_size(const struct FileInfoS *fi)
{
 return ((uint32_t)fi->size_be[0] << 24) | ((uint32_t)fi->size_be[1] << 16) | ((uint32_t)fi->size_be[2] << 8) | (uint32_t)fi->size_be[3];
}

MDFN_STATIC_ASSERT(sizeof(struct FileInfoS) == 12 && sizeof(FileInfo) == 12 * 256, "FileInfo wrong size!");
static bool FileInfoValid;
static uint8_t FileInfoValidCount;	// 0 ... 254
static uint32_t FileInfoOffs;		// 2 ... whatever
static bool FileInfoMore;

enum
{
 FATTR_DIR = 0x02,
 FATTR_XA_M2F1 = 0x08,
 FATTR_XA_M2F2 = 0x10,
 FATTR_XA_ILEAVE = 0x20,
 FATTR_XA_CDDA = 0x40,
 FATTR_XA_DIR = 0x80
};

static struct FileInfoS RootDirInfo;
static bool RootDirInfoValid;

static struct
{
 uint32_t Phase;
 bool Active;
 bool DoAuth;
 bool Abort;
 //
 //
 uint8_t pnum;

 uint32_t fioffs;
 uint32_t fiaoffs;

 uint8_t pbuf[2048];	// Sector buffer.
 uint32_t pbuf_offs;
 uint32_t pbuf_read_i;

 uint32_t total_counter;	// Byte counter
 uint32_t total_max;	// Byte size

 uint8_t record[256];	// Temporary buffer.
 uint32_t record_counter;
} FLS;

static int FLS_CheckSanity(void)
{
 if(FLS.pnum >= 0x18)
  return -__LINE__;

 if(FLS.pbuf_offs >= sizeof(FLS.pbuf))
  return -__LINE__;

 // overflows related to FLS.record_counter, FLS.pbuf_read_i, and FLS.record[0] are prevented by masks in the emulation code.

 return true;
}

enum { FLSPhaseBias = __COUNTER__ + 1 };

#define FLS_PROLOGUE	 switch(FLS.Phase + FLSPhaseBias) { for(;;) {
#define FLS_EPILOGUE  }	} FLSGetOut:;

#define FLS_YIELD	   {							\
			    FLS.Phase = __COUNTER__ - FLSPhaseBias + 1;		\
			    goto FLSGetOut;					\
			    case __COUNTER__:;					\
			   }

#define FLS_WAIT_UNTIL_COND(n) {						\
			    case __COUNTER__:					\
			    if(!(n))						\
			    {							\
			     FLS.Phase = __COUNTER__ - FLSPhaseBias - 1;	\
			     goto FLSGetOut;					\
			    }							\
			   }

#define FLS_WAIT_GRAB_BUF 						\
	  FLS_WAIT_UNTIL_COND(Partitions[FLS.pnum].Count > 0);		\
	  {								\
	   const unsigned bfi = Partitions[FLS.pnum].FirstBuf;		\
	   const uint8_t* const dptr = Buffers[bfi].Data;			\
	   Partition_UnlinkBuffer(FLS.pnum, bfi);			\
	   memcpy(FLS.pbuf, &dptr[(dptr[15] == 0x2) ? 24 : 16], 2048);	\
	   Buffer_Free(bfi);						\
	   CheckBufPauseResume();						\
	  }								

#define FLS_READ(buffer, boffs, bmask, count)		\
	for(FLS.pbuf_read_i = 0; FLS.pbuf_read_i < (count); FLS.pbuf_read_i++)	\
	{								\
	 if(FLS.pbuf_offs == 0)						\
	 {								\
          FLS_WAIT_GRAB_BUF;						\
	 }								\
	 if((buffer) != NULL)						\
	  (buffer)[((boffs) + FLS.pbuf_read_i) & (bmask)] = FLS.pbuf[FLS.pbuf_offs];	\
	 FLS.pbuf_offs = (FLS.pbuf_offs + 1) % 2048;			\
	 FLS.total_counter++;						\
	}

static void ReadRecord(struct FileInfoS* fi, const uint8_t* rr)
{
 const uint8_t rec_len = rr[0];
 const uint8_t fi_len = rr[32];

 {
  /* Read BE u32 from &rr[6], add 150, write back as BE u32. */
  uint32_t v__ = ((uint32_t)rr[6] << 24) | ((uint32_t)rr[7] << 16) | ((uint32_t)rr[8] << 8) | (uint32_t)rr[9];
  v__ += 150;
  fi->fad_be[0] = v__ >> 24;
  fi->fad_be[1] = v__ >> 16;
  fi->fad_be[2] = v__ >> 8;
  fi->fad_be[3] = v__;
 }
 {
  /* Read BE u32 from &rr[14], copy through. */
  uint32_t v__ = ((uint32_t)rr[14] << 24) | ((uint32_t)rr[15] << 16) | ((uint32_t)rr[16] << 8) | (uint32_t)rr[17];
  fi->size_be[0] = v__ >> 24;
  fi->size_be[1] = v__ >> 16;
  fi->size_be[2] = v__ >> 8;
  fi->size_be[3] = v__;
 }

 fi->attr = rr[25] & 0x2;
 fi->unit_size = rr[26];
 fi->gap_size = rr[27];
 fi->fnum = 0;

 int su_offs = 33 + (fi_len | 1);
 int su_len = (rec_len - su_offs);

 if(su_len >= 14 && (su_offs + su_len) <= 256)
 {
  if(rr[su_offs + 6] == 'X' && rr[su_offs + 7] == 'A')
  {
   fi->attr |= rr[su_offs + 4] & 0xF8;
   fi->fnum = rr[su_offs + 8];
  }
 }
}

static bool FLS_Run(void)
{
 bool ret = false;

 if(FLS.Abort)
  goto Abort;

 //
 FLS_PROLOGUE;
 {
  default: FLS_WAIT_UNTIL_COND(FLS.Active);

  if(FLS.DoAuth)
  {
   SetCDDeviceConn(FLS.pnum);
   Filter_SetTrueConn(FLS.pnum, FLS.pnum);
   Filter_SetFalseConn(FLS.pnum, 0xFF);
   Filter_SetRange(FLS.pnum, 0, 0);
   Filters[FLS.pnum].Mode = 0;
   //
   AuthDiscType = 0xFF;
   StartSeek(0x800000 | 0x96, 0, 0, 0, false);
   //
   //
   static const char ssid[16] = { 'S', 'E', 'G', 'A', ' ', 'S', 'E', 'G', 'A', 'S', 'A', 'T', 'U', 'R', 'N', ' ' };

   FLS_WAIT_GRAB_BUF;
   AuthDiscType = 0x00;

   if(!memcmp(FLS.pbuf, ssid, 16))
   {
    // TODO: Simulate seek delay.
    //StartSeek(0x800000 | 333000);
    //FLS_WAIT_GRAB_BUF;
    //FLS_WAIT_GRAB_BUF;
    //
    AuthDiscType = 0x04;
   }
   else
    AuthDiscType = 0x02;

   SetCDDeviceConn(0xFF);
   StartSeek(0x800000 | 0x96, 0x800000, 0, 0, false);
  }
  else
  {
   SetCDDeviceConn(FLS.pnum);
   Filter_SetTrueConn(FLS.pnum, FLS.pnum);
   Filter_SetFalseConn(FLS.pnum, 0xFF);

   if(!RootDirInfoValid)
   {
    Filter_SetRange(FLS.pnum, 0, 0);
    Filters[FLS.pnum].Mode = 0;

    StartSeek(0x800000 | 0xA6, 0, 0, 0, false);

    for(;;)
    {
     static const char stdid[5] = { 'C', 'D', '0', '0', '1' };
     FLS_WAIT_GRAB_BUF;

     if(memcmp(FLS.pbuf + 1, stdid, 5) || FLS.pbuf[0] == 0xFF)
      break;
     else if(FLS.pbuf[0] == 0x01)	// PVD
     {
      ReadRecord(&RootDirInfo, &FLS.pbuf[156]);
      RootDirInfoValid = true;
      break;
     }
    }
   }
   //
   //
   //
   if(RootDirInfoValid)
   {
    {
     const struct FileInfoS* fi;

     if(FLS.fiaoffs >= 256)
      fi = &RootDirInfo;
     else
      fi = &FileInfo[FLS.fiaoffs];

     Partition_Clear(FLS.pnum);

     Filter_SetRange(FLS.pnum, FileInfoS_fad(fi), (FileInfoS_size(fi) + 2047) >> 11);	// TODO: maybe remove + 2047, actual Saturn drive seems buggy...
     Filters[FLS.pnum].Mode = MODE_SEL_FADR;
     Filters[FLS.pnum].File = fi->fnum;

     Filters[FLS.pnum].Channel = 0;
     Filters[FLS.pnum].SubMode = 0;
     Filters[FLS.pnum].SubModeMask = 0;
     Filters[FLS.pnum].CInfo = 0;
     Filters[FLS.pnum].CInfoMask = 0;

     FLS.total_max = FileInfoS_size(fi);

     StartSeek(0x800000 | FileInfoS_fad(fi), 0, 0, 0, false);
    }
    //
    //
    //
    FLS.total_counter = 0;
    FLS.pbuf_offs = 0;
    FLS.record_counter = 0;

    FileInfoValid = false;

    while(FLS.total_counter < FLS.total_max)
    {
     memset(FLS.record, 0, sizeof(FLS.record));

     FLS_READ(FLS.record, 0, 0xFF, 1);
     if(!FLS.record[0])
      continue;
     FLS_READ(FLS.record, 1, 0xFF, (unsigned)(FLS.record[0] - 1));

     if(FLS.record_counter < 2)
      ReadRecord(&FileInfo[FLS.record_counter & 0xFF], FLS.record);
     else if(FLS.record_counter >= FLS.fioffs)
     {
      if(FLS.record_counter == FLS.fioffs)
      {
       FileInfoOffs = FLS.record_counter;
       FileInfoValidCount = 0;
       FileInfoMore = false;
      }
      else if(FileInfoValidCount == 0xFE)
      {
       FileInfoMore = true;
       break;
      }

      ReadRecord(&FileInfo[(2 + FileInfoValidCount) & 0xFF], FLS.record);
      FileInfoValidCount++;
     }
     FLS.record_counter++;
    }

    if(FLS.record_counter <= 2)
    {
     FileInfoOffs = 0;
     FileInfoValidCount = 0;
     FileInfoMore = false;
    }

    FileInfoValid = true;
   }
  }

  Partition_Clear(FLS.pnum);	// Place before Abort:;
  //
  //
  //
  Abort:;
  FLS.Active = false;
  FLS.DoAuth = false;
  FLS.Abort = false;
  //
  // Pause
  //
  PlayEndIRQType = 0;
  CurPlayEnd = 0x800000;
  CurPlayRepeat = 0;
  //
  //
  //
  ret = true;
 }
 FLS_EPILOGUE;

 return ret;
}

static int DT_CheckSanity(void)
{
 if(DT.FNum >= 0x18)
  return -__LINE__;

 if(DT.FIFO_WP >= (sizeof(DT.FIFO) / sizeof(DT.FIFO[0])))
  return -__LINE__;

 if(DT.FIFO_RP >= (sizeof(DT.FIFO) / sizeof(DT.FIFO[0])))
  return -__LINE__;

 if(DT.Active && DT.InBufCounter > 0)
 {
  if(DT.BufCount >= (NumBuffers + 1))
   return -__LINE__;

  if(DT.CurBufIndex >= NumBuffers)
   return -__LINE__;
  //
  // Validate every BufList entry in [0, BufCount), not just the one
  // at CurBufIndex. When DT_ReadIntoFIFO drains an entry's worth of
  // data the index advances (line ~1154) and the new entry is fed
  // straight to `Buffers[BufList[CurBufIndex]].Data` via
  // DT_SetIBOffsCount, with no further validation in the hot path.
  // The previous code only validated all entries in Writing mode --
  // in non-Writing mode it only checked CurBufIndex's slot, so a
  // crafted save state with a valid entry at CurBufIndex and an
  // out-of-range entry at CurBufIndex+1 would survive sanity and
  // then OOB-read Buffers[] on the next advance.
  //
  // In Writing mode every entry must be a real Buffer index (< NumBuffers).
  // In non-Writing mode entries may also be the special sentinels
  // 0xF0 (FileInfo), 0xFD (SubCodeRWBuf), 0xFE (SubCodeQBuf), 0xFF
  // (TOC_Buffer); these are dispatched by the MDFN_UNLIKELY branch
  // in DT_ReadIntoFIFO. The previous CurBufIndex-only check used the
  // same set, so we reuse it here.
  for(unsigned i = 0; i < DT.BufCount; i++)
  {
   const uint8_t e = DT.BufList[i];
   if(e < NumBuffers)
    continue;
   if(DT.Writing)
    return -__LINE__;
   if(e != 0xF0 && e != 0xFD && e != 0xFE && e != 0xFF)
    return -__LINE__;
  }
  //
  const uint8_t t = DT.BufList[DT.CurBufIndex];
  uint32_t mbs = 0;

  if(t < NumBuffers)
   mbs = sizeof(Buffers->Data);
  else if(t == 0xF0)
   mbs = sizeof(FileInfo);
  else if(t == 0xFD)
   mbs = sizeof(SubCodeRWBuf);
  else if(t == 0xFE)
   mbs = sizeof(SubCodeQBuf);
  else if(t == 0xFF)
   mbs = sizeof(TOC_Buffer);
  else
   return -__LINE__;

  if(DT.InBufOffs >= (mbs / 2))
   return -__LINE__;

  if(DT.InBufCounter > (mbs / 2))
   return -__LINE__;

  if(((uint64_t)DT.InBufOffs + DT.InBufCounter) > (mbs / 2))
   return -__LINE__;
 }

 return true;
}

//
// Sector size can change in the middle of the transfer, and takes effect around sector buffer boundaries
//
static void DT_SetIBOffsCount(const uint8_t* sd)
{
 if(DT.Writing)
 {
  static const unsigned DTW_OffsTab[4] = { 12, 8, 6, 0 };
  static const unsigned DTW_CountTab[4] = { 1024, 1168, 1170, 1176 };

  DT.InBufOffs = DTW_OffsTab[PutSecLen];
  DT.InBufCounter = DTW_CountTab[PutSecLen];
 }
 else switch(GetSecLen)
 {
  case SECLEN_2048:
	if(sd[12 + 3] == 0x1)	// Mode 1
	{
	 DT.InBufOffs = 8;
	 DT.InBufCounter = 1024;
	}
	else	// Mode 2
	{
	 if(sd[16 + 2] & 0x20) // Form 2
	 {
	  DT.InBufOffs = 12;
	  DT.InBufCounter = 1162;
	 }
	 else // Form 1
	 {
	  DT.InBufOffs = 12;
	  DT.InBufCounter = 1024;
	 }
	}
	break;

  case SECLEN_2336:
	DT.InBufOffs = 8;
	DT.InBufCounter = 1168;
	break;

  case SECLEN_2340:
	DT.InBufOffs = 6;
	DT.InBufCounter = 1170;
	break;

  case SECLEN_2352:
	DT.InBufOffs = 0;
	DT.InBufCounter = 1176;
	break;
 }
}

static void DT_ReadIntoFIFO(void)
{
 uint16_t tmp;

 if(MDFN_UNLIKELY(DT.BufList[DT.CurBufIndex] >= 0xF0))
 {
  const uint8_t t = DT.BufList[DT.CurBufIndex];
  const uint8_t *bp__;

  if(t == 0xFF)
   bp__ = &TOC_Buffer[DT.InBufOffs << 1];
  else if(t == 0xFE)
   bp__ = &SubCodeQBuf[DT.InBufOffs << 1];
  else if(t == 0xFD)
   bp__ = &SubCodeRWBuf[DT.InBufOffs << 1];
  else
   bp__ = (uint8_t*)FileInfo + (DT.InBufOffs << 1);
  /* MDFN_de16msb folded: 2 BE bytes -> host uint16_t. */
  tmp = (uint16_t)((bp__[0] << 8) | bp__[1]);
 }
 else
 {
  const uint8_t *bp__ = &Buffers[DT.BufList[DT.CurBufIndex]].Data[DT.InBufOffs << 1];
  tmp = (uint16_t)((bp__[0] << 8) | bp__[1]);
 }

 DT.FIFO[DT.FIFO_WP] = tmp;
 DT.FIFO_WP = (DT.FIFO_WP + 1) % (sizeof(DT.FIFO) / sizeof(DT.FIFO[0]));
 DT.FIFO_In++;
 DT.InBufOffs++;
 DT.InBufCounter--;
 DT.TotalCounter++;

 if(!DT.InBufCounter)
 {
  DT.CurBufIndex++;
  if(DT.CurBufIndex < DT.BufCount)
  {
   DT_SetIBOffsCount(Buffers[DT.BufList[DT.CurBufIndex]].Data);
  }
 }
}

// Ratio between SH-2 clock and sound subsystem 68K clock (sound clock / 2)
// (needs to match the algorithm precision in sound.c, for proper CD-DA stream synch without having to get into more complicated designs)
void CDB_SetClockRatio(uint32_t ratio)
{
 CDB_ClockRatio = ratio;
}

static void SWReset(void)
{
 GetSecLen = SECLEN_2048;
 PutSecLen = SECLEN_2048;

 CDDevConn = 0xFF;

 LastBufDest = 0xFF;

 memset(&DT, 0, sizeof(DT));
 DT.Active = false;

 for(unsigned i = 0; i < 0x18; i++)
 {
  struct FilterS *f = &Filters[i];

  f->TrueConn = i;
  f->FalseConn = 0xFF;

  Filter_ResetCond(i);
 }

 ResetBuffers();

 FADSearch.fad = 0;
 FADSearch.spos = 0;
 FADSearch.pnum = 0;

 CalcedActualSize = 0;

 PlayEndIRQType = 0;
 CurPlayEnd = 0x800000;
 CurPlayRepeat = 0;
 ClearPendingSec();
 //
 //
 //
 memset(&FLS, 0, sizeof(FLS));
 FileInfoValid = false;
 RootDirInfoValid = false;
 FLS.Phase = 0;
}

static void CDB_ResetCD(void)	// TODO
{
 PeriodicIdleCounter = 0x7FFFFFFFFFFFFFFFLL;
 DrivePhase = DRIVEPHASE_RESETTING;
 DriveCounter = 0x7FFFFFFFFFFFFFFFLL;

 Results[0] = 0;
 Results[1] = 0;
 Results[2] = 0;
 Results[3] = 0;
 ResultsRead = true;

 CommandPhase = -1;
 CommandClockCounter = 0;
 // TODO: Set next event, timestamp + 1.
}

void CDB_Init(void)
{
 lastts = 0;
 Cur_CDIF = NULL;
 TrayOpen = false;

 //
 // Video CD Card (MPEG card).  It is not a cartridge -- it plugs into
 // the dedicated MPEG expansion connector and is driven entirely
 // through this CD block -- so it is initialised here rather than in
 // cart.c.  The firmware ROM is optional at this level: without it the
 // card still answers commands, but it will not authenticate, which is
 // what gates the BIOS Video CD player.
 //
 if(MDFN_GetSettingB("ss.mpeg_card"))
 {
  char fpath[4096];
  const char* rom_setting = MDFN_GetSettingS("ss.mpeg_card_path");
  RFILE* fp = NULL;

  if(rom_setting && rom_setting[0])
  {
   const char* path = MDFN_MakeFName(fpath, sizeof(fpath), MDFNMKF_FIRMWARE, 0, rom_setting);

   fp = filestream_open(path, RETRO_VFS_FILE_ACCESS_READ, RETRO_VFS_FILE_ACCESS_HINT_SEQUENTIAL_BULK);
  }

  MPEG_Init(fp);

  if(fp)
   filestream_close(fp);
 }
}

void CDB_Kill(void)
{
 MPEG_Kill();
}

void CDB_SetDisc(bool tray_open, CDIF* cdif)
{
 TrayOpen = tray_open;
 Cur_CDIF = tray_open ? NULL : cdif;

 if(!Cur_CDIF)
 {
  if(DrivePhase != DRIVEPHASE_RESETTING)
  {
   AuthDiscType = 0x00;
   DrivePhase = DRIVEPHASE_EJECTED0;
   DriveCounter = (int64_t)1000 << 32;
  }
 }
 else
  CDIF_ReadTOC(Cur_CDIF, &toc);
}

static INLINE void RecalcIRQOut(void)
{
 SCU_SetInt(16, (bool)(HIRQ & HIRQ_Mask));
}

void CDB_Reset(bool powering_up)
{
 MPEG_Reset(powering_up);

 if(powering_up)
 {
  //
  //
  //
  GetSecLen = 0;
  PutSecLen = 0;

  AuthDiscType = 0;

  HIRQ = 0;
  HIRQ_Mask = 0;
  memset(CData, 0x00, sizeof(CData));
  memset(Results, 0x00, sizeof(Results));
  CommandPending = false;
  SWResetHIRQDeferred = 0;
  SWResetPending = false;
  ResetSelPending = false;

  CDDevConn = 0;
  LastBufDest = 0;

  memset(Buffers, 0x00, sizeof(Buffers));
  memset(Filters, 0x00, sizeof(Filters));
  memset(Partitions, 0x00, sizeof(Partitions));
  FirstFreeBuf = 0;
  FreeBufferCount = 0;
  memset(&FADSearch, 0x00, sizeof(FADSearch));

  CalcedActualSize = 0;
  //static bool TrayOpen;
  //static CDIF* Cur_CDIF;
  //static TOC toc;
  //static sscpu_timestamp_t lastts;
  CommandPhase = 0;
  CommandClockCounter = 0;
  //static uint32_t CDB_ClockRatio;

  memset(&CTR, 0x00, sizeof(CTR));
  memset(&DT, 0x00, sizeof(DT));

  StandbyTime = 0;
  ECCEnable = 0;
  RetryCount = 0;
  ResultsRead = 0;
  SeekIndexPhase = 0;
  CurSector = 0;
  DrivePhase = 0;
  DriveCounter = 0;
  PeriodicIdleCounter = 0;

  PauseCounter = 0;
  PlaySectorProcessed = false;

  PlayRepeatCounter = 0;
  CurPlayRepeat = 0;

  CurPlayStart = 0;
  CurPlayEnd = 0;
  PlayEndIRQType = 0;

  PlayCmdStartPos = 0;
  PlayCmdEndPos = 0;
  PlayCmdRepCnt = 0;

  ScanMode = -1;
  ScanCounter = 0;

  memset(CDDABuf, 0x00, sizeof(CDDABuf));
  CDDABuf_RP = 0;
  CDDABuf_WP = 0;
  CDDABuf_Count = 0;

  memset(SecPreBuf, 0x00, sizeof(SecPreBuf));
  SecPreBuf_In = 0;
  memset(TOC_Buffer, 0x00, sizeof(TOC_Buffer));

  memset(&CurPosInfo, 0x00, sizeof(CurPosInfo));
  memset(SubCodeQBuf, 0x00, sizeof(SubCodeQBuf));
  memset(SubCodeRWBuf, 0x00, sizeof(SubCodeRWBuf));
  memset(SubQBuf, 0x00, sizeof(SubQBuf));
  memset(SubQBuf_Safe, 0x00, sizeof(SubQBuf_Safe));
  SubQBuf_Safe_Valid = false;

  memset(FileInfo, 0x00, sizeof(FileInfo));
  FileInfoValid = false;
  memset(&RootDirInfo, 0x00, sizeof(RootDirInfo));
  RootDirInfoValid = false;

  memset(&FLS, 0x00, sizeof(FLS));
 }
 //
 //
 HIRQ = 0;
 HIRQ_Mask = 0;
 RecalcIRQOut();
 //
 //
 CDB_ResetCD();
}

static INLINE void TriggerIRQ(unsigned bs)
{
 HIRQ |= bs;

 RecalcIRQOut();
}

enum { CommandPhaseBias = __COUNTER__ + 1 };

#define CMD_YIELD	   {							\
			    CommandPhase = __COUNTER__ - CommandPhaseBias + 1;	\
			    CommandClockCounter = -(500LL << 32);		\
			    /*CommandYield = true;*/				\
			    goto CommandGetOut;					\
			    case __COUNTER__:					\
			    /*CommandYield = false;*/				\
			    CommandClockCounter = 0;				\
			   }

#define CMD_EAT_CLOCKS(n) {									\
			    CommandClockCounter -= (int64_t)(n) << 32;				\
			    {									\
			     case __COUNTER__:							\
			     if(CommandClockCounter < 0)					\
			     {									\
			      CommandPhase = __COUNTER__ - CommandPhaseBias - 1;			\
			      goto CommandGetOut;						\
			     }									\
			    }									\
			   }

uint8_t GetDriveStatus(void)
{
   return CurPosInfo.status;
}

// Drive commands: Init, Open, Play, Seek, Scan
//   return busy status
// Commands that change drive status:
//	Init, Open, Play, Seek, Scan
//

static uint8_t MakeBaseStatus(const bool rejected, const uint8_t hb)
{
 if(rejected)
  return STATUS_REJECTED;

 uint8_t ret = 0;

 if(TrayOpen)
  ret = STATUS_OPEN;
 else if(!Cur_CDIF)
  ret = STATUS_NODISC;
 else
  ret = CurPosInfo.status;

 return ret | hb;
}

static bool TestFilterCond(const unsigned fnum, const uint8_t* data)
{
 const struct FilterS *f = &Filters[fnum];

 if(f->Mode & MODE_SEL_FADR)
 {
  const uint32_t fad = AMSF_to_ABA(BCD_to_U8(data[12 + 0]), BCD_to_U8(data[12 + 1]), BCD_to_U8(data[12 + 2]));

  if(fad < f->FAD || fad >= (f->FAD + f->Range))
   return false;
 }

 uint8_t file, channel, submode, cinfo;

 if(data[15] == 0x2)
 {
  file = data[16];
  channel = data[17];
  submode = data[18];
  cinfo = data[19];
 }
 else
  file = channel = submode = cinfo = 0x00;

 const bool shinv = (bool)(f->Mode & MODE_SEL_SHREV) && (bool)(f->Mode & 0x0F);

 if(f->Mode & MODE_SEL_FILE)
 {
  if((bool)(file != f->File))
   return shinv;
 }

 if(f->Mode & MODE_SEL_CHANNEL)
 {
  if((bool)(channel != f->Channel))
   return shinv;
 }

 if(f->Mode & MODE_SEL_SUBMODE)
 {
  if((bool)((submode & f->SubModeMask) != f->SubMode))
   return shinv;
 }

 if(f->Mode & MODE_SEL_CINFO)
 {
  if((bool)((cinfo & f->CInfoMask) != f->CInfo))
   return shinv;
 }

 return !shinv;
}

// The card takes the raw payload: on a Video CD the program stream is
// the concatenation of the Mode 2 Form 2 payloads, and splitting it is
// the card's job.
static void MPEG_FeedBuffer(const uint8_t bfsidx, const uint8_t pnum)
{
 const uint8_t* sd = Buffers[bfsidx].Data;
 uint32_t offs, len;

 // Same layout test as Get Sector Data (DT_SetIBOffsCount): only a
 // Mode 1 header puts the user data at 16.  Anything else, including a
 // sector the host wrote with Put Sector Data (mode byte 0, data at
 // 24), is laid out as Mode 2.
 if(sd[15] == 0x1)	// Mode 1
 {
  offs = 16;
  len  = 2048;
 }
 else			// Mode 2
 {
  offs = 24;
  len  = (sd[16 + 2] & 0x20) ? 2324 : 2048;	// Form 2 : Form 1
 }

 // Submode byte of the Mode 2 subheader carries the trigger and
 // end-of-record flags the card reports as interrupt factors.
 MPEG_FeedSector(sd + offs, len, (sd[15] == 0x1) ? 0x00 : sd[16 + 2], pnum);
}

// Whether the host's data transfer still reads this buffer.  Only Get
// Sector Data leaves the buffers it reads linked in their partition:
// Get Then Delete unlinks them as the transfer starts, and a host write
// links its buffers only when the transfer ends.  The other transfers
// (TOC, subcode, file info) read sentinels, never a buffer.
static bool DT_ReadsBuffer(const uint8_t bfsidx)
{
 if(!DT.Active || DT.Writing)
  return false;

 for(unsigned i = DT.CurBufIndex; i < DT.BufCount; i++)
 {
  if(DT.BufList[i] == bfsidx)
   return true;
 }

 return false;
}

// Hand the card the sectors waiting in the partitions it deletes from,
// oldest first, for as long as it has room.  A sector the host is still
// reading out with Get Sector Data stays where it is, and so does every
// sector behind it, so the card still takes them in order; any other
// partition, or a transfer that reads none of these buffers, does not
// hold the card up.
static void MPEG_Pull(void)
{
 uint8_t src[2];

 // Only the partitions the current video and audio connections draw
 // from can feed the card, so those two are all that is checked.
 MPEG_GetSourcePartitions(src);

 for(unsigned k = 0; k < 2; k++)
 {
  const uint8_t pnum = src[k];

  if(pnum >= 0x18 || (k && pnum == src[0]))
   continue;

  while(Partitions[pnum].Count && MPEG_WantsSector(pnum))
  {
   const uint8_t bfsidx = Partitions[pnum].FirstBuf;

   if(DT_ReadsBuffer(bfsidx))
    break;

   MPEG_FeedBuffer(bfsidx, pnum);
   Partition_UnlinkBuffer(pnum, bfsidx);
   Buffer_Free(bfsidx);
  }
 }
}

static uint8_t FilterBuf(const unsigned fnum, const unsigned bfsidx)
{
 assert(bfsidx != 0xFF);

 unsigned cur = fnum;
 unsigned max_iter = 0x18;
 //uint32_t done = 0;

 while(cur != 0xFF && max_iter--)
 {
  if(TestFilterCond(cur, Buffers[bfsidx].Data))
  {
   const uint8_t tconn = Filters[cur].TrueConn;

   // The MPEG card draws from a buffer partition, named by
   // CdcMpCon.bn in Set Connection -- so the test is on where this
   // buffer is headed, not on which filter passed it.  A connection
   // that deletes what it takes (CDC_MPCMOD_DEL) leaves the sector in
   // the partition, and MPEG_Pull() hands it over when the card has
   // room.  One that does not delete reads a copy as it arrives.
   if(tconn != 0xFF && MPEG_WantsPartition(tconn) && !MPEG_ConsumesPartition(tconn))
    MPEG_FeedBuffer(bfsidx, tconn);

   if(tconn != 0xFF)
   {
    Partition_LinkBuffer(tconn, bfsidx);
    return cur;
   }
   cur = 0xFF;
  }
  else
   cur = Filters[cur].FalseConn;
 }

 // Discarded.  Poor buffer.
 Buffer_Free(bfsidx);

 return 0xFF;
}

static void TranslateTOC(void)
{
 uint8_t* td = TOC_Buffer;

 for(unsigned i = 1; i < 100; i++)
 {
  const struct TOC_Track *t = &toc.tracks[i];

  if(t->valid)
  {
   const uint32_t fad = t->lba + 150;

   td[0] = (t->control << 4) | t->adr;
   td[1] = fad >> 16;
   td[2] = fad >> 8;
   td[3] = fad >> 0;
  }
  else
   td[0] = td[1] = td[2] = td[3] = 0xFF;

  td += 4;
 }

 // TODO: Better raw TOC support in core code.

 // POINT=A0
 {
  const struct TOC_Track *t = &toc.tracks[toc.first_track];

  td[0] = (t->control << 4) | t->adr;
  td[1] = toc.first_track;
  td[2] = toc.disc_type;
  td[3] = 0;

  td += 4;
 }

 // POINT=A1
 {
  const struct TOC_Track *t = &toc.tracks[toc.last_track];

  td[0] = (t->control << 4) | t->adr;
  td[1] = toc.last_track;
  td[2] = 0;
  td[3] = 0;

  td += 4;
 }

 // Lead-out
 {
  const struct TOC_Track *t = &toc.tracks[100];
  const uint32_t fad = t->lba + 150;

  td[0] = (t->control << 4) | t->adr;
  td[1] = fad >> 16;
  td[2] = fad >> 8;
  td[3] = fad >> 0;
  td += 4;
 }

 assert((td - TOC_Buffer) == sizeof(TOC_Buffer));
 assert(sizeof(TOC_Buffer) == 0xCC * 2);
}

//
//
//
//
//
//
static void MakeReport(const bool rejected, const uint8_t hb)
{
 Results[0] = (MakeBaseStatus(rejected, hb) << 8) | (CurPosInfo.is_cdrom << 7) | (CurPosInfo.repcount & 0x7F);

 Results[1] = (CurPosInfo.ctrl_adr << 8) | CurPosInfo.tno;
 Results[2] = (CurPosInfo.idx << 8) | (CurPosInfo.fad >> 16);
 Results[3] = CurPosInfo.fad;
}

static void CDStatusResults(const bool rejected, const uint8_t hb)
{
 MakeReport(rejected, hb);

 ResultsRead = false;
 CommandPending = false;
 TriggerIRQ(HIRQ_CMOK | SWResetHIRQDeferred);
 SWResetHIRQDeferred = 0;
}

static void BasicResults(uint32_t res0, uint32_t res1, uint32_t res2, uint32_t res3)
{
 Results[0] = res0;
 Results[1] = res1;
 Results[2] = res2;
 Results[3] = res3;
 ResultsRead = false;

 CommandPending = false;
 TriggerIRQ(HIRQ_CMOK | SWResetHIRQDeferred);
 SWResetHIRQDeferred = 0;
}

//
// Should be closer to 600, but 500 is good enough for Magical Drop 3's intro, so
// be more conservative to reduce the probability of breaking a game due
// to CPU timing emulation deficiencies.
//
enum { SeekCPIUpdateDelay = 500 };

static void SeekStart1(void)
{
 if(CurPlayStart & 0x800000)
 {
  int32_t fad_target = CurPlayStart & 0x7FFFFF;
  int32_t tt = 1;

  if(fad_target < 150)
   fad_target = 150;
  else if(fad_target >= (150 + (int32_t)toc.tracks[100].lba))
   fad_target = 150 + toc.tracks[100].lba;

  for(int32_t track = 1; track <= 100; track++)
  {
   if(!toc.tracks[track].valid)
    continue;

   if(fad_target < (150 + (int32_t)toc.tracks[track].lba))
    break;

   tt = track;
  }

  CurPosInfo.tno = (tt == 100) ? 0xAA : tt;
  CurPosInfo.idx = 1;
  CurPosInfo.fad = fad_target;
  CurPosInfo.rel_fad = fad_target - (150 + toc.tracks[tt].lba);
  CurPosInfo.ctrl_adr = (toc.tracks[tt].control << 4) | (toc.tracks[tt].adr << 0);
 }
 else
 {
  int32_t track_target = (CurPlayStart >> 8) & 0xFF;
  int32_t index_target = CurPlayStart & 0xFF;

  if(track_target > toc.last_track)
   track_target = toc.last_track;
  else if(track_target < toc.first_track)
   track_target = toc.first_track;

  if(index_target < 1)
   index_target = 1;
  else if(index_target > 99)
   index_target = 99;

  CurPosInfo.tno = track_target;
  CurPosInfo.idx = index_target;
  CurPosInfo.fad = 150 + toc.tracks[track_target].lba;
  CurPosInfo.rel_fad = 0;
  CurPosInfo.ctrl_adr = (toc.tracks[track_target].control << 4) | (toc.tracks[track_target].adr << 0);
 }
}

static void SeekStart2(int delay_sub)
{
 CurPosInfo.status = STATUS_BUSY;
 CurPosInfo.is_cdrom = false;
 CurPosInfo.repcount = PlayRepeatCounter & 0xF;
 DrivePhase = DRIVEPHASE_SEEK_START3;

 CDIF_HintReadSector(Cur_CDIF, CurPosInfo.fad - 150);

 DriveCounter = (int64_t)(256000 - delay_sub) << 32;
 SeekIndexPhase = 0;
}

static void ForceCompletePendingSeekStartup(void)
{
 // Don't interrupt an earlier seek's startup.
 // TODO: Test to see if we should emulate it differently(e.g. giving an error, or delaying
 //       command execution).
 if(DrivePhase == DRIVEPHASE_SEEK_START1)
 {
  SeekStart1();
  SeekStart2(0);
 }
 else if(DrivePhase == DRIVEPHASE_SEEK_START2)
  SeekStart2(0);
}

static void StartSeek(const uint32_t cmd_target, const uint32_t cur_play_end, const uint32_t cur_play_repeat, const uint32_t play_end_irq_type, const bool no_pickup_change)
{
 if(!Cur_CDIF)
  return;

 ForceCompletePendingSeekStartup();
 //
 //
 //
 PlayRepeatCounter = 0;

 if(!no_pickup_change)
  ClearPendingSec();
 //
 //
 CurPlayStart = cmd_target;
 CurPlayEnd = cur_play_end;
 CurPlayRepeat = cur_play_repeat;
 PlayEndIRQType = play_end_irq_type;
 //
 //
 if(no_pickup_change)
 {
  if(DrivePhase == DRIVEPHASE_PLAY && ScanMode < 0)
  {
   // Maybe stop scanning?  or before the if(no_pickup_change)...
   return;
  }
 }

 ScanMode = -1;

 CurPosInfo.status = STATUS_BUSY;
 DrivePhase = no_pickup_change ? DRIVEPHASE_SEEK_START2 : DRIVEPHASE_SEEK_START1;
 PeriodicIdleCounter = PeriodicIdleCounter_Reload;
 DriveCounter = (int64_t)SeekCPIUpdateDelay << 32;
}

static void StartScan(bool mode)
{
 if(!Cur_CDIF)
  return;

 ForceCompletePendingSeekStartup();
 //
 //
 //
 ClearPendingSec();
 PlaySectorProcessed = false;

 ScanMode = mode;
 ScanCounter = 0;

 CurPosInfo.status = STATUS_BUSY;
 CurPlayRepeat = 0;
 PeriodicIdleCounter = PeriodicIdleCounter_Reload;

 if(DrivePhase != DRIVEPHASE_PLAY)
 {
  DrivePhase = DRIVEPHASE_SEEK_START2;
  DriveCounter = (int64_t)SeekCPIUpdateDelay << 32;
 }
}

static bool CheckEndMet(void)
{
 bool end_met = (CurPosInfo.tno == 0xAA);

 if(CurPlayEnd != 0)
 {
  if(CurPlayEnd & 0x800000)
   end_met |= (CurPosInfo.fad >= (CurPlayEnd & 0x7FFFFF));
  else
  {
   const unsigned end_track = ((unsigned)(toc.last_track) < (unsigned)(((unsigned)(toc.first_track) > (unsigned)((CurPlayEnd >> 8) & 0xFF) ? (unsigned)(toc.first_track) : (unsigned)((CurPlayEnd >> 8) & 0xFF))) ? (unsigned)(toc.last_track) : (unsigned)(((unsigned)(toc.first_track) > (unsigned)((CurPlayEnd >> 8) & 0xFF) ? (unsigned)(toc.first_track) : (unsigned)((CurPlayEnd >> 8) & 0xFF))));
   const unsigned end_index = ((unsigned)(99) < (unsigned)(((unsigned)(1) > (unsigned)(CurPlayEnd & 0xFF) ? (unsigned)(1) : (unsigned)(CurPlayEnd & 0xFF))) ? (unsigned)(99) : (unsigned)(((unsigned)(1) > (unsigned)(CurPlayEnd & 0xFF) ? (unsigned)(1) : (unsigned)(CurPlayEnd & 0xFF))));

   end_met |= (CurPosInfo.tno > end_track) || (CurPosInfo.tno == end_track && CurPosInfo.idx > end_index);
  }
 }

 //
 // Steam Heart's, it's always Steam Heart's...
 //
 if(CurPlayStart & 0x800000)
 {
  end_met |= (CurPosInfo.fad < (CurPlayStart & 0x7FFFFF));
 }
 else
 {
  const unsigned start_track = ((unsigned)(toc.last_track) < (unsigned)(((unsigned)(toc.first_track) > (unsigned)((CurPlayStart >> 8) & 0xFF) ? (unsigned)(toc.first_track) : (unsigned)((CurPlayStart >> 8) & 0xFF))) ? (unsigned)(toc.last_track) : (unsigned)(((unsigned)(toc.first_track) > (unsigned)((CurPlayStart >> 8) & 0xFF) ? (unsigned)(toc.first_track) : (unsigned)((CurPlayStart >> 8) & 0xFF))));
  //const unsigned start_index = ((unsigned)(99) < (unsigned)(((unsigned)(1) > (unsigned)(CurPlayStart & 0xFF) ? (unsigned)(1) : (unsigned)(CurPlayStart & 0xFF))) ? (unsigned)(99) : (unsigned)(((unsigned)(1) > (unsigned)(CurPlayStart & 0xFF) ? (unsigned)(1) : (unsigned)(CurPlayStart & 0xFF))));

  end_met |= (CurPosInfo.tno < start_track); //|| (CurPosInfo.tno == start_track && CurPosInfo.idx < start_index);
 }

 return end_met;
}

static void CheckBufPauseResume(void)
{
 if(DrivePhase == DRIVEPHASE_PAUSE)
 {
  const bool end_met = CheckEndMet();

  if(!end_met && FreeBufferCount)
  {
   SecPreBuf_In = false;
   CurPosInfo.status = STATUS_BUSY;
   DrivePhase = DRIVEPHASE_SEEK_START2;
   DriveCounter = (int64_t)SeekCPIUpdateDelay << 32;
   PeriodicIdleCounter = PeriodicIdleCounter_Reload;
  }
 }
}

/* Was `template<unsigned sample_shift = 0> static INLINE void
 * BufferCDDA(const uint8_t* inbuf)` in the C++ form.  Two callsites
 * (DRIVEPHASE_PLAY in Drive_Run) instantiate with sample_shift=2
 * and sample_shift=0; both fire at 75 Hz so the shift-by-variable
 * costs nothing measurable vs the C++ shift-by-constant.  Same
 * runtime-parameter pattern used for every other template
 * conversion in this tree. */
static INLINE void BufferCDDA(unsigned sample_shift, const uint8_t* inbuf)
{
 if(!CDDABuf_Count)
 {
  for(int i = 0; i < CDDABuf_PrefillCount; i++)
  {
   CDDABuf[CDDABuf_WP][0] = 0;
   CDDABuf[CDDABuf_WP][1] = 0;
   CDDABuf_WP = (CDDABuf_WP + 1) % CDDABuf_MaxCount;
   CDDABuf_Count++;
  }
 }

 for(int i = 0; i < 588 && CDDABuf_Count < CDDABuf_MaxCount; i++)
 {
  CDDABuf[CDDABuf_WP][0] = (int16_t)(uint16_t)(inbuf[i * 4 + 0] | (inbuf[i * 4 + 1] << 8)) >> sample_shift;
  CDDABuf[CDDABuf_WP][1] = (int16_t)(uint16_t)(inbuf[i * 4 + 2] | (inbuf[i * 4 + 3] << 8)) >> sample_shift;
  CDDABuf_WP = (CDDABuf_WP + 1) % CDDABuf_MaxCount;
  CDDABuf_Count++;
 }
}

static void Drive_Run(int64_t clocks)
{
  DriveCounter -= clocks;
  PeriodicIdleCounter -= clocks;
  while(DriveCounter <= 0)
  {
   switch(DrivePhase)
   {
    case DRIVEPHASE_EJECTED0:
	memset(TOC_Buffer, 0xFF, sizeof(TOC_Buffer));	// TODO: confirm 0xFF(or 0x00?)

	// TODO: Check DrivePhase and these vars in command processing.
	AuthDiscType = 0x00;
	FileInfoValid = false;
	RootDirInfoValid = false;

        CurPosInfo.status = STATUS_OPEN;
	CurPosInfo.fad = 0xFFFFFF;
	CurPosInfo.rel_fad = 0xFFFFFF;
	CurPosInfo.ctrl_adr = 0xFF;
	CurPosInfo.idx = 0xFF;
	CurPosInfo.tno = 0xFF;
	CurPosInfo.is_cdrom = true;
	CurPosInfo.repcount = 0x7F;
	TriggerIRQ(HIRQ_DCHG);

	DrivePhase = DRIVEPHASE_EJECTED1;
	DriveCounter = (int64_t)4000 << 32;
	break;

    case DRIVEPHASE_EJECTED1:
	TriggerIRQ(HIRQ_EFLS);
	DrivePhase = DRIVEPHASE_EJECTED_WAITING;
	DriveCounter = (int64_t)1 << 32;
	break;

    case DRIVEPHASE_EJECTED_WAITING:
	if(Cur_CDIF)
	{
         CurPosInfo.status = STATUS_BUSY;
	 DrivePhase = DRIVEPHASE_STARTUP;
	 DriveCounter = (int64_t)(1 * 44100 * 256) << 32;
	}
	else
	 DriveCounter = (int64_t)1000 << 32;
	
	break;

    case DRIVEPHASE_STARTUP:
	TranslateTOC();
	//
	//
	//
	//
        StartSeek(0x800096, 0x800000, 0, 0, false);
	break;

    case DRIVEPHASE_STOPPED:
	CurPosInfo.status = STATUS_STANDBY;
	DriveCounter += (int64_t)2000 << 32;
	break;

    case DRIVEPHASE_SEEK_START1:
	SeekStart1();
	// no break
    case DRIVEPHASE_SEEK_START2:
	SeekStart2(SeekCPIUpdateDelay);
	break;

    case DRIVEPHASE_SEEK_START3:
	//
	// TODO: Motor spinup from stopped state time penalty?
	//
	{
	 int32_t seek_time;
	 int32_t fad_delta;

	 fad_delta = CurPosInfo.fad - CurSector;

	 seek_time = 12 * (44100 * 256) / 150;
	 seek_time += abs(fad_delta) * ((fad_delta < 0) ? 28 : 26);
	 seek_time += (fad_delta < 0 || fad_delta >= 150) ? (44100 * 256) / 150 : 0;

	 CurPosInfo.status = STATUS_SEEK;
	 DrivePhase = DRIVEPHASE_SEEK;
	 DriveCounter += (int64_t)seek_time << 32;
	 CurSector = CurPosInfo.fad;
	 SubQBuf_Safe_Valid = false;
	}
	break;

    case DRIVEPHASE_SEEK:
	//
	// Extremely crude approximation.
	//
	{
	 static uint8_t pwbuf[96];
         const bool old_safe_valid = SubQBuf_Safe_Valid;

	 CDIF_ReadRawSectorPWOnly(Cur_CDIF, pwbuf, CurSector - 150, false);
	 DecodeSubQ(pwbuf);

	 if(!SubQBuf_Safe_Valid)
         {
	  CurSector++;
	  DriveCounter += (int64_t)((44100 * 256) / 150) << 32;
         }
	 else
	 {
	  bool index_ok = true;

	  if(!old_safe_valid)
	   CurSector = CurPosInfo.fad;

	  if(!(CurPlayStart & 0x800000))
	  {
	   const unsigned start_track = ((unsigned)(toc.last_track) < (unsigned)(((unsigned)(toc.first_track) > (unsigned)((CurPlayStart >> 8) & 0xFF) ? (unsigned)(toc.first_track) : (unsigned)((CurPlayStart >> 8) & 0xFF))) ? (unsigned)(toc.last_track) : (unsigned)(((unsigned)(toc.first_track) > (unsigned)((CurPlayStart >> 8) & 0xFF) ? (unsigned)(toc.first_track) : (unsigned)((CurPlayStart >> 8) & 0xFF))));
	   const unsigned start_index = ((unsigned)(99) < (unsigned)(((unsigned)(1) > (unsigned)(CurPlayStart & 0xFF) ? (unsigned)(1) : (unsigned)(CurPlayStart & 0xFF))) ? (unsigned)(99) : (unsigned)(((unsigned)(1) > (unsigned)(CurPlayStart & 0xFF) ? (unsigned)(1) : (unsigned)(CurPlayStart & 0xFF))));
	   const unsigned sq_idx = BCD_to_U8(SubQBuf_Safe[0x2]);
	   const unsigned sq_tno = (SubQBuf_Safe[0x1] >= 0xA0) ? SubQBuf_Safe[0x1] : BCD_to_U8(SubQBuf_Safe[0x1]);

	   if(sq_idx < start_index && sq_tno <= start_track)
	   {
	    if(SeekIndexPhase == 2)
	    {
	     index_ok = false;
	     CurSector += 4;
	     DriveCounter += (int64_t)((44100 * 256) / 150) << 32;
	    }
	    else
	    {
	     index_ok = false;
	     CurSector += 128;
	     DriveCounter += (int64_t)((44100 * 256) / 150) << 32;
	     SeekIndexPhase = 1;
	    }
	   }
	   else
	   {
	    if(SeekIndexPhase == 1)
	    {
	     index_ok = false;
	     CurSector -= 124;
	     DriveCounter += (int64_t)((44100 * 256) / 150) << 32;
	     SeekIndexPhase = 2;
	    }
	   }
	  }

	  if(index_ok)
	  {
	   PlaySectorProcessed = false;
	   DrivePhase = DRIVEPHASE_PLAY;
	   DriveCounter += (int64_t)((44100 * 256) / ((SubQBuf_Safe[0] & 0x40) ? 150 : 75)) << 32;
	  }
         }
        }
	break;

    case DRIVEPHASE_PLAY:
	if(SecPreBuf_In > 0)
	{
	 if(ScanMode >= 0)
	 {
	  if(!(SubQBuf_Safe[0] & 0x40))
	   BufferCDDA(2, SecPreBuf);

	  CurPosInfo.is_cdrom = false;
	  SecPreBuf_In = false;
	 }
	 else if(!(SubQBuf_Safe[0] & 0x40))
	 {
	  BufferCDDA(0, SecPreBuf);

	  CurPosInfo.is_cdrom = false;
	  SecPreBuf_In = false;
	 }
	 else
	 {
	  CurPosInfo.is_cdrom = true;

	  //assert(edc_check(SecPreBuf, false));

	  if(FreeBufferCount > 0)
          {
	   if(AuthDiscType)
	   {
	    const uint8_t bfi = Buffer_Allocate(false);

	    memcpy(Buffers[bfi].Data, SecPreBuf, 2352);

	    LastBufDest = FilterBuf(CDDevConn, bfi);
	   }
	   //
	   SecPreBuf_In = false;
	   TriggerIRQ(HIRQ_CSCT);
	   if(FreeBufferCount == 0)
	    TriggerIRQ(HIRQ_BFUL);
          }
	 }

	 if(!SecPreBuf_In)
	 {
	  PlaySectorProcessed = true;

	  if(ScanMode >= 0)
	  {
	   ScanCounter += (SubQBuf_Safe[0] & 0x40) ? 1 : 2;
	   if(ScanCounter >= 6)
           {
	    ScanCounter = 0;

	    if(!ScanMode)
	     CurSector += 102 + (((uint64_t)1773936 * CurSector + ((uint64_t)1 << 31)) >> 32);
	    else
	     CurSector -= ((uint32_t)(CurSector) < (uint32_t)(104 + (((uint64_t)2180000 * CurSector + ((uint64_t)1 << 31)) >> 32)) ? (uint32_t)(CurSector) : (uint32_t)(104 + (((uint64_t)2180000 * CurSector + ((uint64_t)1 << 31)) >> 32)));

	    CDIF_HintReadSector(Cur_CDIF, CurSector - 150);
           }
           else
	    CurSector++;
	  }
	  else
	   CurSector++;
	 }
	} // end if(SecPreBuf_In > 0)
	// Fallthrough:
    case DRIVEPHASE_PAUSE:
        PeriodicIdleCounter = 17712LL << 32;

	if(SecPreBuf_In) { }
	else
	{
	 /* Consume the read return.  After the cdrom I/O-failure
	  * propagation refactor the sector-buffer .data may hold
	  * partial or stale bytes on a read failure (CDAccess_*_
	  * Read_Raw_Sector returns false but doesn't itself zero
	  * the buffer; the MT-thread snapshot in SectorBuffers[].
	  * data is whatever the access driver wrote).  Zero the
	  * buf locally so the game sees deterministic zeros for
	  * this sector, DecodeSubQ then cleanly rejects the all-
	  * zero subchannel (it requires (tmp_q[0] & 0xF) == 1 +
	  * checksum), and CurPosInfo.rel_fad/tno/idx stay at
	  * their last-valid values.  SecPreBuf_In is still set so
	  * the state machine advances rather than spinning on a
	  * persistent read error. */
	 if(!CDIF_ReadRawSector(Cur_CDIF, SecPreBuf, CurSector - 150))
	 {
	  log_cb(RETRO_LOG_WARN, "CDB: sector read failed @ FAD %d\n", CurSector);
	  memset(SecPreBuf, 0, 2352 + 96);
	 }
	 SecPreBuf_In = true;

	 // TODO:(maybe pointless...)
	 //if(SubQBuf_Safe[0] & 0x40)
         // CurPosInfo.fad = SECTOR HEADER
         //else
	 // CurPosInfo.fad = SUBQ STUFF
	 CurPosInfo.fad = CurSector;	
	 if(DecodeSubQ(SecPreBuf + 2352))
	 {
	  CurPosInfo.rel_fad = (BCD_to_U8(SubQBuf[0x3]) * 60 + BCD_to_U8(SubQBuf[0x4])) * 75 + BCD_to_U8(SubQBuf[0x5]);
	  CurPosInfo.tno = (SubQBuf[0x1] >= 0xA0) ? SubQBuf[0x1] : BCD_to_U8(SubQBuf[0x1]);
	  CurPosInfo.idx = BCD_to_U8(SubQBuf[0x2]);
	 }
	}

	DriveCounter += (int64_t)((44100 * 256) / ((SubQBuf_Safe[0] & 0x40) ? 150 : 75)) << 32;
	break;
   }
  }

  if(PeriodicIdleCounter <= 0)
  {
   PeriodicIdleCounter = PeriodicIdleCounter_Reload;

   //
   //
   //
   if(SecPreBuf_In && (DrivePhase == DRIVEPHASE_PLAY || DrivePhase == DRIVEPHASE_PAUSE))
   {
    const bool end_met = CheckEndMet();

    if(DrivePhase == DRIVEPHASE_PAUSE)
    {
     SecPreBuf_In = false;

     if(PauseCounter == 1)
     {
      CurPosInfo.status = STATUS_PAUSE;

      if(end_met && PlayEndIRQType)
      {
       // Don't generate IRQ if we've repeated and there hasn't been a non-end_met sector since.
       if(!(PlayRepeatCounter & 0x80))
        TriggerIRQ(PlayEndIRQType & 0xFFFF);	// May not be right for EFLS with Read File, maybe EFLS is only triggered after the buffer is written?
       PlayEndIRQType = 0;
      }
      PauseCounter = -1;
     }
     else if(PauseCounter == -1)
     {
      CurPosInfo.status = STATUS_PAUSE;

      if(!end_met && FreeBufferCount)
      {
       CurPosInfo.status = STATUS_BUSY;
       DrivePhase = DRIVEPHASE_SEEK_START2;
       DriveCounter = (int64_t)SeekCPIUpdateDelay << 32;
      }
     }
     else
      PauseCounter++;
    }
    else if(end_met)
    {
     SecPreBuf_In = false;
     if(PlayRepeatCounter >= CurPlayRepeat)
     {
      CurSector = CurPosInfo.fad;
      CurPosInfo.status = STATUS_BUSY;
      DrivePhase = DRIVEPHASE_PAUSE;
      PauseCounter = PlayEndIRQType ? 0 : 1;
     }
     else
     {
      if(PlayRepeatCounter < 0xE)
       PlayRepeatCounter++;

      PlayRepeatCounter |= 0x80;
      //
      SeekStart1();
      SeekStart2(0);
     }
    }
    else if((SubQBuf_Safe[0] & 0x40) && !FreeBufferCount)
    {
     SecPreBuf_In = false;
     CurPosInfo.status = STATUS_BUSY;
     DrivePhase = DRIVEPHASE_PAUSE;
     PauseCounter = 0;
    }
    else
    {
     PlayRepeatCounter &= ~0x80;

     if(PlaySectorProcessed)
     {
      CurPosInfo.status = (ScanMode >= 0) ? STATUS_SCAN : STATUS_PLAY;
      PlaySectorProcessed = false;
     }
    }
   }
   //
   //
   //
   PeriodicIdleCounter = PeriodicIdleCounter_Reload;

   if(ResultsRead)
   {
    if(FLS.Active && FLS.DoAuth)
    {
     Results[0] = 0x00FF | (STATUS_PERIODIC << 8);
     Results[1] = 0xFFFF;
     Results[2] = 0xFFFF;
     Results[3] = 0xFFFF;
    }
    else
     MakeReport(false, STATUS_PERIODIC);
   }

   // FIXME: Other ADR types, and correct handling when in STANDBY/STOPPED state?
   SubCodeQBuf[0] = CurPosInfo.ctrl_adr;
   SubCodeQBuf[1] = CurPosInfo.tno;
   SubCodeQBuf[2] = CurPosInfo.idx;
   SubCodeQBuf[3] = CurPosInfo.rel_fad >> 16;
   SubCodeQBuf[4] = CurPosInfo.rel_fad >> 8;
   SubCodeQBuf[5] = CurPosInfo.rel_fad >> 0;
   SubCodeQBuf[6] = 0;	// ? OxFF in some cases...
   SubCodeQBuf[7] = CurPosInfo.fad >> 16;
   SubCodeQBuf[8] = CurPosInfo.fad >> 8;
   SubCodeQBuf[9] = CurPosInfo.fad >> 0;

   TriggerIRQ(HIRQ_SCDQ);
  }
}

void CDB_GetCDDA(uint16_t* outbuf)
{
 outbuf[0] = outbuf[1] = 0;

 // The MPEG card's audio reaches the SCSP through the same external
 // input CD-DA does -- there is one analogue path off the CD block, not
 // two -- so decoded MPEG audio substitutes for the CD-DA sample rather
 // than mixing with it.  Falls through to CD-DA whenever the card is
 // absent or not producing, which is what keeps enabling the option
 // from muting ordinary CD audio.
 if(MPEG_GetAudioSample(outbuf))
  return;

 if(CDDABuf_Count)
 {
  outbuf[0] = CDDABuf[CDDABuf_RP][0];
  outbuf[1] = CDDABuf[CDDABuf_RP][1];

  CDDABuf_RP = (CDDABuf_RP + 1) % CDDABuf_MaxCount;
  CDDABuf_Count--;
 }

 //static int32_t counter = 0;
 //outbuf[0] = (counter & 0xFF) << 6;
 //outbuf[1] = (counter & 0xFF) << 6;
 //counter++;
}

static void ClearPendingSec(void)
{
 //PlayEndIRQPending = 0;
 PlayEndIRQType = 0;

 SecPreBuf_In = false;

 CDDABuf_WP = CDDABuf_RP = 0;
 CDDABuf_Count = 0;
}

sscpu_timestamp_t CDB_Update(sscpu_timestamp_t timestamp)
{
 if(MDFN_UNLIKELY(timestamp < lastts)) { }
 else
 {
  int64_t clocks = (int64_t)(timestamp - lastts) * CDB_ClockRatio;
  lastts = timestamp;

  Drive_Run(clocks);

  MPEG_Update(clocks);

  if(MPEG_IsPresent())
   MPEG_Pull();

  {
   const uint16_t mpeg_hirq = MPEG_TakePendingHIRQ();

   if(MDFN_UNLIKELY(mpeg_hirq))
    TriggerIRQ(mpeg_hirq);
  }

  //
  //
  //
  CommandClockCounter += clocks;
  switch(CommandPhase + CommandPhaseBias)
  {
   for(;;)
   {
    default:
    case __COUNTER__:

    while(!CommandPending)
    {
     if(FLS_Run())
     {
      CMD_EAT_CLOCKS(60);
      TriggerIRQ(HIRQ_EFLS);
      CMD_EAT_CLOCKS(60);
     }
     else
     {
      CMD_YIELD;
     }
    }
    //
    //
    for(unsigned i = 0; i < 4; i++)
     CTR.CD[i] = CData[i];

    CTR.Command = CTR.CD[0] >> 8;
    //
    //
    CMD_EAT_CLOCKS(84); //90);

    if(FLS.Active && FLS.DoAuth)
    {
     BasicResults(0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF);
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_CDSTATUS) //	= 0x00,
    {
     CDStatusResults(false, 0);
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_HWINFO) //	= 0x01,
    {
     // CR2 high byte is the hardware flag word; bit 1 reports an
     // installed MPEG card.  CR3 reports whether that card has been
     // authenticated (see COMMAND_AUTH_DEVICE with CR2 == 1).  Both are
     // zero when no card is configured, which preserves the stock
     // no-card results exactly.
     // CDC_HFLAG_MPEG in SBL 6.01's sega_cdc.h; the hardware flag is
     // CR2's high byte, so the bit lands at 0x0200.
     const uint16_t mpeg_hwflag = MPEG_IsPresent() ? (MPEG_HFLAG_PRESENT << 8) : 0x0000;
     const uint16_t mpeg_auth   = MPEG_GetAuth() ? 0x0001 : 0x0000;

     BasicResults(MakeBaseStatus(false, 0) << 8,
		  0x0002 | mpeg_hwflag,
		  mpeg_auth,
		  0x0600); // TODO: Before INIT: 0xFF00;
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_TOC) //	= 0x02,
    {
     if(DrivePhase == DRIVEPHASE_STARTUP || DT.Active)
      CDStatusResults(false, STATUS_WAIT);
     else
     {
      BasicResults(MakeBaseStatus(false, STATUS_DTREQ) << 8, 0xCC, 0, 0);

      //
      //
      DT.CurBufIndex = 0;
      DT.BufCount = 1;

      DT.InBufOffs = 0;
      DT.InBufCounter = 0xCC;

      DT.TotalCounter = 0;

      DT.FIFO_RP = 0;
      DT.FIFO_WP = 0;
      DT.FIFO_In = 0;

      DT.BufList[0] = 0xFF;

      DT.Writing = false;
      DT.NeedBufFree = false;
      DT.Active = true;
      //
      //
      //
      CMD_EAT_CLOCKS(128);
      TriggerIRQ(HIRQ_DRDY);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_SESSINFO) //	= 0x03,
    {
     if(DrivePhase == DRIVEPHASE_STARTUP)
      CDStatusResults(false, STATUS_WAIT);
     else
     {
      const unsigned sess = CTR.CD[0] & 0xFF;
      uint32_t fad;
      uint8_t rsw;

      if(!sess)
      {
       fad = 150 + toc.tracks[100].lba;
       rsw = 0x01; // Session count;
      }
      else if(sess <= 0x01)
      {
       fad = 0;
       rsw = sess;
      }
      else
      {
       fad = 0xFFFFFF;
       rsw = 0xFF;
      }

      BasicResults(MakeBaseStatus(false, 0) << 8, 0, (rsw << 8) | (fad >> 16), fad);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_INIT) //		= 0x04,
    {
     ClearPendingSec();
     CurPlayEnd = 0x800000;
     CurPlayRepeat = 0;
     CurPosInfo.status = STATUS_BUSY;

     CDStatusResults(false, 0x00);

     //
     if(CTR.CD[0] & 0x01)	// Software reset of CD block
     {
      CMD_EAT_CLOCKS(180);
      SWResetPending = true;

      //
      // If a new command was issued in the time we spent in CMD_EAT_CLOCKS(), process it before we do the software reset
      // down below.
      //
      if(CommandPending)
       continue;
     }

     // TODO TODO TODO
     //  & 0x02;	// Decode subcode RW
     //  & 0x04;	// Ignore mode2 subheader?
     //  & 0x08;	// Retry form2 read
     //  & 0x30;	// CD read speed(unused?)
     //  & 0x80;	// No change?
    }
/*
    //
    //
    //
    else if(CTR.Command == COMMAND_OPEN) //		= 0x05,
    {
    }
*/
    //
    //
    //
    else if(CTR.Command == COMMAND_END_DATAXFER) //	= 0x06,
    {
     if(DT.Active)
     {
      DT.Active = false;

      BasicResults((MakeBaseStatus(false, 0) << 8) | (DT.TotalCounter >> 16), DT.TotalCounter, 0, 0);

      if(DT.Writing)
      {
       Filter_DisconnectInput(DT.FNum);

       for(unsigned i = 0; i < DT.BufCount; i++)
       {
	FilterBuf(DT.FNum, DT.BufList[i]);
       }

       CMD_EAT_CLOCKS(270);
       if(FreeBufferCount == 0)
        TriggerIRQ(HIRQ_BFUL);
       TriggerIRQ(HIRQ_EHST);
      }
      else
      {
       if(DT.NeedBufFree)
       {
        for(unsigned i = 0; i < DT.BufCount; i++)
        {
 	 Buffer_Free(DT.BufList[i]);
        }
       }

       if(DT.BufList[0] < NumBuffers)	// Only trigger EHST HIRQ after transferring partition/sector buffer data.
       {
        CMD_EAT_CLOCKS(130);
        TriggerIRQ(HIRQ_EHST);
       }
      }
      //
      //
      CheckBufPauseResume();
     }
     else
      BasicResults((MakeBaseStatus(false, 0) << 8) | 0xFF, 0xFFFF, 0, 0);
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_PLAY) //		= 0x10,
    {
     uint32_t cmd_psp = ((CTR.CD[0] & 0xFF) << 16) | CTR.CD[1];
     uint32_t cmd_pep = ((CTR.CD[2] & 0xFF) << 16) | CTR.CD[3];
     uint8_t pm = CTR.CD[2] >> 8;

     if(cmd_psp == 0xFFFFFF)
      cmd_psp = PlayCmdStartPos;

     if(cmd_pep == 0xFFFFFF)
      cmd_pep = PlayCmdEndPos;
     else if((cmd_psp & 0x800000) && (cmd_pep & 0x800000))
      cmd_pep = 0x800000 | ((cmd_psp + cmd_pep) & 0x7FFFFF);

     if(((cmd_psp ^ cmd_pep) & 0x800000) && cmd_pep != 0)
      CDStatusResults(true, 0);
     else
     {
      PlayCmdStartPos = cmd_psp;
      PlayCmdEndPos = cmd_pep;

      if(!(pm & 0x70))
       PlayCmdRepCnt = pm & 0x0F;
      //
      CurPosInfo.status = STATUS_BUSY;	// Happens even if (PlayMode & 0x80)...
      CDStatusResults(false, 0);
      //
      //
      StartSeek(PlayCmdStartPos, PlayCmdEndPos, PlayCmdRepCnt, HIRQ_PEND, (bool)(pm & 0x80));
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_SEEK) //		= 0x11,
    {
     CurPosInfo.status = STATUS_BUSY;
     CDStatusResults(false, 0);
     //
     //
     const uint32_t cmd_sp = ((CTR.CD[0] & 0xFF) << 16) | CTR.CD[1];

     if(!cmd_sp)	// Stop
     {
      ClearPendingSec();
      CurPosInfo.is_cdrom = true;
      CurPosInfo.repcount = 0x7F;
      CurPosInfo.status = STATUS_BUSY;
      CurPosInfo.fad = 0xFFFFFF;
      CurPosInfo.rel_fad = 0xFFFFFF;
      CurPosInfo.ctrl_adr = 0xFF;
      CurPosInfo.idx = 0xFF;
      CurPosInfo.tno = 0xFF;

      DrivePhase = DRIVEPHASE_STOPPED;
      DriveCounter = (int64_t)380000 << 32;
     }
     else if(cmd_sp == 0xFFFFFF) // Pause
     {
      if(DrivePhase == DRIVEPHASE_STOPPED)	// TODO: Test
      {
       StartSeek(0x800096, 0x800000, 0, 0, false);
      }

      SecPreBuf_In = -abs(SecPreBuf_In);
      PlayEndIRQType = 0;
      CurPlayEnd = 0x800000;
      CurPlayRepeat = 0;
     }
     else
     {
      StartSeek(cmd_sp, 0x800000, 0, 0, false);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_SCAN) //		= 0x12,
    {
     uint8_t dir = CTR.CD[0] & 0xFF;

     if(dir >= 0x02)
      CDStatusResults(true, 0);
     else
     {
      CurPosInfo.status = STATUS_BUSY;
      CDStatusResults(false, 0);

      StartScan(dir);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_SUBCODE) //	= 0x20,
    {
     if(DT.Active)
      CDStatusResults(false, STATUS_WAIT);
     else
     {
      uint8_t type;

      type = CTR.CD[0] & 0xFF;

      if(type >= 0x02)
       CDStatusResults(true, 0);
      else
      {
       if(type == 0) // Q (TODO: ADR other than 0x1)
       {
        BasicResults(MakeBaseStatus(false, STATUS_DTREQ) << 8, 0x05, 0, 0);
        DT.BufList[0] = 0xFE;
	DT.InBufCounter = 0x05;
       }
       else	// R-W	(TODO)
       {
        BasicResults(MakeBaseStatus(false, STATUS_DTREQ) << 8, 0x0C, 0, 0);

	for(unsigned i = 0; i < 24; i++)
	 SubCodeRWBuf[i] = 0xFF;

        DT.BufList[0] = 0xFD;
	DT.InBufCounter = 0x0C;
       }

       DT.CurBufIndex = 0;
       DT.BufCount = 1;

       DT.InBufOffs = 0;

       DT.TotalCounter = 0;
       DT.FIFO_RP = 0;
       DT.FIFO_WP = 0;
       DT.FIFO_In = 0;

       DT.Writing = false;
       DT.NeedBufFree = false;
       DT.Active = true;
       //
       //
       //
       CMD_EAT_CLOCKS(128);
       TriggerIRQ(HIRQ_DRDY);
      }
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_AUTH_DEVICE)
    {
     uint8_t fnum;

     // CR2 names the device: 0x0000 the disc, 0x0001 the MPEG card.
     // The filter number of a disc authentication is the high byte of CR3.
     fnum = (CTR.CD[2] >> 8);

     if(CTR.CD[1] == 0x0001)
     {
      MPEG_Auth();
      CDStatusResults(false, 0);
      TriggerIRQ(HIRQ_MPED);
     }
     else if(fnum >= 0x18)
      CDStatusResults(true, 0);
     else if(FLS.Active)
      CDStatusResults(false, STATUS_WAIT);
     else
     {
      CDStatusResults(false, 0);
      //
      //
      //
      // TODO: Check DrivePhase == DRIVEPHASE_STARTUP
      if(!(toc.tracks[1].control & SUBQ_CTRLF_DATA))	// Audio CD(CD block must not like PCE/PC-FX ;))
      {
       AuthDiscType = 0x01;
       CMD_EAT_CLOCKS(200);
       TriggerIRQ(HIRQ_EFLS);
      }
      else
      {
       FLS.pnum = fnum;
       FLS.DoAuth = true;
       FLS.Active = true;
      }
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_AUTH)
    {
     if(CTR.CD[1])
      BasicResults(MakeBaseStatus(false, 0) << 8, MPEG_GetAuth(), 0, 0);
     else if(FLS.Active && FLS.DoAuth)
      CDStatusResults(true, 0);
     else
      BasicResults(MakeBaseStatus(false, 0) << 8, AuthDiscType, 0, 0);
    }
    //
    //
    //
    //
    // Read the Saturn program the MPEG card's ROM carries into the
    // partition that filter's true output connects to.  The BIOS sends
    // this once the card has authenticated, to load the Video CD player.
    // CR1's low byte and CR2 give the start in sectors from the start of
    // the program, CR3's high byte the filter, CR4 the sector count; a
    // sector is the current Get Sector Length, and each one is laid out
    // where Get Sector Data reads that length from.  Same register
    // shape as Yabause's Cs2GetMPEGRom.
    //
    else if(CTR.Command == COMMAND_GET_MPEGROM)
    {
     static const uint8_t seclen_offs[4] = { 16, 16, 12, 0 };
     static const uint16_t seclen_size[4] = { 2048, 2336, 2340, 2352 };
     const uint32_t start = ((uint32_t)(CTR.CD[0] & 0xFF) << 16) | CTR.CD[1];
     const uint8_t fnum = CTR.CD[2] >> 8;
     const unsigned count = CTR.CD[3];
     uint32_t prog_size = 0;
     const uint8_t* prog = MPEG_GetProgram(&prog_size);

     if(!prog || !MPEG_GetAuth() || fnum >= 0x18 || Filters[fnum].TrueConn == 0xFF)
      CDStatusResults(true, 0);
     else
     {
      const unsigned pnum = Filters[fnum].TrueConn;
      const uint32_t size = seclen_size[GetSecLen];
      bool stored = false;

      for(unsigned i = 0; i < count && FreeBufferCount; i++)
      {
       const uint64_t pos = (uint64_t)(start + i) * size;
       const uint8_t bfi = Buffer_Allocate(true);
       uint8_t* sd = Buffers[bfi].Data;

       sd[15] = 0x1;	// Mode 1, so a 2048 byte read starts at 16

       if(pos < prog_size)
        memcpy(sd + seclen_offs[GetSecLen], prog + pos, (prog_size - pos) < size ? (prog_size - pos) : size);

       Partition_LinkBuffer(pnum, bfi);
       stored = true;
      }

      MPEG_ProgramRead();
      CDStatusResults(false, 0);
      TriggerIRQ(HIRQ_MPED | (stored ? HIRQ_CSCT : 0));

      // As for sectors off the disc: the buffers ran out, here before
      // every sector asked for was stored or with the last of them, so
      // the host learns the block is full rather than finding fewer
      // sectors than it asked for with nothing said.
      if(FreeBufferCount == 0)
       TriggerIRQ(HIRQ_BFUL);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_SET_CDDEVCONN) //	= 0x30,
    {
     #define fnum (CTR.CD[2] >> 8)

     if(fnum >= 0x18 && fnum != 0xFF)
      CDStatusResults(true, 0);
     else
     {
      SetCDDeviceConn(fnum);

      CDStatusResults(false, 0);

      CMD_EAT_CLOCKS(96);
      TriggerIRQ(HIRQ_ESEL);
     }
     #undef fnum
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_CDDEVCONN) //	= 0x31,
    {
     BasicResults((MakeBaseStatus(false, 0) << 8), 0, CDDevConn << 8, 0);
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_LASTBUFDST) //	= 0x32,
    {
     BasicResults(MakeBaseStatus(false, 0) << 8, 0, LastBufDest << 8, 0);
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_SET_FILTRANGE) //	= 0x40,
    {
     #define fnum (CTR.CD[2] >> 8)

     if(fnum >= 0x18)
      CDStatusResults(true, 0);
     else
     {
      //CMD_EAT_CLOCKS(30);
      {
       const uint32_t fad = ((CTR.CD[0] & 0xFF) << 16) | CTR.CD[1];
       const uint32_t range = ((CTR.CD[2] & 0xFF) << 16) | CTR.CD[3];

       Filter_SetRange(fnum, fad, range);

       CDStatusResults(false, 0);
      }
      CMD_EAT_CLOCKS(96); //211);
      TriggerIRQ(HIRQ_ESEL);
     }
     #undef fnum
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_FILTRANGE) //	= 0x41,
    {
     const unsigned fnum = CTR.CD[2] >> 8;

     if(fnum >= 0x18)
      CDStatusResults(true, 0);
     else
     {
      const uint32_t fad = Filters[fnum].FAD;
      const uint32_t range = Filters[fnum].Range;

      BasicResults((MakeBaseStatus(false, 0) << 8) | (fad >> 16),
		   fad,
		   (fnum << 8) | (range >> 16),
		   range);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_SET_FILTSUBHC) //	= 0x42,
    {
     #define fnum (CTR.CD[2] >> 8)

     if(fnum >= 0x18)
      CDStatusResults(true, 0);
     else
     {
      //CMD_EAT_CLOCKS(30);

      Filters[fnum].Channel = CTR.CD[0] & 0xFF;
      Filters[fnum].SubModeMask = CTR.CD[1] >> 8;
      Filters[fnum].CInfoMask = CTR.CD[1] & 0xFF;
      Filters[fnum].File = CTR.CD[2] & 0xFF;
      Filters[fnum].SubMode = CTR.CD[3] >> 8;
      Filters[fnum].CInfo = CTR.CD[3] & 0xFF;

      CDStatusResults(false, 0);

      CMD_EAT_CLOCKS(96); //211);
      TriggerIRQ(HIRQ_ESEL);
     }
     #undef fnum
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_FILTSUBHC) //	= 0x43,
    {
     const unsigned fnum = CTR.CD[2] >> 8;

     if(fnum >= 0x18)
      CDStatusResults(true, 0);
     else
     {
      const struct FilterS *f = &Filters[fnum];

      BasicResults((MakeBaseStatus(false, 0) << 8) | f->Channel,
		   (f->SubModeMask << 8) | f->CInfoMask,
		   (fnum << 8) | f->File,
		   (f->SubMode << 8) | f->CInfo);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_SET_FILTMODE) //	= 0x44,
    {
     #define fnum (CTR.CD[2] >> 8)

     if(fnum >= 0x18)
      CDStatusResults(true, 0);
     else
     {
      //CMD_EAT_CLOCKS(30);

      Filters[fnum].Mode = CTR.CD[0] & 0xFF;

      if(CTR.CD[0] & 0x80)
       Filter_ResetCond(fnum);

      CDStatusResults(false, 0);

      CMD_EAT_CLOCKS(96); //211);
      TriggerIRQ(HIRQ_ESEL);
     }
     #undef fnum
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_FILTMODE) //	= 0x45,
    {
     const unsigned fnum = CTR.CD[2] >> 8;

     if(fnum >= 0x18)
      CDStatusResults(true, 0);
     else
      BasicResults((MakeBaseStatus(false, 0) << 8) | Filters[fnum].Mode,
		   0,
		   fnum << 8,
		   0);
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_SET_FILTCONN) //	= 0x46,
    {
     #define fnum (CTR.CD[2] >> 8)
     #define fcflags (CTR.CD[0] & 0xFF)
     #define tconn (CTR.CD[1] >> 8)
     #define fconn (CTR.CD[1] & 0xFF)

     if(fnum >= 0x18 || ((fcflags & 0x1) && (tconn >= 0x18) && tconn != 0xFF) || ((fcflags & 0x2) && (fconn >= 0x18) && fconn != 0xFF))
      CDStatusResults(true, 0);
     else
     {
      //CMD_EAT_CLOCKS(41);

      if(fcflags & 0x1)
       Filter_SetTrueConn(fnum, tconn);

      if(fcflags & 0x2)
       Filter_SetFalseConn(fnum, fconn);

      CDStatusResults(false, 0);

      CMD_EAT_CLOCKS(96); //192 + ((fcflags & 0x1) ? 167 : 0) + ((fcflags & 0x2) ? 198 : 0));
      TriggerIRQ(HIRQ_ESEL);
     }
     #undef fconn
     #undef tconn
     #undef fcflags
     #undef fnum
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_FILTCONN) //	= 0x47,
    {
     const unsigned fnum = CTR.CD[2] >> 8;

     if(fnum >= 0x18)
      CDStatusResults(true, 0);
     else
     {
      const struct FilterS *f = &Filters[fnum];

      BasicResults((MakeBaseStatus(false, 0) << 8),
		   (f->TrueConn << 8) | f->FalseConn,
		   fnum << 8,
		   0);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_RESET_SEL) //	= 0x48,
    {
     unsigned rflags;

     rflags = CTR.CD[0] & 0xFF;

     if(!rflags)
     {
      unsigned pnum;

      pnum = CTR.CD[2] >> 8;

      if(pnum >= 0x18)
       CDStatusResults(true, 0);
      else
      {
       Partition_Clear(pnum);

       //CMD_EAT_CLOCKS(34);

       CDStatusResults(false, 0);
       //
       //
       //
       CMD_EAT_CLOCKS(150); //224);
       TriggerIRQ(HIRQ_ESEL);
       //
       //
       CheckBufPauseResume();
      }
     }
     else
     {
      CDStatusResults(false, 0);
      //
      //
      //
      ResetSelPending = rflags;
      //
      // TODO: Accurate timing(while not blocking other command execution and sector reading).
      CMD_EAT_CLOCKS((ResetSelPending & 0xAC) ? 400 : 300);

      //
      // Half-assed handling of goofy games(e.g. USA release of "Independence Day") that issue a Get CD Device Connection command
      // before the Reset Selector command resets it.
      //
      if((ResetSelPending & 0x3C) > 0x20 && CommandPending && (CData[0] >> 8) == COMMAND_GET_CDDEVCONN)
       continue;
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_BUFSIZE) //	= 0x50,
    {
     BasicResults(MakeBaseStatus(false, 0) << 8,
		  FreeBufferCount,
		  0x18 << 8,
		  NumBuffers);
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_SECNUM) //	= 0x51,
    {
     const unsigned pnum = CTR.CD[2] >> 8;

     if(pnum >= 0x18)
     {
      CDStatusResults(true, 0);
     }
     else
     {
      BasicResults(MakeBaseStatus(false, 0) << 8,
		   0,
		   0,
		   Partitions[pnum].Count);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_CALC_ACTSIZE) //	= 0x52,
    {
     unsigned pnum;
     int offs, numsec;

     offs = CTR.CD[1];
     pnum = CTR.CD[2] >> 8;
     numsec = CTR.CD[3];

     if(pnum >= 0x18)
      CDStatusResults(true, 0);
     else
     {
      offs = CTR.CD[1];
      numsec = CTR.CD[3];

      if(offs == 0xFFFF)
       offs = Partitions[pnum].Count - 1;

      if(numsec == 0xFFFF)
       numsec = Partitions[pnum].Count - offs;

      if((DT.Active && DT.Writing) || numsec <= 0 || offs < 0 || (offs + numsec) > (int)Partitions[pnum].Count)
       CDStatusResults(false, STATUS_WAIT);
      else
      {
       CDStatusResults(false, 0);

       //
       {
        uint32_t tmp_accum = 0;
        for(int i = 0, bfi = Partition_GetBuffer(pnum, offs); i < numsec; i++, bfi = Buffers[bfi].Next)
	{
	 const uint8_t* const sd = Buffers[bfi].Data;

	 switch(GetSecLen)
	 {
	  default:
	  case SECLEN_2048:
	  	if((sd[12 + 3] == 0x2) && (sd[16 + 2] & 0x20))	// Mode 2 Form 2
		 tmp_accum += 1162;
		else	// M2F1 and Mode 1(weird tested inconsistency with Get Sector Data command, not that it probably matters)
	 	 tmp_accum += 1024;
		break;

	  case SECLEN_2336: tmp_accum += 1168; break;
	  case SECLEN_2340: tmp_accum += 1170; break;
	  case SECLEN_2352: tmp_accum += 1176; break;
	 }
	}
        CalcedActualSize = tmp_accum;
       }
       //
       CMD_EAT_CLOCKS(240);	// TODO: proper timing(can be surprisingly large for higher numsec)
       TriggerIRQ(HIRQ_ESEL);
      }
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_ACTSIZE) //	= 0x53,
    {
     BasicResults((MakeBaseStatus(false, 0) << 8) | (CalcedActualSize >> 16), CalcedActualSize, 0, 0);
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_SECINFO) //	= 0x54,
    {
     unsigned offs;
     unsigned pnum;

     offs = CTR.CD[1];
     pnum = CTR.CD[2] >> 8;

     if(pnum >= 0x18 || (offs != 0xFFFF && offs >= Partitions[pnum].Count) || Partitions[pnum].Count == 0)
      CDStatusResults(true, 0);
     else
     {
      const int bfi = ((offs == 0xFFFF) ? Partitions[pnum].LastBuf : Partition_GetBuffer(pnum, offs));
      const uint8_t* sd = Buffers[bfi].Data;
      uint32_t fad;
      uint8_t file = 0, chan = 0, submode = 0, cinfo = 0;

      fad = AMSF_to_ABA(BCD_to_U8(sd[12 + 0]), BCD_to_U8(sd[12 + 1]), BCD_to_U8(sd[12 + 2]));
      if(sd[12 + 3] == 0x2)
      {
       file = sd[16];
       chan = sd[17];
       submode = sd[18];
       cinfo = sd[19];
      }

      BasicResults((MakeBaseStatus(false, 0) << 8) | (fad >> 16),
		  fad,
		  (file << 8) | chan,
		  (submode << 8) | cinfo);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_EXEC_FADSRCH) //	= 0x55,
    {
     unsigned offs;
     unsigned pnum;
     uint32_t sfad;

     offs = CTR.CD[1];
     pnum = CTR.CD[2] >> 8;
     sfad = ((CTR.CD[2] & 0xFF) << 16) | CTR.CD[3];

     if(pnum >= 0x18 || (offs != 0xFFFF && offs >= Partitions[pnum].Count) || Partitions[pnum].Count == 0)
      CDStatusResults(true, 0);
     else
     {
      int counter;
      int effoffs, bfi;
      bool match_made;

      FADSearch.spos = 0xFFFF;
      FADSearch.pnum = pnum;
      FADSearch.fad = 0;

      counter = 0;
      effoffs = (offs == 0xFFFF) ? (Partitions[pnum].Count - 1) : offs;
      bfi = Partitions[pnum].FirstBuf;
      match_made = false;

      do
      {
       if(counter >= effoffs)
       {
        const uint8_t* sd = Buffers[bfi].Data;
        const uint32_t fad = AMSF_to_ABA(BCD_to_U8(sd[12 + 0]), BCD_to_U8(sd[12 + 1]), BCD_to_U8(sd[12 + 2]));

        if(fad <= sfad && fad >= (FADSearch.fad + match_made))
        {
         FADSearch.spos = counter;
         FADSearch.fad = fad;
         match_made = true;
        }
       }
       bfi = Buffers[bfi].Next;
       counter++;
      } while(bfi != 0xFF);

      CDStatusResults(false, 0);
      //
      //
      //
      CMD_EAT_CLOCKS(300);
      TriggerIRQ(HIRQ_ESEL);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_FADSRCH) //	= 0x56,
    {
     BasicResults(MakeBaseStatus(false, 0) << 8, FADSearch.spos, (FADSearch.pnum << 8) | (FADSearch.fad >> 16), FADSearch.fad);
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_SET_SECLEN) //	= 0x60,
    {
     const unsigned NewGetSecLen = (CTR.CD[0] & 0xFF);
     const unsigned NewPutSecLen = (CTR.CD[1] >> 8);
     const bool NewGetSecLenBad = NewGetSecLen != 0xFF && (NewGetSecLen < SECLEN__FIRST || NewGetSecLen > SECLEN__LAST);
     const bool NewPutSecLenBad = NewPutSecLen != 0xFF && (NewPutSecLen < SECLEN__FIRST || NewPutSecLen > SECLEN__LAST);

     if(NewGetSecLenBad || NewPutSecLenBad)
     {
      CDStatusResults(true, 0);
     }
     else
     {
      if(NewGetSecLen != 0xFF)
       GetSecLen = NewGetSecLen;

      if(NewPutSecLen != 0xFF)
       PutSecLen = NewPutSecLen;

      CDStatusResults(false, 0);
      TriggerIRQ(HIRQ_ESEL);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_SECDATA || CTR.Command == COMMAND_DEL_SECDATA || CTR.Command == COMMAND_GETDEL_SECDATA) //	= 0x61, 0x62, 0x63
    {
     unsigned pnum;
     int offs, numsec;

     pnum = CTR.CD[2] >> 8;
     if(pnum >= 0x18)
      CDStatusResults(true, 0);
     else
     {
      offs = CTR.CD[1];
      numsec = CTR.CD[3];

      if(offs == 0xFFFF)
       offs = Partitions[pnum].Count - 1;

      if(numsec == 0xFFFF)
       numsec = Partitions[pnum].Count - offs;

      if((DT.Active && CTR.Command != COMMAND_DEL_SECDATA) || numsec <= 0 || offs < 0 || (offs + numsec) > (int)Partitions[pnum].Count)
       CDStatusResults(false, STATUS_WAIT);
      else
      {
       int sbfi;

       sbfi = Partition_GetBuffer(pnum, offs);

       if(CTR.Command != COMMAND_DEL_SECDATA)
       {
        for(int i = 0, bfi = sbfi; i < numsec; i++)
        {
         const int next_bfi = Buffers[bfi].Next;
	 DT.BufList[i] = bfi;
	 if(CTR.Command == COMMAND_GETDEL_SECDATA)
          Partition_UnlinkBuffer(pnum, bfi);
         bfi = next_bfi;
        }

        CDStatusResults(false, STATUS_DTREQ);

        DT.Writing = false;
        DT.NeedBufFree = (CTR.Command == COMMAND_GETDEL_SECDATA);
        DT.CurBufIndex = 0;
        DT.BufCount = numsec;

        DT_SetIBOffsCount(Buffers[DT.BufList[0]].Data);

        DT.TotalCounter = 0;

        DT.FIFO_RP = 0;
        DT.FIFO_WP = 0;
        DT.FIFO_In = 0;

        for(unsigned i = 0; i < 5; i++)
 	 DT_ReadIntoFIFO();

        DT.Active = true;
       }
       else
        CDStatusResults(false, 0);

       //
       //
       //
       if(CTR.Command == COMMAND_DEL_SECDATA)
       {
        for(int i = 0, bfi = sbfi; i < numsec; i++)
        {
         const int next_bfi = Buffers[bfi].Next;
         Partition_UnlinkBuffer(pnum, bfi);
	 Buffer_Free(bfi);
         bfi = next_bfi;
        }

        CMD_EAT_CLOCKS(485);
        TriggerIRQ(HIRQ_EHST);
	//
	//
	CheckBufPauseResume();
       }
       else
       {
        CMD_EAT_CLOCKS(460);
        TriggerIRQ(HIRQ_DRDY);
       }
      }
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_PUT_SECDATA) //	= 0x64,
    {
     unsigned fnum, numsec;

     fnum = CTR.CD[2] >> 8;
     numsec = CTR.CD[3];

     if(fnum >= 0x18)
     {
      CDStatusResults(true, 0);
     }
     else if(numsec == 0 || numsec > FreeBufferCount || DT.Active)
     {
      CDStatusResults(false, STATUS_WAIT);
     }
     else
     {
      Filter_DisconnectInput(fnum);

      CDStatusResults(false, STATUS_DTREQ);

      DT.Writing = true;
      DT.NeedBufFree = false;
      DT.FNum = fnum;
      DT.CurBufIndex = 0;
      for(unsigned i = 0; i < numsec; i++)
      {
       DT.BufList[i] = Buffer_Allocate(true);
      }

      DT.BufCount = numsec;

      DT_SetIBOffsCount(NULL);

      DT.TotalCounter = 0;

      DT.FIFO_RP = 0;
      DT.FIFO_WP = 0;
      DT.FIFO_In = 0;
      DT.Active = true;
      //
      //
      //
      CMD_EAT_CLOCKS(300);
      TriggerIRQ(HIRQ_DRDY);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_COPY_SECDATA || CTR.Command == COMMAND_MOVE_SECDATA) //	= 0x65,  =0x66
    {
     unsigned dst_fnum, src_pnum;

     dst_fnum = CTR.CD[0] & 0xFF;
     src_pnum = CTR.CD[2] >> 8;

     if(src_pnum >= 0x18 || dst_fnum >= 0x18)
      CDStatusResults(true, 0);
     else
     {
      int src_offs, numsec;

      src_offs = CTR.CD[1];
      numsec = CTR.CD[3];

      if(src_offs == 0xFFFF)
       src_offs = Partitions[src_pnum].Count - 1;

      if(numsec == 0xFFFF)
       numsec = Partitions[src_pnum].Count - src_offs;

      if(DT.Active || numsec <= 0 || (numsec > (int)FreeBufferCount && CTR.Command != COMMAND_MOVE_SECDATA) || src_offs < 0 || (src_offs + numsec) > (int)Partitions[src_pnum].Count)
       CDStatusResults(false, STATUS_WAIT);
      else
      {
       Filter_DisconnectInput(dst_fnum);

       for(int i = 0, bfi = Partition_GetBuffer(src_pnum, src_offs); i < numsec; i++)
       {
        const uint8_t* bufdata = Buffers[bfi].Data;
        const int next_bfi = Buffers[bfi].Next;

        if(CTR.Command == COMMAND_MOVE_SECDATA)
        {
         Partition_UnlinkBuffer(src_pnum, bfi);
         FilterBuf(dst_fnum, bfi);
        }
        else
	{
	 int abfi = Buffer_Allocate(false);
	
	 memcpy(Buffers[abfi].Data, bufdata, sizeof(Buffers[abfi].Data));

         FilterBuf(dst_fnum, abfi);
	}

        bfi = next_bfi;
       }
       CDStatusResults(false, 0);
       //
       //
       // TODO: Accurate timing(while not blocking other command execution and sector reading).  Note that "move sector data" is much faster than "copy sector data".
       CMD_EAT_CLOCKS(300);
       if(FreeBufferCount == 0)
        TriggerIRQ(HIRQ_BFUL);
       TriggerIRQ(HIRQ_ECPY);
      }
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_COPYERR) //	= 0x67,
    {
     // TODO: Implement if we ever implement proper asynch copy/moving
     BasicResults((MakeBaseStatus(false, 0) << 8) | 0x00, 0, 0, 0);
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_CHANGE_DIR) //	= 0x70,
    {
     bool reject;
     uint8_t fnum;
     uint32_t fileid;
     uint32_t fiaoffs;

     fnum = (CTR.CD[2] >> 8);
     fileid = ((CTR.CD[2] & 0xFF) << 16) | CTR.CD[3];
     fiaoffs = (fileid < 2) ? fileid : (2 + fileid - FileInfoOffs);

     reject = false;

     if(fnum >= 0x18)
      reject = true;

     if(fileid != 0xFFFFFF)
     {
      if(!FileInfoValid)
       reject = true;
      else if(fileid >= 2 && (fileid < FileInfoOffs || fileid >= (FileInfoOffs + FileInfoValidCount)))
       reject = true;
      else if(!(FileInfo[fiaoffs].attr & 0x2))	// FIXME: test XA directory flag too?
       reject = true;
     }

     if(FLS.Active)
      CDStatusResults(false, STATUS_WAIT);
     else if(reject)
      CDStatusResults(true, 0);
     else if(fileid == 0)	// NOP, kind of(even when FileInfoOffs > 2, interestingly)
     {
      CDStatusResults(false, 0);
      CMD_EAT_CLOCKS(400);
      TriggerIRQ(HIRQ_EFLS);
     }
     else
     {
      CDStatusResults(false, 0);
      //
      //
      FLS.fioffs = 2;
      FLS.fiaoffs = (fileid == 0xFFFFFF) ? 0xFFFFFF : fiaoffs;
      FLS.pnum = fnum;
      FLS.DoAuth = false;
      FLS.Active = true;
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_READ_DIR) //	= 0x71,
    {
     uint8_t fnum;
     uint32_t start_fileid;

     fnum = (CTR.CD[2] >> 8);
     start_fileid = ((CTR.CD[2] & 0xFF) << 16) | CTR.CD[3];

     if(start_fileid < 2)
      start_fileid = 2;

     if(FLS.Active)
      CDStatusResults(false, STATUS_WAIT);
     else if(fnum >= 0x18 || !FileInfoValid)
      CDStatusResults(true, 0);
     // TODO: else if(start_fileid > FileInfoOffs && !FileInfoMore)
     else
     {
      CDStatusResults(false, 0);
      //
      //
      //
      FLS.fioffs = start_fileid;
      FLS.fiaoffs = 0;
      FLS.pnum = fnum;

      FLS.DoAuth = false;
      FLS.Active = true;
      //
      // Check (attr & 2) first?  and & 0x80 for XA?
      //
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_FSSCOPE) //	= 0x72,
    {
     if(FLS.Active)	// Maybe add a specific check for directory reading?  (Will have to if we chain READ_FILE into FLS.Active someday for whatever reason)
      CDStatusResults(false, STATUS_WAIT);
     else if(!FileInfoValid)
      CDStatusResults(true, 0);
     else
     {
      BasicResults((MakeBaseStatus(false, 0) << 8),
		FileInfoValidCount,
		(!FileInfoMore << 8) | (FileInfoOffs >> 16),
		FileInfoOffs);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_GET_FINFO) //	= 0x73,
    {
     uint32_t fileid;
     bool reject;

     fileid = ((CTR.CD[2] & 0xFF) << 16) | CTR.CD[3];

     reject = false;
     reject |= !FileInfoValid;
     reject |= (fileid != 0xFFFFFF && (fileid >= 2 && (fileid < FileInfoOffs || fileid >= (FileInfoOffs + FileInfoValidCount))));
     reject |= (fileid == 0xFFFFFF && !FileInfoValidCount);

     if(FLS.Active || DT.Active)
      CDStatusResults(false, STATUS_WAIT);
     else if(reject)
      CDStatusResults(true, 0);
     else
     {
      DT.CurBufIndex = 0;
      DT.BufCount = 1;

      if(fileid == 0xFFFFFF)
      {
       DT.InBufOffs = 6 * 2;
       DT.InBufCounter = 6 * FileInfoValidCount;
      }
      else
      {
       const uint32_t fiaoffs = (fileid < 2) ? fileid : (2 + fileid - FileInfoOffs);

       DT.InBufOffs = 6 * fiaoffs;
       DT.InBufCounter = 6;
      }

      DT.TotalCounter = 0;

      DT.FIFO_RP = 0;
      DT.FIFO_WP = 0;
      DT.FIFO_In = 0;

      DT.BufList[0] = 0xF0;

      DT.Writing = false;
      DT.NeedBufFree = false;
      DT.Active = true;

      BasicResults(MakeBaseStatus(false, STATUS_DTREQ) << 8, DT.InBufCounter, 0, 0);
      //
      //
      //
      // TODO(also need some changes in CDB_Read()): for(unsigned i = 0; i < 5; i++)
      //  DT_ReadIntoFIFO();

      CMD_EAT_CLOCKS(128);
      TriggerIRQ(HIRQ_DRDY);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_READ_FILE) //	= 0x74,
    {
     uint32_t offset;
     uint32_t fileid;
     uint8_t fnum;

     offset = ((CTR.CD[0] & 0xFF) << 16) | CTR.CD[1];
     fileid = ((CTR.CD[2] & 0xFF) << 16) | CTR.CD[3];
     fnum = CTR.CD[2] >> 8;

     if(FLS.Active)
      CDStatusResults(false, STATUS_WAIT);
     else if(fnum >= 0x18 || !FileInfoValid || (fileid >= 2 && (fileid < FileInfoOffs || fileid >= (FileInfoOffs + FileInfoValidCount))))
      CDStatusResults(true, 0);
     else
     {
      CDStatusResults(false, 0);

      Partition_Clear(fnum);

      const uint32_t fiaoffs = (fileid < 2) ? fileid : (2 + fileid - FileInfoOffs);
      uint32_t start_fad = (FileInfoS_fad(&FileInfo[fiaoffs]) + offset) & 0xFFFFFF;
      uint32_t sec_count = ((FileInfoS_size(&FileInfo[fiaoffs]) + 2047) >> 11) - offset;	// FIXME: Check offset versus ifile size.

      SetCDDeviceConn(fnum);
      Filter_SetTrueConn(fnum, fnum);
      Filter_SetFalseConn(fnum, 0xFF);
      Filter_SetRange(fnum, start_fad, sec_count);	// Not sure if correct for XA interleaved files...

      Filters[fnum].Mode = MODE_SEL_FADR | MODE_SEL_FILE;
      Filters[fnum].File = FileInfo[fiaoffs].fnum;

      Filters[fnum].Channel = 0;
      Filters[fnum].SubMode = 0;
      Filters[fnum].SubModeMask = 0;
      Filters[fnum].CInfo = 0;
      Filters[fnum].CInfoMask = 0;
      //
      StartSeek(0x800000 | start_fad, 0x800000 | ((start_fad + sec_count) & 0x7FFFFF), 0, HIRQ_EFLS, false);
     }
    }
    //
    //
    //
    else if(CTR.Command == COMMAND_ABORT_FILE) //	= 0x75,
    {
     // TODO: Does tray opening during a file operation trigger HIRQ_EFLS?
     CDStatusResults(false, 0);

     FLS.Abort = true;
    }
    //
    //
    //
    else if(MPEG_CMD_IS_MPEG(CTR.Command))
    {
     uint16_t mpeg_res[4]  = { 0, 0, 0, 0 };
     uint16_t mpeg_hirq    = 0;

     MPEG_Command(CTR.Command, CTR.CD, MakeBaseStatus(false, 0), mpeg_res, &mpeg_hirq);

     BasicResults(mpeg_res[0], mpeg_res[1], mpeg_res[2], mpeg_res[3]);

     if(mpeg_hirq)
      TriggerIRQ(mpeg_hirq);
    }
    else
    {
     ResultsRead = false;
     CommandPending = false;
    }

    if(ResetSelPending)
    {
     const unsigned rflags = ResetSelPending;
     ResetSelPending = false;

     for(unsigned pnum = 0; pnum < 0x18; pnum++)
     {
      if(rflags & 0x04)	// Initialize all partition data
      {
       Partition_Clear(pnum);
      }

      // TODO: Initialize all partition output connectors.
      //       Has to do with MPEG decoding, copy/move sector data
      //       commands, and maybe some other commands too?
      if(rflags & 0x08)
      {

      }

      if(rflags & 0x10)	// Initialize all filter conditions
      {
       Filter_ResetCond(pnum);
      }

      if(rflags & 0x20)	// Initialize all filter input connectors
      {
       if(pnum == CDDevConn)
	CDDevConn = 0xFF;

       if(Filters[pnum].FalseConn < 0x18)
        Filters[pnum].FalseConn = 0xFF;
      }

      if(rflags & 0x40) // Initialize all true output connectors
      {
       Filters[pnum].TrueConn = pnum;
      }

      if(rflags & 0x80) // Initialize all false output connectors
      {
       Filters[pnum].FalseConn = 0xFF;
      }
     }

     TriggerIRQ(HIRQ_ESEL);
     //
     //
     //
     CheckBufPauseResume();
    }

    if(SWResetPending)
    {
     SWResetPending = false;
     SWReset();

     CMD_EAT_CLOCKS(8192 - 180);

     SWResetHIRQDeferred = HIRQ_MPED | HIRQ_EFLS | HIRQ_ECPY | HIRQ_EHST | HIRQ_ESEL | HIRQ_CMOK;
     // If a stupid game(Tenchi Muyou Ryououki Gokuraku) tries to run a new command after the Initialize command's software reset process
     // begins but before it finishes, delay software reset HIRQ bit setting until the command generates its own HIRQ_CMOK(effectively collapsing two HIRQ_CMOKs
     // into one HIRQ_CMOK in the process).
     if(!CommandPending)
     {
      TriggerIRQ(SWResetHIRQDeferred);
      SWResetHIRQDeferred = 0;
     }
    }

    continue;
    //
    //
    //
    case -1 + CommandPhaseBias:

    CMD_EAT_CLOCKS(4880000);

    StandbyTime = 0;
    ECCEnable = 0xFF;
    RetryCount = 1;
    CommandPending = false;
    SWResetPending = false;
    SWResetHIRQDeferred = 0;
    ResetSelPending = false;
    ResultsRead = true;

    memset(&DT, 0, sizeof(DT));

    PlayCmdStartPos = 0;	// TODO: Test for correct value.
    PlayCmdEndPos = 0;	// TODO: Test for correct value.
    PlayCmdRepCnt = 0;	// TODO: ...

    CurPlayRepeat = 0;	// TODO: . . .
    PlayRepeatCounter = 0;

    ScanMode = -1;
    ScanCounter = 0;

    DriveCounter = (int64_t)1000 << 32;
    DrivePhase = DRIVEPHASE_EJECTED_WAITING;

    memset(TOC_Buffer, 0xFF, sizeof(TOC_Buffer));	// TODO: confirm 0xFF(or 0x00?)

    AuthDiscType = 0x00;
    FileInfoValid = false;
    RootDirInfoValid = false;
    PeriodicIdleCounter = PeriodicIdleCounter_Reload;

    CurPosInfo.status = STATUS_OPEN;
    CurPosInfo.is_cdrom = false;
    CurPosInfo.fad = 0xFFFFFF;
    CurPosInfo.rel_fad = 0xFFFFFF;
    CurPosInfo.ctrl_adr = 0xFF;
    CurPosInfo.idx = 0xFF;
    CurPosInfo.tno = 0xFF;

    CDDABuf_WP = 0;
    CDDABuf_RP = 0;
    CDDABuf_Count = 0;

    //
    //
    SWReset();

    CurPosInfo.status = STATUS_BUSY;	// FIXME(so it's set long enough from POV of program)
    CurPosInfo.is_cdrom = false;
    CurSector = 0;

    Results[0] = 0x0043;
    Results[1] = 0x4442;
    Results[2] = 0x4c4f;
    Results[3] = 0x434b;
    ResultsRead = false;
    TriggerIRQ(HIRQ_CMOK | HIRQ_DCHG | HIRQ_ESEL | HIRQ_EHST | HIRQ_MPED | HIRQ_ECPY | HIRQ_EFLS);
    continue;
   }
  }
  CommandGetOut:;
  //
  //
  //

  //RunFLS(clocks);
 }

 assert(DriveCounter > 0);

 {
  int64_t net = -CommandClockCounter;

  if(DriveCounter < net)
   net = DriveCounter;

  if(PeriodicIdleCounter < net)
   net = PeriodicIdleCounter;

  return timestamp + (net + CDB_ClockRatio - 1) / CDB_ClockRatio;
 }
}

void CDB_ResetTS(void)
{
 lastts = 0;
}

uint16_t CDB_Read(uint32_t offset)
{
 uint16_t ret = 0; //0xFFFF;

 switch(offset)
 {
  case 0x0:
	if(DT.Active && !DT.Writing)
	{
	 if(DT.InBufCounter > 0)
	  DT_ReadIntoFIFO();

	 ret = DT.FIFO[DT.FIFO_RP];
	 DT.FIFO_RP = (DT.FIFO_RP + 1) % (sizeof(DT.FIFO) / sizeof(DT.FIFO[0]));
	 DT.FIFO_In -= (bool)DT.FIFO_In;
	 //
	}
	break;

  case 0x2:	// HIRQ
	ret = HIRQ;
	break;

  case 0x3:	// HIRQ mask
	ret = HIRQ_Mask;
	break;

  case 0x6: ret = Results[0];  break;
  case 0x7: ret = Results[1];  break;
  case 0x8: ret = Results[2];  break;
  case 0x9: ret = Results[3];  ResultsRead = true; break;
 }

 return ret;
}

void CDB_Write_DBM(uint32_t offset, uint16_t DB, uint16_t mask)
{
 sscpu_timestamp_t nt = CDB_Update(SH7095_mem_timestamp);

 switch(offset)
 {
  case 0x0:
	if(DT.Active && DT.Writing)
	{
	 if(DT.InBufCounter > 0)
	 {
	  DT.FIFO[DT.FIFO_WP] = (DT.FIFO[DT.FIFO_WP] &~ mask) | (DB & mask);
	  DT.FIFO_WP = (DT.FIFO_WP + 1) % (sizeof(DT.FIFO) / sizeof(DT.FIFO[0]));
	  DT.FIFO_In++;

	  {
	   uint8_t *bp__ = &Buffers[DT.BufList[DT.CurBufIndex]].Data[DT.InBufOffs << 1];
	   uint16_t v__ = DT.FIFO[DT.FIFO_RP];
	   bp__[0] = v__ >> 8;
	   bp__[1] = v__;
	  }
          DT.InBufOffs++;
	  DT.FIFO_RP = (DT.FIFO_RP + 1) % (sizeof(DT.FIFO) / sizeof(DT.FIFO[0]));
	  DT.FIFO_In--;

	  DT.InBufCounter--;
	  DT.TotalCounter++;

	  if(!DT.InBufCounter)
	  {
	   DT.CurBufIndex++;
	   if(DT.CurBufIndex < DT.BufCount)
	   {
	    DT_SetIBOffsCount(NULL);
	   }
	  }
	 }
	 //
	}
	break;

  case 0x2:
	HIRQ = HIRQ & (DB | ~mask);
	RecalcIRQOut();
	break;

  case 0x3:
	HIRQ_Mask = (HIRQ_Mask &~ mask) | (DB & mask);
	RecalcIRQOut();
	break;

  case 0x6:
	CData[0] = (CData[0] &~ mask) | (DB & mask);
	break;

  case 0x7:
	CData[1] = (CData[1] &~ mask) | (DB & mask);
	break;

  case 0x8:
	CData[2] = (CData[2] &~ mask) | (DB & mask);
	break;

  case 0x9:
	CData[3] = (CData[3] &~ mask) | (DB & mask);
	if(mask == 0xFFFF)
	{
	 CommandPending = true;
	 nt = SH7095_mem_timestamp + 1;
	}
	break;
 }

 SS_SetEventNT(&events[SS_EVENT_CDB], nt);
}

void CDB_StateAction(StateMem* sm, const unsigned load, const bool data_only)
{
 SFORMAT StateRegs[] =
 {
  SFVAR(GetSecLen),
  SFVAR(PutSecLen),

  SFVAR(AuthDiscType),

  SFVAR(HIRQ),
  SFVAR(HIRQ_Mask),
  SFPTR16N(&(CData)[0], (sizeof(CData) / sizeof(uint16_t)), "CData"),
  SFPTR16N(&(Results)[0], (sizeof(Results) / sizeof(uint16_t)), "Results"),

  SFVAR(CommandPending),
  SFVAR(SWResetHIRQDeferred),
  SFVAR(SWResetPending),
  SFVAR(ResetSelPending),

  SFVAR(CDDevConn),
  SFVAR(LastBufDest),

  //
  //
  SFPTR8N(&(Buffers->Data)[0], (sizeof(Buffers->Data) / sizeof(uint8_t)), NumBuffers, sizeof(*Buffers), Buffers, "Buffers->Data"),
  SFVAR(Buffers->Prev, NumBuffers, sizeof(*Buffers), Buffers),
  SFVAR(Buffers->Next, NumBuffers, sizeof(*Buffers), Buffers),
  //
  //
  SFVAR(Filters->Mode, 0x18, sizeof(*Filters), Filters),
  SFVAR(Filters->TrueConn, 0x18, sizeof(*Filters), Filters),
  SFVAR(Filters->FalseConn, 0x18, sizeof(*Filters), Filters),

  SFVAR(Filters->FAD, 0x18, sizeof(*Filters), Filters),
  SFVAR(Filters->Range, 0x18, sizeof(*Filters), Filters),

  SFVAR(Filters->Channel, 0x18, sizeof(*Filters), Filters),
  SFVAR(Filters->File, 0x18, sizeof(*Filters), Filters),

  SFVAR(Filters->SubMode, 0x18, sizeof(*Filters), Filters),
  SFVAR(Filters->SubModeMask, 0x18, sizeof(*Filters), Filters),

  SFVAR(Filters->CInfo, 0x18, sizeof(*Filters), Filters),
  SFVAR(Filters->CInfoMask, 0x18, sizeof(*Filters), Filters),
  //
  //
  SFVAR(Partitions->FirstBuf, 0x18, sizeof(*Partitions), Partitions),
  SFVAR(Partitions->LastBuf, 0x18, sizeof(*Partitions), Partitions),
  SFVAR(Partitions->Count, 0x18, sizeof(*Partitions), Partitions),

  SFVAR(FirstFreeBuf),
  SFVAR(FreeBufferCount),

  SFVAR(FADSearch.fad),
  SFVAR(FADSearch.spos),
  SFVAR(FADSearch.pnum),

  SFVAR(CalcedActualSize),

  SFVAR(lastts),
  SFVAR(CommandPhase),
  //SFVAR(CommandYield),
  SFVAR(CommandClockCounter),

  SFVAR(CTR.Command),
  SFPTR16N(&(CTR.CD)[0], (sizeof(CTR.CD) / sizeof(uint16_t)), "CTR.CD"),

  SFVAR(DT.Active),
  SFVAR(DT.Writing),
  SFVAR(DT.NeedBufFree),

  SFVAR(DT.CurBufIndex),
  SFVAR(DT.BufCount),

  SFVAR(DT.InBufOffs),
  SFVAR(DT.InBufCounter),

  SFVAR(DT.TotalCounter),

  SFVAR(DT.FNum),

  SFPTR16N(&(DT.FIFO)[0], (sizeof(DT.FIFO) / sizeof(uint16_t)), "DT.FIFO"),
  SFVAR(DT.FIFO_RP),
  SFVAR(DT.FIFO_WP),
  SFVAR(DT.FIFO_In),

  SFPTR8N(&(DT.BufList)[0], (sizeof(DT.BufList) / sizeof(uint8_t)), "DT.BufList"),

  SFVAR(StandbyTime),
  SFVAR(ECCEnable),
  SFVAR(RetryCount),

  SFVAR(ResultsRead),

  SFVAR(SeekIndexPhase),
  SFVAR(CurSector),
  SFVAR(DrivePhase),

  SFVAR(DriveCounter),
  SFVAR(PeriodicIdleCounter),

  SFVAR(PauseCounter),
  SFVAR(PlaySectorProcessed),

  SFVAR(PlayRepeatCounter),
  SFVAR(CurPlayRepeat),

  SFVAR(CurPlayStart),
  SFVAR(CurPlayEnd),
  SFVAR(PlayEndIRQType),
  //static uint32_t PlayEndIRQPending;

  SFVAR(PlayCmdStartPos),
  SFVAR(PlayCmdEndPos),
  SFVAR(PlayCmdRepCnt),

  SFVAR(ScanMode),
  SFVAR(ScanCounter),

  SFPTR16N(&(CDDABuf)[0][0], (sizeof(CDDABuf) / sizeof(uint16_t)), "&CDDABuf[0][0]"),
  SFVAR(CDDABuf_RP),
  SFVAR(CDDABuf_WP),
  SFVAR(CDDABuf_Count),

  SFPTR8N(&(SecPreBuf)[0], (sizeof(SecPreBuf) / sizeof(uint8_t)), "SecPreBuf"),
  SFVAR(SecPreBuf_In),

  SFPTR8N(&(TOC_Buffer)[0], (sizeof(TOC_Buffer) / sizeof(uint8_t)), "TOC_Buffer"),

  SFVAR(CurPosInfo.status),
  SFVAR(CurPosInfo.fad),
  SFVAR(CurPosInfo.rel_fad),
  SFVAR(CurPosInfo.ctrl_adr),
  SFVAR(CurPosInfo.idx),
  SFVAR(CurPosInfo.tno),

  SFVAR(CurPosInfo.is_cdrom),
  SFVAR(CurPosInfo.repcount),

  SFPTR8N(&(SubCodeQBuf)[0], (sizeof(SubCodeQBuf) / sizeof(uint8_t)), "SubCodeQBuf"),
  SFPTR8N(&(SubCodeRWBuf)[0], (sizeof(SubCodeRWBuf) / sizeof(uint8_t)), "SubCodeRWBuf"),

  SFPTR8N(&(SubQBuf)[0], (sizeof(SubQBuf) / sizeof(uint8_t)), "SubQBuf"),
  SFPTR8N(&(SubQBuf_Safe)[0], (sizeof(SubQBuf_Safe) / sizeof(uint8_t)), "SubQBuf_Safe"),
  SFVAR(SubQBuf_Safe_Valid),

  /* `vs` is the macro parameter (struct lvalue, e.g. *FileInfo
   * or RootDirInfo).  Both SFPTR8N strings must stringify the
   * parameter with `#vs` -- the literal "(vs).fad_be" form below
   * was wrong: it produced the same string regardless of which
   * SFFIS() invocation expanded it, so both invocations
   * registered duplicate SFORMAT entries under the same name.
   *
   * MakeSFMap silently overwrote FileInfo's entry with
   * RootDirInfo's during load-map construction, so on state
   * load the saved FileInfo[] array was discarded and the slot
   * was filled with RootDirInfo's data; on state save, FileInfo
   * was written to disk under a key that was then overwritten
   * by RootDirInfo's chunk at the same key.
   *
   * The SFVAR((vs).unit_size, ...) entries below are NOT affected
   * by this bug -- SFVAR's stringification (`#x` inside SFVAR4_)
   * happens after macro substitution of `vs`, so each invocation
   * produces a different name ((*FileInfo).unit_size vs
   * (RootDirInfo).unit_size).
   *
   * Old savestates wrote two chunks under the "(vs).fad_be" key;
   * with the fix in place the new key names will not be found in
   * those files and FileInfo[]/RootDirInfo will load as their
   * power-on defaults.  FileInfo[] is a CD-filesystem cache that
   * the IOS repopulates on next directory access, so user-visible
   * impact is limited to one extra directory read after loading a
   * pre-fix savestate. */
  #define SFFIS(vs, tc)						\
	SFPTR8N(&((vs).fad_be)[0], (sizeof((vs).fad_be) / sizeof(uint8_t)), tc, sizeof(vs), &vs, "(" #vs ").fad_be"),		\
	SFPTR8N(&((vs).size_be)[0], (sizeof((vs).size_be) / sizeof(uint8_t)), tc, sizeof(vs), &vs, "(" #vs ").size_be"),		\
	SFVAR((vs).unit_size, tc, sizeof(vs), &vs),		\
	SFVAR((vs).gap_size, tc, sizeof(vs), &vs),		\
	SFVAR((vs).fnum, tc, sizeof(vs), &vs),			\
	SFVAR((vs).attr, tc, sizeof(vs), &vs)

  SFFIS(*FileInfo, 256),
  SFVAR(FileInfoValid),
  SFVARN(FileInfoValidCount, "FLS.FileInfoValidCount"),
  SFVARN(FileInfoOffs, "FLS.FileInfoOffs"),
  SFVAR(FileInfoMore),

  SFFIS(RootDirInfo, 1),
  SFVAR(RootDirInfoValid),
  #undef SFFIS

  SFVAR(FLS.Active),
  SFVAR(FLS.DoAuth),
  SFVAR(FLS.Abort),
  SFVAR(FLS.Phase),
  SFVAR(FLS.pnum),
  SFVAR(FLS.fioffs),
  SFVAR(FLS.fiaoffs),
  SFPTR8N(&(FLS.pbuf)[0], (sizeof(FLS.pbuf) / sizeof(uint8_t)), "FLS.pbuf"),
  SFVAR(FLS.pbuf_offs),
  SFVAR(FLS.pbuf_read_i),
  SFVAR(FLS.total_counter),
  SFVAR(FLS.total_max),
  SFPTR8N(&(FLS.record)[0], (sizeof(FLS.record) / sizeof(uint8_t)), "FLS.record"),
  SFVAR(FLS.record_counter),

  SFEND
 };

 MDFNSS_StateAction(sm, load, data_only, StateRegs, "CDB", false);

 if(load)
 {
  if(load < 0x00102600)
  {
   if(DrivePhase == DRIVEPHASE_PLAY && SecPreBuf_In)
    CurSector--;

   if(CurPosInfo.status == STATUS_PAUSE && DrivePhase == DRIVEPHASE_PLAY)
   {
    DrivePhase = DRIVEPHASE_PAUSE;
    PauseCounter = -1;
   }
  }

  if(load < 0x00102800)
  {
   ScanMode = -1;
   ScanCounter = 0;
   //
   if(!AuthDiscType)
    AuthDiscType = 0x04;

   if(FLS.Active)
   {
    FLS.Phase = 0;

    FLS.fioffs = FileInfoOffs;
    FLS.fiaoffs = 0xFFFFFF;

    // Very flawed, may not work.
    if(RootDirInfoValid)
    {
     const uint32_t fad = Filters[FLS.pnum % 0x18].FAD;

     if(FileInfoS_fad(&RootDirInfo) != fad)
     {
      for(unsigned i = 0; i < 256; i++)
      {
       if(FileInfoS_fad(&FileInfo[i]) == fad)
       {
        FLS.fiaoffs = i;
        break;
       }
      }
     }
    }
   }
  }

  if(!FLS.Active)
   FLS.Phase = 0;
  //
  //
  //

  // FIXME: Sanitizing!
  //
  //
  //
  bool need_reset_buffers = false;

  for(unsigned i = 0; i < 0x18; i++)
  {
   __typeof__(Partitions[i]) *p = &Partitions[i];

   if(p->FirstBuf >= NumBuffers && p->FirstBuf != 0xFF)
    need_reset_buffers = true;
   else if(p->LastBuf >= NumBuffers && p->LastBuf != 0xFF)
    need_reset_buffers = true;
   //Partitions[i].Count = 0;
  }

  for(unsigned i = 0; i < NumBuffers; i++)
  {
   struct BufferT *b = &Buffers[i];

   if(b->Prev >= NumBuffers && b->Prev != 0xFF)
    need_reset_buffers = true;
   else if(b->Next >= NumBuffers && b->Next != 0xFF)
    need_reset_buffers = true;
  }

  if(need_reset_buffers)
   ResetBuffers();

  //
  // Filter connection sanitization. Each Filter's TrueConn / FalseConn
  // is a uint8_t holding a partition index in [0, 0x18) or the sentinel
  // 0xFF ("not connected"). The command processor (Set Filter
  // Connection, line ~2843) validates these values on the way in, but
  // a save state could carry any uint8_t. The values feed:
  //
  //   - Partition_LinkBuffer(Filters[cur].TrueConn, bfsidx)
  //       in FilterBuf, which indexes Partitions[] -- so an invalid
  //       TrueConn here is an out-of-bounds write of a uint8_t to
  //       memory adjacent to the Partitions[0x18] array.
  //
  //   - cur = Filters[cur].FalseConn; then Filters[cur].*
  //       in the FilterBuf chain walk, which indexes Filters[] -- so
  //       an invalid FalseConn here is an out-of-bounds read on the
  //       next iteration AND a propagated invalid index into the
  //       TrueConn write described above.
  //
  // Reject anything outside [0, 0x18) ∪ {0xFF} by reverting it to the
  // 0xFF sentinel. This is the same behaviour as
  // Filter_DisconnectInput()'s reset path, so the side effects are
  // already understood by callers.
  //
  // CDDevConn is similarly used as a filter chain entry point by
  // FilterBuf (line 2043, FilterBuf(CDDevConn, ...)); sanitize it the
  // same way.
  //
  for(unsigned i = 0; i < 0x18; i++)
  {
   struct FilterS *f = &Filters[i];
   if(f->TrueConn >= 0x18 && f->TrueConn != 0xFF)
    f->TrueConn = 0xFF;
   if(f->FalseConn >= 0x18 && f->FalseConn != 0xFF)
    f->FalseConn = 0xFF;
  }
  if(CDDevConn >= 0x18 && CDDevConn != 0xFF)
   CDDevConn = 0xFF;

  // Drive state machine sanitization.
  //
  // DrivePhase is loaded as int32_t from the state file. The drive loop
  // (Drive_Run -> switch(DrivePhase)) handles every value the
  // emulation can legitimately produce, but the switch has no default
  // case and several enum values either go unused (DRIVEPHASE_SCAN)
  // or are "frozen" states relying on DriveCounter == INT64_MAX to
  // keep the `while(DriveCounter <= 0)` loop from entering
  // (DRIVEPHASE_RESETTING). A crafted save state that combines a
  // small DriveCounter with one of those (or any out-of-enum) values
  // makes the loop body a no-op while the loop condition stays true:
  // CDB_Update never returns. Pinning the phase to RESETTING with the
  // counters set to INT64_MAX is exactly the recovery path
  // CDB_ResetCD uses, so reuse it.
  switch(DrivePhase)
  {
   case DRIVEPHASE_STOPPED:
   case DRIVEPHASE_PLAY:
   case DRIVEPHASE_SEEK_START3:
   case DRIVEPHASE_SEEK:
   case DRIVEPHASE_EJECTED0:
   case DRIVEPHASE_EJECTED1:
   case DRIVEPHASE_EJECTED_WAITING:
   case DRIVEPHASE_STARTUP:
   case DRIVEPHASE_SEEK_START1:
   case DRIVEPHASE_SEEK_START2:
   case DRIVEPHASE_PAUSE:
    break;
   case DRIVEPHASE_RESETTING:
    // Valid but only safe with INT64_MAX counters; enforce that.
    DriveCounter = 0x7FFFFFFFFFFFFFFFLL;
    PeriodicIdleCounter = 0x7FFFFFFFFFFFFFFFLL;
    break;
   default:
    DrivePhase = DRIVEPHASE_RESETTING;
    DriveCounter = 0x7FFFFFFFFFFFFFFFLL;
    PeriodicIdleCounter = 0x7FFFFFFFFFFFFFFFLL;
    break;
  }

  // GetSecLen / PutSecLen are uint8_t fed straight to the DTW_OffsTab /
  // DTW_CountTab 4-entry lookup arrays in DT_SetIBOffsCount (Writing
  // mode, line ~1101) and to a switch with constants 0..3 (non-Writing
  // mode). The runtime command Set Sector Length validates incoming
  // values, but state load can carry any uint8_t. Any value outside
  // [SECLEN__FIRST, SECLEN__LAST] is rejected the same way the
  // command processor rejects it.
  if(GetSecLen > SECLEN__LAST)
   GetSecLen = SECLEN_2048;
  if(PutSecLen > SECLEN__LAST)
   PutSecLen = SECLEN_2048;
  //
  //
  //
  if(DT_CheckSanity() != 1)
  {
   memset(&DT, 0, sizeof(DT));
   DT.Active = false;
  }

  if(FLS_CheckSanity() != 1)
  {
   memset(&FLS, 0, sizeof(FLS));
   FLS.Active = false;
  }
  //
  //
  CDDABuf_RP %= CDDABuf_MaxCount;
  CDDABuf_WP %= CDDABuf_MaxCount;
 }

 // Optional section, so states written without a card configured load
 // into a build with one and vice versa.
 MPEG_StateAction(sm, load, data_only);
}

