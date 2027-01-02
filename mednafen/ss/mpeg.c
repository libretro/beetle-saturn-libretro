/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* mpeg.c - Video CD Card (MPEG card) emulation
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
   What lives here.

   The host-visible control plane: the CD block command surface for
   0x90-0xAF, the card's mode, connection, stream, image and display
   state, the interrupt register and its mask, authentication and
   savestates.

   The decode path, entirely on libretro-common codecs.  rmpeg1_ps
   demultiplexes the Program Stream that MPEG_FeedSector() receives --
   unless the connection is on an elementary-stream layer, in which case
   it is bypassed -- and the selected substreams go to rmpeg1_video and
   rmp3, clocked by MPEG_Update() off the CD block's own clock.

   What this file contributes beyond routing is glue: substream
   selection, 4:2:0 to RGB555 conversion in integer arithmetic, the
   luma plane the luminance key needs, an audio ring, the display
   geometry mapping the VDP2 compositor uses (MPEG_MapRow / MPEG_MapCol
   in the header), and the status fields the command surface reports.

   Two consumers live outside: vdp2_render.c composites the picture as
   VDP2's external background, in NBG1's layer slot, and cdb.c pulls
   decoded audio into the SCSP's external input via CDB_GetCDDA().

   Not modelled: the image and sector transfer commands 0xA7-0xAA, which
   would move decoded planes through CD block partitions.  Their
   register layouts are recovered and commented at their dispatch sites.

   Deliberately NOT modelled as a CartInfo -- see the header comment.
*/

#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <boolean.h>
#include <retro_inline.h>

#include <streams/file_stream.h>
#include <formats/rmpeg1_ps.h>
#include <formats/rmpeg1_video.h>
#include <formats/rmp3.h>

#include "../state.h"
#include "../mednafen-types.h"

#include "mpeg.h"

/* The Sega/Victor cards carry a 512 KiB mask ROM holding the Video CD
   player program.  Accept anything up to that; short images are zero
   padded, longer ones are truncated with the tail ignored. */
#define MPEG_ROM_SIZE 0x80000

#define MPEG_AUTH_PROGRAM 0x0300

/* Elementary stream FIFOs, downstream of the demuxer.  The card has
   2 MiB of DRAM split between the two streams and the frame buffers;
   the split is programmable via the buffer-number fields of
   SET_CONNECTION, which is recorded but not yet acted on. */
#define MPEG_VFIFO_SIZE (256 * 1024)
#define MPEG_AFIFO_SIZE (64  * 1024)

/*
   How much elementary stream the card holds before it stops taking
   sectors from its buffer partition.  CD-ROM data always comes off the
   disc at double speed, faster than a movie plays, so the card has to
   leave sectors in the CD block until it has room: the partition then
   fills and the drive pauses, as it does for any full buffer.

   The video figure is a little over three times the largest MPEG-1
   constrained-parameters VBV (40 KiB), so a large I picture never waits
   on the next sector.  The audio figure is a few hundred milliseconds
   of Layer II at Video CD rates.  Both leave a whole sector of headroom
   below the FIFO size, so nothing taken is ever dropped.
*/
#define MPEG_VFIFO_HOLD (128 * 1024)
#define MPEG_AFIFO_HOLD (16  * 1024)
#define MPEG_SECTOR_MAX 2324

/* Decoded audio the card keeps ahead of the SCSP, in sample pairs.
   Decoding stops while the ring holds this much, so audio leaves the
   FIFO at the rate it is played. */
#define MPEG_ARING_HOLD (4 * 1152)

/* Demuxer input buffer.  rmpeg1_ps requires at least the 65541-byte
   worst-case packet; give it room for a few sectors beyond that so a
   single MPEG_FeedSector() call never has to be split. */
#define MPEG_DEMUX_CAPACITY (96 * 1024)

/* Decoded audio ring, in interleaved stereo sample pairs.  rmp3 emits
   1152 frames at a time and the SCSP drains at its own cadence, so this
   only has to absorb the mismatch: half a second is generous. */
#define MPEG_ARING_FRAMES 22050

typedef struct
{
 uint8_t  audcon;
 uint8_t  audlay;
 uint8_t  audbufnum;
 uint8_t  vidcon;
 uint8_t  vidlay;
 uint8_t  vidbufnum;
} MPEG_Connection;

typedef struct
{
 uint8_t  audstm;
 uint8_t  audstmid;
 uint8_t  audchannum;
 uint8_t  vidstm;
 uint8_t  vidstmid;
 uint8_t  vidchannum;
} MPEG_Stream;

typedef struct
{
 uint8_t  vidplaymode;
 uint8_t  dectimingmode;
 uint8_t  outmode;
 uint8_t  slmode;
} MPEG_Mode;

typedef struct
{
 uint8_t *data;
 uint32_t size;
 uint32_t rp;
 uint32_t wp;
 uint32_t count;
} MPEG_FIFO;

/*
 *
 * State
 *
 */

static bool     Present;
static uint8_t *CardROM;
static uint32_t CardROMSize;

/* 0 = unauthenticated, 2 = authenticated, plus MPEG_AUTH_PROGRAM once
   0xE2 has read the program out. */
static uint16_t AuthState;

/* The card is on: INIT with CR2 bit 0 set on an authenticated card turns
   it on, and INIT without it turns it off. */
static bool CardOn;

/* MPEG interrupt register.  24 bits wide: CR1's low byte carries bits
   23..16 and CR2 carries bits 15..0.  Bit assignments are SBL 6.01's
   CDC_MPINT_*, mirrored into mpeg.h. */
static uint32_t IntFlags;
static uint32_t IntMask;

/* HIRQ bits owed to the CD block, drained by MPEG_TakePendingHIRQ(). */
static uint16_t PendingHIRQ;

/* Edge detectors, so a level condition raises its factor once rather
   than on every decode. */
static bool SeqSeen;

/* Rolling window for the video elementary stream start-code scanner.
   Holds the last three bytes seen so a 000001h prefix split across two
   FIFO writes is still recognised. */
static uint32_t SCWindow;
static bool VideoStarted;
static bool AudioStarted;
static bool VideoReady;
static bool AudioReady;
static uint32_t LastVideoErrors;

static MPEG_Mode        Mode;
static MPEG_Connection  Con[2];   /* [0] = current, [1] = next */
static MPEG_Stream      Stm[2];   /* [0] = current, [1] = next */

/* Fields the card echoes back in every MPEG status report. */
static uint8_t  ActionStatus;

/*
   Transfer block operating state of each stream, CDC_MPASTV_* for video
   and the same values shifted down for audio (SBL CD communication I/F,
   MPEG part, 5.1.2, Table 5.1).  Registering a current connection takes
   a stopped stream to preparation; sectors reaching the decoder take it
   to transfer; a forced termination, a natural end with no next
   connection, or MpInit take it back to stop.  The preparation
   thresholds (two sectors, then STD buffer + 16 KiB for video) and the
   restoration state are not modelled: the first sector taken moves a
   stream to transfer.
*/
static uint8_t  VState;
static uint8_t  AState;
static uint16_t VCounter;
static uint8_t  PictureInfo;
static uint8_t  AudioStatus;
static uint16_t VideoStatus;

/*
   SET_DECMETHOD state.  Pause and freeze are intervals in decode
   periods: 0 holds, 1 runs at normal speed, larger values step every N.
   Pause gates whether a new picture is decoded at all; freeze gates
   whether a decoded picture reaches the display, which is what makes
   strobe playback differ from slow playback.
*/
static uint8_t  AudioMute;
static uint16_t PauseIntvl;
static uint16_t FreezeIntvl;
static uint16_t PauseCount;
static uint16_t FreezeCount;

/* temporal_reference of the last decoded picture, reported by
   GET_TIMECODE alongside the picture type. */
static uint8_t  TemporalRef;

/*
   Per-frame-buffer image window, set by SET_IMAGE.  This is the region
   of a frame buffer that READ_IMAGE and WRITE_IMAGE transfer, which is
   independent of the display window SET_WINDOW controls: one is what
   the host copies, the other is what VDP2 shows.
*/
static struct
{
 uint16_t x, y;
 uint16_t w, h;
} ImgWin[MPEG_NUM_FBUF];

/* Frame buffer most recently addressed by SET_IMAGE.  GET_IMAGE takes
   no frame buffer number, so it reports on whichever one was last set
   up -- which is how the SBL sequence uses it. */
static uint8_t  ImgFB;
static uint32_t LSIRegs[2];

static MPEG_DisplayState Display;

static MPEG_FIFO VFIFO;
static MPEG_FIFO AFIFO;

/* System layer.  Owned here rather than by the CD block: on real
   hardware the CD block hands the card whole sectors and the card does
   its own demultiplexing. */
static rmpeg1_ps_t   *Demux;
static rmpeg1_video_t *Video;
static rmp3_stream_t  *Audio;

/* Decoded audio ring.  Stereo s16 pairs; mono streams are duplicated on
   the way in so the drain side never has to care. */
static int16_t  *ARing;
static uint32_t  ARing_RP, ARing_WP, ARing_Count;
static uint32_t  AudioRate, AudioChannels;

/* Scratch for one rmp3 frame before it is folded into the ring. */
static int16_t   APCM[RMP3_MAX_SAMPLES_PER_FRAME];

/* SCSP-side pull state.  ARatePhase is 16.16; one output sample
   consumes ARateStep input samples.  At the Video CD's 44.1 kHz that is
   exactly 1.0 and the accumulator degenerates to a straight pull. */
#define MPEG_SCSP_RATE 44100

static uint32_t ARatePhase;
static uint32_t ARateStep = 1U << 16;
static int16_t  ACur[2];
static bool     ACurValid;

static uint64_t VideoPTS;

/*
   Start-up, from CDC_MpPlay (SBL CD communication I/F, MPEG part, 20.7).
   In automatic transfer mode video starts "when data of STD buffer size
   + 16KB is stored", the STD buffer being the sequence header's
   vbv_buffer_size, and audio when two sectors are stored.  In
   synchronous playback mode "decoding starts when the first picture of
   the video is displayed" for audio.  Forced transfer starts each
   stream at once.  PLAY's mode bytes follow CDC_MpPlay's argument
   order: playback mode in CR1's low byte, audio and video transfer
   modes in CR2.  SYNC and AUTO are the initial values and are taken to
   be 0, FORCE and INDP 1.
*/
#define MPEG_STD_EXTRA (16 * 1024)
#define MPEG_SYNC_WAIT 120

static uint8_t  PlayMode;      /* 0 = synchronous, 1 = independent */
static uint8_t  TransferModeA; /* 0 = automatic, 1 = forced */
static uint8_t  TransferModeV;
static uint8_t  VPrepSectors;
static uint8_t  APrepSectors;
static uint32_t VBVBytes;      /* 0 until a sequence header is seen */
static uint8_t  SeqHdr[8];
static uint8_t  SeqHdrFill = 8;
static uint32_t SyncWait;
static uint32_t ASyncWait;     /* picture periods audio has waited for video */

/*
   End of a video sequence.  rmpeg1_video holds an I or P picture back
   until the next reference arrives, so the last picture of a sequence,
   and the only one of a still, comes out only once the decoder is told
   the stream has ended.  The sequence_end_code marks that point.
*/
static bool SeqEndPending;

/*
   End of the audio stream.  rmp3 decodes a frame only once it holds a
   full window of input, or once it is told no more is coming
   (rmp3_stream_set_eof), so the last frames of a stream stay inside it
   until then.  AEndBytes counts what is left in AFIFO of the stream that
   ended; RunAudio hands those over, declares the end, and resets the
   decoder for whatever follows.
*/
static bool AEndPending;
static uint32_t AEndBytes;

static void AudioInputEnded(void)
{
   if(AEndPending)
      return;

   AEndPending = true;
   AEndBytes   = AFIFO.count;
}

/* OUT_DECSYNC received in host-synchronised decoding: decode the next
   picture as soon as it is complete, not only at the strobe. */
static bool DecodePending;
static uint64_t AudioPTS;
static uint64_t LastSCR;

/* Dropped-payload counters.  With sectors taken through
   MPEG_WantsSector() these stay at zero; a nonzero value means a
   connection that does not delete what it takes, which still feeds at
   the disc's rate. */
static uint32_t VDropped;
static uint32_t ADropped;

/* Set once SET_WINDOW supplies an explicit size, after which the
   decoded picture no longer drives the window geometry. */
static bool WindowSizeSet;

/*
   Window values registered by SET_WINDOW.  Each CDC_MpSetWin* call
   carries a change flag: OFF registers the value, ON applies every
   registered value (SBL CD communication I/F, MPEG part, 22.2-22.6).
   So a caller can stage several window changes and have them take
   effect together.
*/
static struct
{
 uint16_t src_x, src_y;
 uint16_t rat_x, rat_y;
 uint16_t x, y;
 uint16_t w, h;
 uint16_t ofs_x, ofs_y;
 bool     size_set;
} WinReg;

/* Decode clock.  Accumulates the 32.32 fixed-point CD block clocks
   MPEG_Update() is handed and fires one decode per frame period.  The
   period follows the sequence header once one has been parsed; until
   then it runs at NTSC rate, which is what a Video CD without a
   readable header would have been anyway. */
#define MPEG_CDB_CLOCK 11289600
#define MPEG_CATCHUP_FRAMES 4

static int64_t  FrameAccum;
static uint32_t FrameRateNum = 30000;
static uint32_t FrameRateDen = 1001;

/*
   Decoded picture.

   The VDP2 render thread draws the card's picture straight out of the
   RGB555 planes and, for the luminance key, the decoder's own luma
   plane; nothing copies either for it.  RGB555 is double buffered:
   MPEG_LatchFrame(), called by VDP2 at the start of a frame, marks the
   front plane as the one being drawn, and the emulation thread only ever
   writes the other one, then makes it the front.  The decoder keeps the
   front picture's planes and the latched one's by a hold each, and
   decodes on into others: the luma VDP2 reads stays as it is, and the
   front picture's planes are there for a SET_FADE to make new RGB from.
   Both the latch and every write happen on the emulation thread, so the
   indices and holds need no atomics; the render thread only ever sees
   the latched planes, and only after VDP2REND_EndFrame has waited for
   the previous frame's lines.
*/
#define MPEG_PIC_PIXELS   (MPEG_MAX_WIDTH * MPEG_MAX_HEIGHT)

static uint8_t  *FrameMem;          /* one allocation backs both RGB planes */
static uint16_t *FrameRGB[2];
static uint8_t   RGBFront, RGBLatched;
/* The front and the latched picture as the decoder gave them out, and
   the holds that keep them there; -1 for none.  The two share a hold
   while they are the same picture. */
static rmpeg1_video_frame_t PicFront, PicLatched;
static int       HoldFront = -1, HoldLatched = -1;
static bool      FrameItpCH;        /* CDC_MPITP_CH the chroma was converted with */
static uint32_t  FrameW, FrameH;
static bool      FrameValid;

static void ResetSync(void)
{
   VPrepSectors = 0;
   APrepSectors = 0;
   VBVBytes     = 0;
   SeqHdrFill   = 8;
   SyncWait     = 0;
   ASyncWait    = 0;
   SeqEndPending = false;
   DecodePending = false;
}

/*
 *
 * FIFO helpers
 *
 */

static MDFN_COLD bool FIFO_Alloc(MPEG_FIFO *f, uint32_t size)
{
   f->data = (uint8_t*)malloc(size);
   if(!f->data)
      return false;

   f->size  = size;
   f->rp    = 0;
   f->wp    = 0;
   f->count = 0;
   memset(f->data, 0, size);

   return true;
}

static MDFN_COLD void FIFO_Free(MPEG_FIFO *f)
{
   if(f->data)
      free(f->data);
   f->data  = NULL;
   f->size  = 0;
   f->rp    = 0;
   f->wp    = 0;
   f->count = 0;
}

static MDFN_COLD void FIFO_Clear(MPEG_FIFO *f)
{
   f->rp    = 0;
   f->wp    = 0;
   f->count = 0;
}

/* Copy up to len bytes from the front without consuming them.  The
   decoders take a contiguous window, and a ring's front may wrap, so
   the caller stages into a flat buffer and reports back how much was
   actually consumed via FIFO_Drop(). */
static MDFN_HOT uint32_t FIFO_Peek(const MPEG_FIFO *f, uint8_t *dst, uint32_t len)
{
   uint32_t rp  = f->rp;
   uint32_t got = 0;

   if(!f->data)
      return 0;

   if(len > f->count)
      len = f->count;

   while(len)
   {
      uint32_t chunk = f->size - rp;

      if(chunk > len)
         chunk = len;

      memcpy(dst + got, f->data + rp, chunk);

      rp   = (rp + chunk) % f->size;
      got += chunk;
      len -= chunk;
   }

   return got;
}

/* The front len bytes as one run for a decoder to read: lent where they
   lie in the ring, and gathered into stage only when the ring's end
   splits them. */
static MDFN_HOT const uint8_t *FIFO_Window(const MPEG_FIFO *f, uint8_t *stage, uint32_t len)
{
   if(!f->data || !len)
      return stage;

   if(f->rp + len <= f->size)
      return f->data + f->rp;

   FIFO_Peek(f, stage, len);

   return stage;
}

static MDFN_HOT void FIFO_Drop(MPEG_FIFO *f, uint32_t len)
{
   if(!f->data)
      return;

   if(len > f->count)
      len = f->count;

   f->rp     = (f->rp + len) % f->size;
   f->count -= len;
}

/* Writes as much as will fit and drops the remainder.  A real card
   would apply backpressure through the CD block's buffer-full path;
   until the decoders exist there is nothing draining these, so dropping
   is the only option that does not deadlock. */
static MDFN_HOT uint32_t FIFO_Write(MPEG_FIFO *f, const uint8_t *src, uint32_t len)
{
   uint32_t space;
   uint32_t dropped = 0;

   if(!f->data)
      return len;

   space = f->size - f->count;
   if(len > space)
   {
      dropped = len - space;
      len     = space;
   }

   while(len)
   {
      uint32_t chunk = f->size - f->wp;

      if(chunk > len)
         chunk = len;

      memcpy(f->data + f->wp, src, chunk);

      f->wp     = (f->wp + chunk) % f->size;
      f->count += chunk;
      src      += chunk;
      len      -= chunk;
   }

   return dropped;
}

/* The audio input buffer is emptied: AFIFO and the part of it rmp3
   has already taken in. */
static void ClearAudioInput(void)
{
   FIFO_Clear(&AFIFO);
   AEndPending = false;

   if(Audio)
      rmp3_stream_reset(Audio);
}

/*
 *
 * Lifecycle
 *
 */

bool MPEG_Init(RFILE *rom_fp)
{
   /* Defensive: CDB_Init() can run again on a second content load
      without an intervening CDB_Kill().  Without this the ROM and both
      FIFOs would be silently leaked. */
   MPEG_Kill();

   Present     = true;
   CardROM     = NULL;
   CardROMSize = 0;
   FrameMem    = NULL;
   Demux       = NULL;
   Video       = NULL;
   Audio       = NULL;
   ARing       = NULL;

   memset(&VFIFO, 0, sizeof(VFIFO));
   memset(&AFIFO, 0, sizeof(AFIFO));

   if(rom_fp)
   {
      int64_t len;

      filestream_seek(rom_fp, 0, RETRO_VFS_SEEK_POSITION_END);
      len = filestream_tell(rom_fp);
      filestream_seek(rom_fp, 0, RETRO_VFS_SEEK_POSITION_START);

      if(len > 0)
      {
         if(len > MPEG_ROM_SIZE)
            len = MPEG_ROM_SIZE;

         CardROM = (uint8_t*)malloc(MPEG_ROM_SIZE);
         if(!CardROM)
            goto fail;

         memset(CardROM, 0, MPEG_ROM_SIZE);

         if(filestream_read(rom_fp, CardROM, (int64_t)len) != len)
         {
            free(CardROM);
            CardROM = NULL;
         }
         else
            CardROMSize = MPEG_ROM_SIZE;
      }
   }

   if(!FIFO_Alloc(&VFIFO, MPEG_VFIFO_SIZE))
      goto fail;

   if(!FIFO_Alloc(&AFIFO, MPEG_AFIFO_SIZE))
      goto fail;

   Demux = rmpeg1_ps_init(MPEG_DEMUX_CAPACITY);
   if(!Demux)
      goto fail;

   Video = rmpeg1_video_init();
   if(!Video || !rmpeg1_video_set_holds(Video, 2))
      goto fail;

   Audio = rmp3_stream_new();
   if(!Audio)
      goto fail;

   ARing = (int16_t*)malloc(MPEG_ARING_FRAMES * 2 * sizeof(int16_t));
   if(!ARing)
      goto fail;

   memset(ARing, 0, MPEG_ARING_FRAMES * 2 * sizeof(int16_t));

   /* Allocated once here and never resized: the largest picture fits,
      so nothing is allocated while a movie plays. */
   FrameMem = (uint8_t*)calloc(2 * MPEG_PIC_PIXELS, sizeof(uint16_t));
   if(!FrameMem)
      goto fail;

   FrameRGB[0] = (uint16_t*)FrameMem;
   FrameRGB[1] = FrameRGB[0] + MPEG_PIC_PIXELS;

   /* Nothing is latched yet; writes go to plane 0 first. */
   RGBFront   = 0;
   RGBLatched = 1;

   MPEG_Reset(true);

   return true;

fail:
   MPEG_Kill();
   return false;
}

void MPEG_Kill(void)
{
   if(Demux)
      rmpeg1_ps_free(Demux);
   Demux = NULL;

   if(Video)
      rmpeg1_video_free(Video);
   Video       = NULL;
   HoldFront   = -1;
   HoldLatched = -1;

   if(Audio)
      rmp3_stream_free(Audio);
   Audio = NULL;

   if(ARing)
      free(ARing);
   ARing = NULL;

   FIFO_Free(&VFIFO);
   FIFO_Free(&AFIFO);

   if(CardROM)
      free(CardROM);
   CardROM     = NULL;
   CardROMSize = 0;

   if(FrameMem)
      free(FrameMem);
   FrameMem    = NULL;
   FrameRGB[0] = FrameRGB[1] = NULL;

   Present = false;
}

void MPEG_Reset(bool powering_up)
{
   unsigned i;

   AuthState    = 0;
   CardOn       = false;

   IntFlags     = 0;
   IntMask      = 0;
   PendingHIRQ  = 0;

   SeqSeen         = false;
   SCWindow        = 0;
   VideoStarted    = false;
   AudioStarted    = false;
   VideoReady      = false;
   AudioReady      = false;
   LastVideoErrors = 0;

   Mode.vidplaymode   = 0;
   Mode.dectimingmode = 0;
   Mode.outmode       = 0;
   Mode.slmode        = 0;

   for(i = 0; i < 2; i++)
   {
      Con[i].audcon    = 0x00;
      Con[i].audlay    = 0x00;
      Con[i].audbufnum = 0xFF;
      Con[i].vidcon    = 0x00;
      Con[i].vidlay    = 0x00;
      Con[i].vidbufnum = 0xFF;

      Stm[i].audstm     = 0x00;
      Stm[i].audstmid   = 0x00;
      Stm[i].audchannum = 0x00;
      Stm[i].vidstm     = 0x00;
      Stm[i].vidstmid   = 0x00;
      Stm[i].vidchannum = 0x00;
   }

   VState       = MPEG_ASTV_STOP;
   AState       = MPEG_ASTV_STOP;
   ActionStatus = MPEG_ASTV_STOP | MPEG_ASTD_STOP | MPEG_ASTA_STOP;
   VCounter     = 0;
   PictureInfo  = 0;
   AudioStatus  = MPEG_STA_BEMPTY;
   VideoStatus  = MPEG_STV_BEMPTY;

   AudioMute    = MPEG_MUT_DFL;
   PauseIntvl   = MPEG_INTVL_NORMAL;
   FreezeIntvl  = MPEG_INTVL_NORMAL;
   PauseCount   = 0;
   FreezeCount  = 0;
   TemporalRef  = 0;

   memset(ImgWin, 0, sizeof(ImgWin));
   ImgFB = 0;

   memset(LSIRegs, 0, sizeof(LSIRegs));

   memset(&Display, 0, sizeof(Display));
   Display.w = 352;   /* CDC_MpSetWinDsiz initial value */
   Display.h = 240;
   /* CDC_MpSetWinFrat: initial value 01H, magnification 1. */
   Display.rat_x = 0x0001;
   Display.rat_y = 0x0001;

   memset(&WinReg, 0, sizeof(WinReg));
   WinReg.w     = Display.w;
   WinReg.h     = Display.h;
   WinReg.rat_x = Display.rat_x;
   WinReg.rat_y = Display.rat_y;

   FIFO_Clear(&VFIFO);
   FIFO_Clear(&AFIFO);
   AEndPending = false;

   if(Demux)
      rmpeg1_ps_reset(Demux);

   if(Video)
      rmpeg1_video_reset(Video);

   /* rmp3's streaming context has no reset entry point, so recycle it.
      Failure leaves Audio NULL, which RunAudio() already tolerates --
      video keeps working without sound rather than the card dying. */
   if(Audio)
   {
      rmp3_stream_free(Audio);
      Audio = rmp3_stream_new();
   }

   ARing_RP      = 0;
   ARing_WP      = 0;
   ARing_Count   = 0;
   AudioRate     = 0;
   AudioChannels = 0;
   ARatePhase    = 0;
   ARateStep     = 1U << 16;
   ACur[0]       = 0;
   ACur[1]       = 0;
   ACurValid     = false;

   WindowSizeSet = false;
   FrameAccum    = 0;
   FrameRateNum = 30000;
   FrameRateDen = 1001;

   VideoPTS = RMPEG1_PS_NO_PTS;
   ResetSync();
   PlayMode      = 0;
   TransferModeA = 0;
   TransferModeV = 0;
   AudioPTS = RMPEG1_PS_NO_PTS;
   LastSCR  = RMPEG1_PS_NO_PTS;
   VDropped = 0;
   ADropped = 0;

   FrameW     = 0;
   FrameH     = 0;
   /* The planes themselves are left alone: nothing reads them while
      FrameValid is clear, and VDP2 may still be drawing the latched
      ones for the frame in progress. */
   FrameValid = false;
   (void)powering_up;
}

bool MPEG_IsPresent(void)
{
   return Present;
}

const uint8_t *MPEG_GetROM(uint32_t *size)
{
   if(size)
      *size = CardROMSize;
   return CardROM;
}

const uint8_t *MPEG_GetProgram(uint32_t *size)
{
   uint32_t base;

   if(size)
      *size = 0;

   if(!CardROM)
      return NULL;

   base = 8 + (((uint32_t)CardROM[0] << 24) | ((uint32_t)CardROM[1] << 16)
             | ((uint32_t)CardROM[2] << 8) | CardROM[3]);

   if(base >= CardROMSize)
      return NULL;

   if(size)
      *size = CardROMSize - base;

   return CardROM + base;
}

/*
 *
 * Authentication
 *
 */

void MPEG_Auth(void)
{
   /* The card authenticates only if its firmware ROM is present.  A
      card with no ROM is exactly the case a user hits when they enable
      the option without supplying the firmware, and reporting success
      there would send the BIOS off to run a player that is not
      there. */
   AuthState = CardROM ? 2 : 0;
}

void MPEG_ProgramRead(void)
{
   if(AuthState)
      AuthState |= MPEG_AUTH_PROGRAM;
}

uint16_t MPEG_GetAuth(void)
{
   return AuthState;
}

/*
 *
 * Command dispatch
 *
 */

/*
   Raise interrupt factors.

   HIRQ_MPST is what tells the host to go and read GET_INTERRUPT -- SBL
   names it "notification of MPEG interrupt status" -- so it follows the
   factors the mask selects.  Without this a title that waits
   on a decode-complete interrupt hangs at exactly the point where
   everything else is working, which is why it is raised here rather
   than anywhere convenient.
*/
static void RaiseInt(uint32_t bits)
{
   IntFlags |= bits;

   /* Each time a factor under its mask bit is set, also one the host
      has not read since it was last set. */
   if(bits & IntMask)
      PendingHIRQ |= MPEG_HIRQ_MPST;
}

uint16_t MPEG_TakePendingHIRQ(void)
{
   const uint16_t ret = PendingHIRQ;

   PendingHIRQ = 0;

   return ret;
}

static void ApplyGain(void);
static void RunAudio(void);

static void UpdateActionStatus(void)
{
   ActionStatus = VState | (AState << 4)
                | ((VState == MPEG_ASTV_STOP) ? MPEG_ASTD_STOP : 0);
}

static void MPEGReport(uint8_t base_status, uint16_t out[4])
{
   out[0] = ((uint16_t)base_status << 8) | ActionStatus;
   out[1] = VCounter;
   out[2] = ((uint16_t)PictureInfo << 8) | AudioStatus;
   out[3] = VideoStatus;
}

bool MPEG_Command(uint8_t cmd, const uint16_t cd[4],
                  uint8_t base_status, uint16_t out[4], uint16_t *hirq)
{
   unsigned which;

   if(!MPEG_CMD_IS_MPEG(cmd))
      return false;

   /* With no card installed every opcode in this range is rejected,
      which is how software probes for it. */
   if(!Present)
   {
      out[0] = 0xFF00;
      out[1] = 0xFFFF;
      out[2] = 0xFFFF;
      out[3] = 0xFFFF;
      *hirq |= MPEG_HIRQ_MPCM;
      return true;
   }

   switch(cmd)
   {
      case MPEG_CMD_GET_STATUS:
         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
         break;

      case MPEG_CMD_GET_INTERRUPT:
      {
         /* Every factor set, under the mask or not.  The mask selects
            only the factors that raise MPST. */
         const uint32_t pending = IntFlags & 0xFFFFFF;

         out[0] = ((uint16_t)base_status << 8) | ((pending >> 16) & 0xFF);
         out[1] = (uint16_t)pending;
         out[2] = 0;
         out[3] = 0;

         /* Read-to-clear: the host has consumed these. */
         IntFlags &= ~pending;

         *hirq |= MPEG_HIRQ_MPCM;
      }
      break;

      case MPEG_CMD_SET_INT_MASK:
         IntMask = ((uint32_t)(cd[0] & 0xFF) << 16) | cd[1];
         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
         break;

      case MPEG_CMD_INIT:
         if(AuthState)
            out[0] = (uint16_t)base_status << 8;
         else
            out[0] = 0xFF00;

         out[1] = 0;
         out[2] = 0;
         out[3] = 0;

         CardOn = AuthState && (cd[1] & 0x0001);

         IntFlags    = 0;
         PendingHIRQ = 0;

         /* The decoder starts over (SBL 5.1.2: every transfer block
            returns to stopped): nothing of the stream before plays
            after it.  The Video CD player sends this after a track
            change. */
         FIFO_Clear(&VFIFO);
         ClearAudioInput();

         if(Demux)
            rmpeg1_ps_reset(Demux);

         if(Video)
            rmpeg1_video_reset(Video);

         ARing_RP    = 0;
         ARing_WP    = 0;
         ARing_Count = 0;
         ARatePhase  = 0;
         ACurValid   = false;

         VState       = MPEG_ASTV_STOP;
         AState       = MPEG_ASTV_STOP;

         /* Both parts stop with no connection, current or next. */
         for(which = 0; which < 2; which++)
         {
            Con[which].audbufnum = MPEG_NUL_SEL;
            Con[which].vidbufnum = MPEG_NUL_SEL;
         }

         UpdateActionStatus();
         PictureInfo  = 0;
         AudioStatus  = MPEG_STA_BEMPTY;
         VideoStatus  = MPEG_STV_BEMPTY;
         VCounter     = 0;
         FrameValid   = false;

         SeqSeen         = false;
         SCWindow        = 0;
         VideoStarted    = false;
         AudioStarted    = false;
         VideoReady      = false;
         AudioReady      = false;
         LastVideoErrors = 0;
         ResetSync();

         /* CR2 bit 0 selects the soft-reset variant, which additionally
            completes the command handshake immediately. */
         *hirq |= MPEG_HIRQ_MPED | MPEG_HIRQ_MPST;
         if(cd[1] & 0x0001)
            *hirq |= MPEG_HIRQ_MPCM;
         break;

      case MPEG_CMD_SET_MODE:
      {
         const uint8_t vidplaymode   = cd[0] & 0xFF;
         const uint8_t dectimingmode = cd[1] >> 8;
         const uint8_t outmode       = cd[1] & 0xFF;
         const uint8_t slmode        = cd[2] >> 8;

         /* 0xFF in a field means "leave alone". */
         if(vidplaymode   != 0xFF) Mode.vidplaymode   = vidplaymode;
         if(dectimingmode != 0xFF) Mode.dectimingmode = dectimingmode;
         if(outmode       != 0xFF) Mode.outmode       = outmode;

         if(slmode != 0xFF)
         {
            Mode.slmode = slmode;

            /* The scan mode gives the display standard before any
               sequence header has been parsed.  Once one has, the
               header's own exact rational wins -- it describes the
               stream, while this describes the output.

               Gated on SeqSeen rather than asking the decoder, because
               rmpeg1_video_reset() keeps the parsed sequence geometry:
               after a card reset the decoder would still claim to have
               one and a stale stream's rate would override the scan
               mode just set. */
            if(!SeqSeen)
            {
               if(slmode == MPEG_SCN_PAL_NI || slmode == MPEG_SCN_PAL_I)
               {
                  FrameRateNum = 25;
                  FrameRateDen = 1;
               }
               else
               {
                  FrameRateNum = 30000;
                  FrameRateDen = 1001;
               }
            }
         }

         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
      }
      break;

      case MPEG_CMD_PLAY:
         /* CDC_MpPlay sets the playback and transfer modes.  It does not
            start anything: "The MPEG decoder starts decoding by
            connecting to the buffer partition" (20.7), so the operating
            state follows the connection, not this command. */
         if((cd[0] & 0xFF) != MPEG_NOCHG8) PlayMode      = cd[0] & 0xFF;
         if((cd[1] >> 8)   != MPEG_NOCHG8) TransferModeA = cd[1] >> 8;
         if((cd[1] & 0xFF) != MPEG_NOCHG8) TransferModeV = cd[1] & 0xFF;
         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
         break;

      case MPEG_CMD_SET_DECMETHOD:
      {
         /* CDC_MpSetDec(mute, pautim, frztim): mute in CR1's low byte,
            the pause interval in CR2 and the freeze interval in CR4.
            CR3 is unused.  Each field independently honours the
            no-change convention, which is how MPG_MvPause changes the
            pause interval without disturbing mute or freeze. */
         const uint8_t  mute = cd[0] & 0xFF;
         const uint16_t pau  = cd[1];
         const uint16_t frz  = cd[3];

         if(!(mute & MPEG_MUT_KEEP))
            AudioMute = mute;

         if(pau != MPEG_NOCHG16)
         {
            PauseIntvl = pau;
            PauseCount = 0;
         }

         if(frz != MPEG_NOCHG16)
         {
            FreezeIntvl = frz;
            FreezeCount = 0;
         }

         if(PauseIntvl == MPEG_INTVL_HOLD)
            VideoStatus |= MPEG_STV_PAUSE;
         else
            VideoStatus &= ~(uint16_t)MPEG_STV_PAUSE;

         if(FreezeIntvl == MPEG_INTVL_HOLD)
            VideoStatus |= MPEG_STV_FREEZE;
         else
            VideoStatus &= ~(uint16_t)MPEG_STV_FREEZE;

         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
      }
      break;

      case MPEG_CMD_SET_CONNECTION:
      {
         /* Bit 7 of a part's mode leaves that part alone. */
         const bool aud = !(cd[0] & 0x80);
         const bool vid = !(cd[2] & 0x80);

         which = (cd[2] >> 8) ? 1 : 0;

         if(aud)
         {
            Con[which].audcon    = cd[0] & 0xFF;
            Con[which].audlay    = cd[1] >> 8;
            Con[which].audbufnum = cd[1] & 0xFF;
         }

         if(vid)
         {
            Con[which].vidcon    = cd[2] & 0xFF;
            Con[which].vidlay    = cd[3] >> 8;
            Con[which].vidbufnum = cd[3] & 0xFF;
         }

         /* Registering the current stream starts preparation. */
         if(!which)
         {
            /* Partition 0xFF cuts the connection, and a cut during
               preparation stops the part. */
            if(vid && Con[0].vidbufnum == MPEG_NUL_SEL
               && (VState == MPEG_ASTV_PRE1 || VState == MPEG_ASTV_PRE2))
               VState = MPEG_ASTV_STOP;
            if(aud && Con[0].audbufnum == MPEG_NUL_SEL
               && (AState == MPEG_ASTV_PRE1 || AState == MPEG_ASTV_PRE2))
               AState = MPEG_ASTV_STOP;

            /* A new stream: its first picture and first audio output
               are reported again (VOSTRT, AOSTRT), which is what the
               Video CD player waits for after a track change. */
            if(vid && Con[0].vidbufnum != MPEG_NUL_SEL && VState == MPEG_ASTV_STOP)
            {
               VState = MPEG_ASTV_PRE1;
               VPrepSectors = 0;
               VideoStarted = false;
               SyncWait = 0;
               ASyncWait = 0;
            }
            if(aud && Con[0].audbufnum != MPEG_NUL_SEL && AState == MPEG_ASTV_STOP)
            {
               /* Input a stopped stream left undecoded would hold the
                  new stream's sectors out, and its preparation waits
                  for them. */
               ClearAudioInput();
               AudioStatus |= MPEG_STA_BEMPTY;
               AState = MPEG_ASTV_PRE1;
               APrepSectors = 0;
               AudioStarted = false;
            }
            UpdateActionStatus();
         }

         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
      }
      break;

      case MPEG_CMD_GET_CONNECTION:
         which = (cd[2] >> 8) ? 1 : 0;

         out[0] = ((uint16_t)base_status << 8) | Con[which].audcon;
         out[1] = ((uint16_t)Con[which].audlay << 8) | Con[which].audbufnum;
         out[2] = Con[which].vidcon;
         out[3] = ((uint16_t)Con[which].vidlay << 8) | Con[which].vidbufnum;

         *hirq |= MPEG_HIRQ_MPCM;
         break;

      case MPEG_CMD_SET_STREAM:
         which = (cd[2] >> 8) ? 1 : 0;

         Stm[which].audstm     = cd[0] & 0xFF;
         Stm[which].audstmid   = cd[1] >> 8;
         Stm[which].audchannum = cd[1] & 0xFF;
         Stm[which].vidstm     = cd[2] & 0xFF;
         Stm[which].vidstmid   = cd[3] >> 8;
         Stm[which].vidchannum = cd[3] & 0xFF;

         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
         break;

      case MPEG_CMD_GET_STREAM:
         which = (cd[2] >> 8) ? 1 : 0;

         out[0] = ((uint16_t)base_status << 8) | Stm[which].audstm;
         out[1] = ((uint16_t)Stm[which].audstmid << 8) | Stm[which].audchannum;
         out[2] = Stm[which].vidstm;
         out[3] = ((uint16_t)Stm[which].vidstmid << 8) | Stm[which].vidchannum;

         *hirq |= MPEG_HIRQ_MPCM;
         break;

      case MPEG_CMD_DISPLAY:
         /* CDC_MpDisp(dspsw, fbn) puts the display switch in CR2's high
            byte and the frame buffer number in its low byte.  This was
            previously read as CR1 bit 0, which meant the display switch
            never came on and nothing ever composited. */
         Display.enabled = (cd[1] >> 8) != 0;
         Display.fbn     = cd[1] & 0xFF;

         if(Display.enabled)
            VideoStatus |= MPEG_STV_DISP;
         else
            VideoStatus &= ~(uint16_t)MPEG_STV_DISP;

         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
         break;

      case MPEG_CMD_SET_WINDOW:
      {
         /* One opcode, five sub-functions.  SBL's cmdRspWin emits the
            selector in CR1's low byte, the change flag in CR2's low
            byte, x in CR3 and y in CR4.  CDC_PARA_NOCHG in a coordinate
            keeps the registered value; in a ratio, bit 14 does. */
         const unsigned sel    = cd[0] & 0xFF;
         const bool     chgflg = (cd[1] & 0xFF) != 0;
         const uint16_t x      = cd[2];
         const uint16_t y      = cd[3];
         const bool     keep_x = (x == MPEG_NOCHG16);
         const bool     keep_y = (y == MPEG_NOCHG16);

         switch(sel)
         {
            case MPEG_WIN_FPOS:
               if(!keep_x) WinReg.src_x = x;
               if(!keep_y) WinReg.src_y = y;
               break;

            case MPEG_WIN_FRAT:
               if(!(x & MPEG_RAT_KEEP)) WinReg.rat_x = x;
               if(!(y & MPEG_RAT_KEEP)) WinReg.rat_y = y;
               break;

            case MPEG_WIN_DPOS:
               if(!keep_x) WinReg.x = x;
               if(!keep_y) WinReg.y = y;
               break;

            case MPEG_WIN_DSIZ:
               if(!keep_x) WinReg.w = x;
               if(!keep_y) WinReg.h = y;
               WinReg.size_set = true;
               break;

            case MPEG_WIN_DOFS:
               if(!keep_x) WinReg.ofs_x = x;
               if(!keep_y) WinReg.ofs_y = y;
               break;

            default:
               break;
         }

         if(chgflg)
         {
            Display.src_x = WinReg.src_x;
            Display.src_y = WinReg.src_y;
            Display.rat_x = WinReg.rat_x;
            Display.rat_y = WinReg.rat_y;
            Display.x     = WinReg.x;
            Display.y     = WinReg.y;
            Display.ofs_x = WinReg.ofs_x;
            Display.ofs_y = WinReg.ofs_y;

            if(WinReg.size_set)
            {
               Display.w     = WinReg.w;
               Display.h     = WinReg.h;
               WindowSizeSet = true;
            }
         }

         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
      }
      break;

      case MPEG_CMD_SET_BORDERCOL:
         Display.border_color = cd[1];
         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
         break;

      case MPEG_CMD_SET_FADE:
      {
         /* CDC_MpSetFade(gain_y, gain_c): luma gain in CR2's high byte,
            chroma gain in its low byte, each signed, -8 to 7, initial
            value 0.  A value outside that range is rejected (SBL CD
            communication I/F, MPEG part, 22.8). */
         const int8_t gy = (int8_t)(cd[1] >> 8);
         const int8_t gc = (int8_t)(cd[1] & 0xFF);

         if(gy < -8 || gy > 7 || gc < -8 || gc > 7)
         {
            out[0] = 0xFF00;
            out[1] = 0xFFFF;
            out[2] = 0xFFFF;
            out[3] = 0xFFFF;
            *hirq |= MPEG_HIRQ_MPCM;
            break;
         }

         Display.fade   = gy;
         Display.fade_c = gc;

         /* The gain applies to the picture on screen, not only to the
            next one decoded, so a held picture fades too. */
         if(FrameValid)
            ApplyGain();

         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
      }
      break;

      case MPEG_CMD_SET_VIDEOEFF:
      {
         /* CDC_MpSetVeff(itp, trp, moz_h, moz_v, soft_h, soft_v) packs
            six bytes across CR2..CR4.  Each can leave its setting alone:
            MPG_WnSetSoft sends only the last two. */
         const uint8_t itp    = cd[1] >> 8;
         const uint8_t trp    = cd[1] & 0xFF;
         const uint8_t moz_h  = cd[2] >> 8;
         const uint8_t moz_v  = cd[2] & 0xFF;
         const uint8_t soft_h = cd[3] >> 8;
         const uint8_t soft_v = cd[3] & 0xFF;

         if(!(itp & MPEG_VEF_KEEP))    Display.itp    = itp;
         if(!(trp & MPEG_VEF_KEEP))    Display.trp    = trp;
         if(moz_h != MPEG_NOCHG8)      Display.moz_h  = moz_h;
         if(moz_v != MPEG_NOCHG8)      Display.moz_v  = moz_v;
         if(!(soft_h & MPEG_VEF_KEEP)) Display.soft_h = soft_h;
         if(!(soft_v & MPEG_VEF_KEEP)) Display.soft_v = soft_v;

         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
      }
      break;

      case MPEG_CMD_SET_IMAGE:
      {
         /* One opcode, two sub-functions, same builder shape as
            SET_WINDOW: selector in CR1's low byte, frame buffer number
            in CR2's low byte, x in CR3 and y in CR4. */
         const unsigned sel = cd[0] & 0xFF;
         const unsigned fb  = cd[1] & 0xFF;

         if(fb < MPEG_NUM_FBUF)
         {
            ImgFB = (uint8_t)fb;

            if(sel == MPEG_IMG_POS)
            {
               ImgWin[fb].x = cd[2];
               ImgWin[fb].y = cd[3];
            }
            else if(sel == MPEG_IMG_SIZ)
            {
               ImgWin[fb].w = cd[2];
               ImgWin[fb].h = cd[3];
            }
         }

         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
      }
      break;

      case MPEG_CMD_GET_IMAGE:
      {
         /* CDC_MpGetImg(dwnum) reads a 32-bit value from the response
            and masks it to 24 bits, so the count occupies CR1's low
            byte and CR2.  It is the size of the transfer READ_IMAGE
            would produce for the image window last set up, in
            longwords: three 4:2:0 planes, w*h for luma and a quarter of
            that for each chroma plane. */
         uint32_t w = ImgWin[ImgFB].w;
         uint32_t h = ImgWin[ImgFB].h;
         uint32_t dwnum;

         /* An unconfigured window reports the whole decoded picture,
            which is what a caller that never called SET_IMAGE means. */
         if(!w) w = FrameW;
         if(!h) h = FrameH;

         /* Round the chroma planes up: an odd dimension still needs a
            whole chroma sample to cover its last row or column. */
         dwnum = (w * h) + 2 * (((w + 1) >> 1) * ((h + 1) >> 1));
         dwnum = (dwnum + 3) >> 2;
         dwnum &= 0x00FFFFFF;

         out[0] = ((uint16_t)base_status << 8) | ((dwnum >> 16) & 0xFF);
         out[1] = (uint16_t)dwnum;
         out[2] = 0;
         out[3] = 0;

         *hirq |= MPEG_HIRQ_MPCM;
      }
      break;

      case MPEG_CMD_OUT_DECSYNC:
         /* CDC_MpOutDsync(fbn) puts the frame buffer number in CR2's
            low byte.  It is the host-side decode strobe: with
            CDC_MPDEC_HOST selected the card waits for this instead of
            decoding on its own VSYNC, which is how software paces a
            still-picture sequence.  Decoding one picture here rather
            than merely acknowledging is the whole point of the command;
            in VSYNC mode it is a no-op, since the clock is already
            driving the decoder. */
         if(Mode.dectimingmode == MPEG_DEC_HOST)
         {
            Display.fbn = cd[1] & 0xFF;
            DecodePending = !MPEG_RunFrame();
         }

         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
         break;

      case MPEG_CMD_CHANGE_CONN:
      {
         /* CDC_MpChgCon(chg_a, chg_v, clr_a, clr_v): the two change
            flags in CR2 and the two clear modes in CR3.  Without this
            the "next" connection bank could be written but never took
            effect, so double-buffered stream switching silently did
            nothing. */
         const uint8_t chg_a = cd[1] >> 8;
         const uint8_t chg_v = cd[1] & 0xFF;
         const uint8_t clr_a = cd[2] >> 8;
         const uint8_t clr_v = cd[2] & 0xFF;

         /* Each flag is COF_ABT (end the stream), COF_CHG (switch to
            the next connection) or CDC_PARA_NOCHG (leave it alone). */
         if(chg_a == MPEG_COF_CHG)
         {
            Con[0].audcon    = Con[1].audcon;
            Con[0].audlay    = Con[1].audlay;
            Con[0].audbufnum = Con[1].audbufnum;
            Stm[0].audstm     = Stm[1].audstm;
            Stm[0].audstmid   = Stm[1].audstmid;
            Stm[0].audchannum = Stm[1].audchannum;

            RaiseInt(MPEG_INT_ASCHG);
         }
         else if(chg_a == MPEG_COF_ABT)
         {
            Con[0].audbufnum = MPEG_NUL_SEL;
            AState = MPEG_ASTV_STOP;
         }

         if(chg_v == MPEG_COF_CHG)
         {
            Con[0].vidcon    = Con[1].vidcon;
            Con[0].vidlay    = Con[1].vidlay;
            Con[0].vidbufnum = Con[1].vidbufnum;
            Stm[0].vidstm     = Stm[1].vidstm;
            Stm[0].vidstmid   = Stm[1].vidstmid;
            Stm[0].vidchannum = Stm[1].vidchannum;

            RaiseInt(MPEG_INT_VSCHG);
         }
         else if(chg_v == MPEG_COF_ABT)
         {
            Con[0].vidbufnum = MPEG_NUL_SEL;
            VState = MPEG_ASTV_STOP;
         }

         /* A stopped stream switched onto a registered connection is
            registered again. */
         if(chg_a == MPEG_COF_CHG && Con[0].audbufnum != MPEG_NUL_SEL && AState == MPEG_ASTV_STOP)
         {
            AState = MPEG_ASTV_PRE1;
            APrepSectors = 0;
            AudioStarted = false;
         }
         if(chg_v == MPEG_COF_CHG && Con[0].vidbufnum != MPEG_NUL_SEL && VState == MPEG_ASTV_STOP)
         {
            VState = MPEG_ASTV_PRE1;
            VPrepSectors = 0;
            VideoStarted = false;
            SyncWait = 0;
            ASyncWait = 0;
         }

         UpdateActionStatus();

         if(clr_a == MPEG_CLA_ON)
         {
            ClearAudioInput();
            AudioStatus |= MPEG_STA_BEMPTY;
         }

         /* MPEG_CLV_VBV defers the clear to the next I or P picture.
            Nothing here tracks a pending clear across pictures, so it
            is treated as immediate; the difference is a frame of stale
            data at a switch point.  CDC_PARA_NOCHG clears nothing. */
         if(clr_v != MPEG_NOCHG8)
         {
            FIFO_Clear(&VFIFO);
            VideoStatus |= MPEG_STV_BEMPTY;
         }

         if(clr_v == MPEG_CLV_FRM)
         {
            FrameValid = false;
            ResetSync();

            if(Video)
               rmpeg1_video_reset(Video);
         }

         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
      }
      break;

      case MPEG_CMD_GET_PTS:
         /* CDC_MpGetPts(pts_a) reads a single 32-bit value out of the
            response at offset 4, i.e. CR3:CR4.  The 90 kHz system clock
            timestamp is 33 bits on the wire; the low 32 are what fits
            here and what the library hands back. */
      {
         const uint64_t pts = (AudioPTS != RMPEG1_PS_NO_PTS) ? AudioPTS : 0;

         out[0] = (uint16_t)base_status << 8;
         out[1] = 0;
         out[2] = (uint16_t)(pts >> 16);
         out[3] = (uint16_t)pts;

         *hirq |= MPEG_HIRQ_MPCM;
      }
      break;

      case MPEG_CMD_GET_TIMECODE:
      {
         /* CDC_MpGetTc(bnk, pictyp, tr, mptc) unpacks:
              CR1 low byte  bit7 clear, bank number
              CR2           picture type, temporal reference
              CR3           hour, minute
              CR4           second, picture

            The hour/minute/second/picture group is a GOP timecode,
            which rmpeg1_video does not expose, so it is derived from
            the video PTS instead.  For Video CD the two agree; an
            authored stream whose GOP timecode starts at a non-zero
            offset would not be reproduced faithfully here.  Deriving is
            still better than reporting zeros, which a title using this
            to drive a seek would act on. */
         const uint64_t pts   = (VideoPTS != RMPEG1_PS_NO_PTS) ? VideoPTS : 0;
         const uint32_t total = (uint32_t)(pts / 90000);
         const uint32_t rem   = (uint32_t)(pts % 90000);
         uint32_t pic = 0;

         if(FrameRateDen)
            pic = (uint32_t)(((uint64_t)rem * FrameRateNum)
                             / ((uint64_t)FrameRateDen * 90000));

         out[0] = ((uint16_t)base_status << 8) | 0x00;   /* bank 0 */
         out[1] = ((uint16_t)PictureInfo << 8) | TemporalRef;
         out[2] = (uint16_t)((((total / 3600) % 24) << 8) | ((total / 60) % 60));
         out[3] = (uint16_t)(((total % 60) << 8) | (pic & 0xFF));

         *hirq |= MPEG_HIRQ_MPCM;
      }
      break;

      case MPEG_CMD_GET_PICT_SIZE:
         /* CDC_MpGetPictSiz reads the horizontal size from CR3 and the
            vertical from CR4. */
         out[0] = (uint16_t)base_status << 8;
         out[1] = 0;
         out[2] = (uint16_t)FrameW;
         out[3] = (uint16_t)FrameH;

         *hirq |= MPEG_HIRQ_MPCM;
         break;

      case MPEG_CMD_SET_LSI:
         LSIRegs[0] = ((uint32_t)cd[0] << 16) | cd[1];
         LSIRegs[1] = ((uint32_t)cd[2] << 16) | cd[3];

         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
         break;

      case MPEG_CMD_READ_IMAGE:
      case MPEG_CMD_WRITE_IMAGE:
         /* CDC_MpReadImg(srcfbn, fln_y, fln_cr, fln_cb) puts the three
            plane filter numbers in CR1's low byte and CR2 and the
            source frame buffer in CR3's high byte; WRITE_IMAGE is the
            mirror image with buffer partition numbers and a colour mode
            in CR3's low byte.

            Not implemented, and deliberately so: transferring the
            planes means synthesising sectors into CD block partitions
            and back, and getting the sector shape wrong there corrupts
            partition state rather than merely producing a bad picture.
            The register layouts are recovered and the decoded planes
            are available from rmpeg1_video, so this is a bounded job --
            it just needs something that exercises it to verify against.
            A status report is the safe answer meanwhile. */
         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
         break;

      default:
         /* Opcode in the MPEG range that this model does not implement.
            Answer with a plain status report instead of rejecting: the
            caller is far more likely to survive a benign no-op than a
            0xFF status it did not expect. */
         MPEGReport(base_status, out);
         *hirq |= MPEG_HIRQ_MPCM;
         break;
   }

   return true;
}

/*
 *
 * Data path
 *
 */

/*
   Substream selection.  SET_STREAM's audstmid/vidstmid fields carry the
   stream ID the card should decode.  Software writes them either as a
   raw MPEG stream_id (0xE0.. for video, 0xC0.. for audio) or as a bare
   substream index, so accept both: mask off the type nibble when the
   value looks like a full stream_id.  0xFF is the SBL "don't care"
   convention and matches whatever arrives first.
*/
static INLINE bool StreamSelected(uint8_t want, uint8_t got_index, uint8_t base)
{
   if(want == 0xFF)
      return true;

   if((want & 0xE0) == base)
      return (want & 0x1F) == got_index;

   return want == got_index;
}

/*
   Scan video elementary stream for the start codes the card reports as
   interrupt factors.

   These are detection events -- SBL calls them "検出", detected -- so
   they belong at the point the bytes arrive, not at the point a picture
   comes out of the decoder.  Raising them from the decoder would have
   made them late by however much the decoder is buffering, and would
   have missed a sequence end entirely on a stream that stops before its
   last picture is emitted.

   ISO/IEC 11172-2 start codes, after a 000001h prefix:
     00h  picture_start_code
     B3h  sequence_header_code
     B7h  sequence_end_code
     B8h  group_start_code
*/
static MDFN_HOT void ScanVideoStartCodes(const uint8_t *data, uint32_t len)
{
   uint32_t w = SCWindow;
   uint32_t i;

   for(i = 0; i < len; i++)
   {
      w = (w << 8) | data[i];

      /* vbv_buffer_size: 10 bits, after 12 + 12 + 4 + 4 + 18 + 1 bits
         of sequence header, in units of 16 kbit (11172-2, 2.4.2.3). */
      if(SeqHdrFill < 8)
      {
         SeqHdr[SeqHdrFill++] = data[i];

         if(SeqHdrFill == 8)
            VBVBytes = ((((uint32_t)SeqHdr[6] & 0x1F) << 5) | (SeqHdr[7] >> 3)) * 2048;
      }

      if((w & 0xFFFFFF00) != 0x00000100)
         continue;

      if((w & 0xFF) == 0xB3)
         SeqHdrFill = 0;

      switch(w & 0xFF)
      {
         case 0x00: RaiseInt(MPEG_INT_PSTRT);  break;
         case 0xB3: RaiseInt(MPEG_INT_SQSTRT); break;
         case 0xB7: RaiseInt(MPEG_INT_SQEND); SeqEndPending = true; break;
         case 0xB8: RaiseInt(MPEG_INT_GSTRT);  break;
         default: break;
      }
   }

   SCWindow = w;
}

/* A sector reached the decoder for this stream.  Two sectors end
   preparation 1; audio then transfers, video waits in preparation 2 for
   its start condition, checked in VideoPrepared(). */
static void StreamFed(bool video)
{
   uint8_t *st = video ? &VState : &AState;
   uint8_t *n  = video ? &VPrepSectors : &APrepSectors;

   if(*st == MPEG_ASTV_PRE1 && ++*n >= 2)
      *st = video ? MPEG_ASTV_PRE2 : MPEG_ASTV_TRNS;

   if(!video && *st == MPEG_ASTV_PRE2)
      *st = MPEG_ASTV_TRNS;

   if(video && *st != MPEG_ASTV_TRNS && TransferModeV == 1
      && (*st == MPEG_ASTV_PRE1 || *st == MPEG_ASTV_PRE2))
      *st = MPEG_ASTV_TRNS;

   if(!video && TransferModeA == 1 && *st == MPEG_ASTV_PRE1)
      *st = MPEG_ASTV_TRNS;

   UpdateActionStatus();
}

/* Whether video has started its transfer, which it does from
   preparation 2 once the STD buffer and 16 KiB more are buffered.  A
   stream with no connection is decoded as it comes, which is how sectors
   fed directly are handled. */
static bool VideoPrepared(void)
{
   if(VState == MPEG_ASTV_PRE1)
      return false;

   if(VState == MPEG_ASTV_PRE2)
   {
      if(!VBVBytes || VFIFO.count < VBVBytes + MPEG_STD_EXTRA)
         return false;

      VState = MPEG_ASTV_TRNS;
      UpdateActionStatus();
   }

   return true;
}

/* Whether video may decode. */
static bool VideoTransfers(void)
{
   if(!VideoPrepared())
      return false;

   /* Synchronous playback starts audio with the first picture, so the
      first picture waits for audio to be ready to start with it; a
      connection that never delivers audio stops waiting after
      MPEG_SYNC_WAIT picture periods. */
   if(!VideoStarted && PlayMode == 0 && Con[0].audbufnum != MPEG_NUL_SEL
      && AState != MPEG_ASTV_TRNS && SyncWait < MPEG_SYNC_WAIT)
   {
      SyncWait++;
      return false;
   }

   return true;
}

/* Whether audio may decode: held until the first picture shows when
   both streams play synchronously.  A connection whose first picture
   never comes stops holding audio after MPEG_SYNC_WAIT picture periods,
   as video stops waiting for audio. */
static bool AudioTransfers(void)
{
   if(AState == MPEG_ASTV_PRE1 || AState == MPEG_ASTV_PRE2)
      return false;

   if(PlayMode == 0 && Con[0].vidbufnum != MPEG_NUL_SEL && Con[0].audbufnum != MPEG_NUL_SEL
      && !VideoStarted && ASyncWait < MPEG_SYNC_WAIT)
      return false;

   return true;
}

/* Natural end of the current stream: switch to the next connection if
   one is registered, otherwise stop (Table 5.1). */
static void StreamEnd(bool video)
{
   if(video)
   {
      if(Con[0].vidbufnum == MPEG_NUL_SEL)
         return;

      if(Con[1].vidbufnum != MPEG_NUL_SEL)
      {
         Con[0].vidcon     = Con[1].vidcon;
         Con[0].vidlay     = Con[1].vidlay;
         Con[0].vidbufnum  = Con[1].vidbufnum;
         Stm[0].vidstm     = Stm[1].vidstm;
         Stm[0].vidstmid   = Stm[1].vidstmid;
         Stm[0].vidchannum = Stm[1].vidchannum;
         RaiseInt(MPEG_INT_VSCHG);
      }
      else
      {
         Con[0].vidbufnum = MPEG_NUL_SEL;
         VState = MPEG_ASTV_STOP;
      }
   }
   else
   {
      if(Con[0].audbufnum == MPEG_NUL_SEL)
         return;

      AudioInputEnded();

      if(Con[1].audbufnum != MPEG_NUL_SEL)
      {
         Con[0].audcon     = Con[1].audcon;
         Con[0].audlay     = Con[1].audlay;
         Con[0].audbufnum  = Con[1].audbufnum;
         Stm[0].audstm     = Stm[1].audstm;
         Stm[0].audstmid   = Stm[1].audstmid;
         Stm[0].audchannum = Stm[1].audchannum;
         RaiseInt(MPEG_INT_ASCHG);
      }
      else
      {
         Con[0].audbufnum = MPEG_NUL_SEL;
         AState = MPEG_ASTV_STOP;
      }
   }

   UpdateActionStatus();
}

void MPEG_FeedSector(const uint8_t *data, uint32_t len, uint8_t submode, uint8_t pnum)
{
   rmpeg1_ps_packet_t pkt;
   bool saw_video = false;
   bool saw_audio = false;
   /* The streams this sector belongs to: those connected to the
      partition it came from, or both when the caller does not say. */
   const bool for_video = (pnum == MPEG_NUL_SEL) || (Con[0].vidbufnum == pnum);
   const bool for_audio = (pnum == MPEG_NUL_SEL) || (Con[0].audbufnum == pnum);

   if(!Present || !Demux || !data || !len)
      return;

   /*
      CdcMpCon.lay says what the connection carries.  The system layer
      is the whole Program Stream and the card demultiplexes it, which
      is the Video CD case and everything below.  A connection on the
      audio or video layer carries an already-separated elementary
      stream, so the demuxer must be bypassed entirely -- running a raw
      elementary stream through a Program Stream parser would find no
      pack headers and discard all of it.
   */
   if(for_video && (Con[0].vidlay & MPEG_LAY_MASK) == MPEG_LAY_ES
      && Con[0].vidbufnum != MPEG_NUL_SEL)
   {
      ScanVideoStartCodes(data, len);

      VDropped += FIFO_Write(&VFIFO, data, len);

      if(!VideoReady)
      {
         VideoReady = true;
         RaiseInt(MPEG_INT_VSRDY);
      }

      StreamFed(true);

      if(submode & 0x10) RaiseInt(MPEG_INT_VTRG);
      if(submode & 0x01)
      {
         RaiseInt(MPEG_INT_VEOR);
         if(Con[0].vidcon & MPEG_CMOD_EOR)
            StreamEnd(true);
      }
      return;
   }

   if(for_audio && (Con[0].audlay & MPEG_LAY_MASK) == MPEG_LAY_ES
      && Con[0].audbufnum != MPEG_NUL_SEL)
   {
      ADropped += FIFO_Write(&AFIFO, data, len);

      if(!AudioReady)
      {
         AudioReady = true;
         RaiseInt(MPEG_INT_ASRDY);
      }

      StreamFed(false);

      if(submode & 0x10) RaiseInt(MPEG_INT_ATRG);
      if(submode & 0x01)
      {
         RaiseInt(MPEG_INT_AEOR);
         if(Con[0].audcon & MPEG_CMOD_EOR)
            StreamEnd(false);
      }
      return;
   }

   /* The sector is parsed where it lies: a packet whole within it is
      taken from it, and the demuxer keeps only the unit it ends part
      way into.  Every packet is drained below, so nothing points into
      the sector once this returns. */
   while(len)
   {
      size_t took = rmpeg1_ps_borrow(Demux, data, len);

      data += took;
      len  -= (uint32_t)took;

      while(rmpeg1_ps_next(Demux, &pkt))
      {
         switch(pkt.type)
         {
            case RMPEG1_PS_VIDEO:
               if(for_video && StreamSelected(Stm[0].vidstmid, pkt.index, 0xE0))
               {
                  ScanVideoStartCodes(pkt.data, (uint32_t)pkt.size);

                  VDropped += FIFO_Write(&VFIFO, pkt.data, (uint32_t)pkt.size);

                  if(pkt.pts != RMPEG1_PS_NO_PTS)
                     VideoPTS = pkt.pts;

                  saw_video = true;

                  if(!VideoReady)
                  {
                     VideoReady = true;
                     RaiseInt(MPEG_INT_VSRDY);
                  }
               }
               break;

            case RMPEG1_PS_AUDIO:
               if(for_audio && StreamSelected(Stm[0].audstmid, pkt.index, 0xC0))
               {
                  ADropped += FIFO_Write(&AFIFO, pkt.data, (uint32_t)pkt.size);

                  if(pkt.pts != RMPEG1_PS_NO_PTS)
                     AudioPTS = pkt.pts;

                  saw_audio = true;

                  if(!AudioReady)
                  {
                     AudioReady = true;
                     RaiseInt(MPEG_INT_ASRDY);
                  }
               }
               break;

            default:
               /* Private and padding streams are not used by Video CD
                  video tracks; ignore rather than buffer them. */
               break;
         }
      }

      /* Not taken: the demuxer has parsed an end code and waits to be
         reset. */
      if(!took)
         break;
   }

   LastSCR = rmpeg1_ps_scr(Demux);

   /* CD-ROM XA submode carries per-sector trigger and end-of-record
      flags, and the card reports them as interrupt factors so software
      can synchronise to authored marks in the stream.  The sector's
      own video/audio submode bits say nothing useful here -- a Video CD
      sector is Form 2 real-time data carrying both -- so attribute the
      flags to whichever streams the demuxer actually produced. */
   if(submode & 0x10)   /* trigger */
   {
      if(saw_video) RaiseInt(MPEG_INT_VTRG);
      if(saw_audio) RaiseInt(MPEG_INT_ATRG);
   }

   if(submode & 0x01)   /* end of record */
   {
      if(saw_video) RaiseInt(MPEG_INT_VEOR);
      if(saw_audio) RaiseInt(MPEG_INT_AEOR);
   }

   if(saw_video) StreamFed(true);
   if(saw_audio) StreamFed(false);

   /* End conditions of the connection, CdcMpCon.cmod: the EOR bit of
      the sector, or the system end code in the stream. */
   {
      /* The ISO/IEC 11172-1 end code, 000001B9h, as the demuxer parses
         it: the same bytes inside a packet's payload are data. */
      const bool sec = rmpeg1_ps_ended(Demux);
      const bool eor = (submode & 0x01) != 0;

      if(for_video && ((eor && (Con[0].vidcon & MPEG_CMOD_EOR)) || (sec && (Con[0].vidcon & MPEG_CMOD_SEC))))
         StreamEnd(true);

      if(for_audio && ((eor && (Con[0].audcon & MPEG_CMOD_EOR)) || (sec && (Con[0].audcon & MPEG_CMOD_SEC))))
         StreamEnd(false);

      /* rmpeg1_ps parses nothing after an end code, but a new stream
         may follow: the next connection's, or more of this one when it
         does not end there.  A Video CD pack fills its sector, so what
         is dropped with the rest of this sector is padding. */
      if(sec)
         rmpeg1_ps_reset(Demux);
   }

   /* SQEND comes from the video sequence_end_code, which the scanner
      catches; the Program Stream's own ISO_11172_end_code is a
      different layer and does not necessarily coincide with it. */
}

uint32_t MPEG_GetESFill(bool is_video)
{
   return is_video ? VFIFO.count : AFIFO.count;
}

uint32_t MPEG_GetESDropped(bool is_video)
{
   return is_video ? VDropped : ADropped;
}

uint64_t MPEG_GetPTS(bool is_video)
{
   return is_video ? VideoPTS : AudioPTS;
}

/*
 *
 * Colour conversion
 *
 * ITU-R BT.601 studio-swing YCbCr to RGB, in integer arithmetic at 16
 * fractional bits.  Fixed point rather than float on purpose: this
 * output feeds savestates and, through VDP2, the frame the rest of the
 * emulator compares against, so it has to be bit-reproducible across
 * hosts and build configurations.
 *
 *   R = 1.164(Y-16)                  + 1.596(Cr-128)
 *   G = 1.164(Y-16) - 0.392(Cb-128)  - 0.813(Cr-128)
 *   B = 1.164(Y-16) + 2.017(Cb-128)
 */

#define YUV_FRAC   16
#define YUV_Y      76309   /* 1.164 */
#define YUV_RV    104597   /* 1.596 */
#define YUV_GU    -25675   /* -0.392 */
#define YUV_GV    -53279   /* -0.813 */
#define YUV_BU    132201   /* 2.017 */

static INLINE uint32_t ClampU5(int32_t v)
{
   /* Shift to 5 bits, then clamp -- clamping after the shift keeps the
      comparison against constants the compiler can fold. */
   v >>= (YUV_FRAC + 3);

   if(v < 0)
      return 0;
   if(v > 31)
      return 31;

   return (uint32_t)v;
}

/*
   SET_FADE gain in eighths, indexed by the gain + 8.  Transcribed from
   the table under CDC_MpSetFade (SBL CD communication I/F, MPEG part,
   22.8): -8 is 0, 0 is unity, and above unity the steps are uneven.
*/
static const uint8_t FadeEighths[16] =
{
   0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 10, 12, 12, 16, 16
};

/*
   Per-gain lookup tables for the conversion.  Each holds exactly the
   term the straight per-pixel formula would compute, so the output is
   bit-identical to it:

     Y  = ((y - 16) * gy * YUV_Y) >> 3
     R  = Y + ((YUV_RV * cr') >> 3)
     G  = Y + ((YUV_GU * cb' + YUV_GV * cr') >> 3)
     B  = Y + ((YUV_BU * cb') >> 3)

   with cb' = (cb - 128) * gc and cr' likewise.  G's two terms are summed
   before the shift, so their tables hold the unshifted products.  Built
   only when a gain changes, which is never during ordinary playback.
*/
static struct
{
   int8_t  gy, gc;   /* gains the tables were built for */
   bool    valid;
   int32_t y[256];
   int32_t rv[256];
   int32_t bu[256];
   int32_t gu[256];  /* unshifted */
   int32_t gv[256];  /* unshifted */
} YUVTab;

static void YUVTab_Update(void)
{
   const int32_t gy = FadeEighths[(Display.fade   + 8) & 0xF];
   const int32_t gc = FadeEighths[(Display.fade_c + 8) & 0xF];
   int32_t i;

   if(YUVTab.valid && YUVTab.gy == Display.fade && YUVTab.gc == Display.fade_c)
      return;

   for(i = 0; i < 256; i++)
   {
      const int32_t c = (i - 128) * gc;

      YUVTab.y[i]  = (((i - 16) * gy) * YUV_Y) >> 3;
      YUVTab.rv[i] = (YUV_RV * c) >> 3;
      YUVTab.bu[i] = (YUV_BU * c) >> 3;
      YUVTab.gu[i] = YUV_GU * c;
      YUVTab.gv[i] = YUV_GV * c;
   }

   YUVTab.gy    = Display.fade;
   YUVTab.gc    = Display.fade_c;
   YUVTab.valid = true;
}

/* Saturn RGB555 is BGR order in the low 15 bits. */
#define YUV_PACK(yy, ro, go, bo) \
   (uint16_t)((ClampU5((yy) + (bo)) << 10) | (ClampU5((yy) + (go)) << 5) | ClampU5((yy) + (ro)))

/*
   4:2:0 planes to RGB555 with the SET_FADE gains applied, in one pass
   straight from the source planes.  Works a chroma row at a time, so
   each chroma sample's three colour terms are looked up once and used
   for the 2x2 luma samples it covers.  Chroma is upsampled by
   replication, which is what the card did at 352x240; CDC_MPITP_CH
   instead puts odd columns halfway to the next chroma sample.
*/
static void EmitRGB(uint16_t *dst,
                    const uint8_t *ysrc, size_t ypitch,
                    const uint8_t *cbsrc, const uint8_t *crsrc, size_t cpitch,
                    unsigned w, unsigned h, bool itp_ch)
{
   const unsigned cw = (w + 1) >> 1;
   unsigned y;

   YUVTab_Update();

   for(y = 0; y < h; y += 2)
   {
      const uint8_t *cb  = cbsrc + (size_t)(y >> 1) * cpitch;
      const uint8_t *cr  = crsrc + (size_t)(y >> 1) * cpitch;
      const uint8_t *y0  = ysrc + (size_t)y * ypitch;
      const uint8_t *y1  = (y + 1 < h) ? (y0 + ypitch) : NULL;
      uint16_t      *d0  = dst + (size_t)y * MPEG_MAX_WIDTH;
      uint16_t      *d1  = d0 + MPEG_MAX_WIDTH;
      unsigned i;

      for(i = 0; i < cw; i++)
      {
         const unsigned x = i << 1;
         int32_t ro = YUVTab.rv[cr[i]];
         int32_t bo = YUVTab.bu[cb[i]];
         int32_t go = (YUVTab.gu[cb[i]] + YUVTab.gv[cr[i]]) >> 3;

         d0[x] = YUV_PACK(YUVTab.y[y0[x]], ro, go, bo);
         if(y1)
            d1[x] = YUV_PACK(YUVTab.y[y1[x]], ro, go, bo);

         if(x + 1 >= w)
            break;

         if(itp_ch)
         {
            const unsigned c1 = (i + 1 < cw) ? (i + 1) : i;
            const unsigned ub = ((unsigned)cb[i] + cb[c1] + 1) >> 1;
            const unsigned vr = ((unsigned)cr[i] + cr[c1] + 1) >> 1;

            ro = YUVTab.rv[vr];
            bo = YUVTab.bu[ub];
            go = (YUVTab.gu[ub] + YUVTab.gv[vr]) >> 3;
         }

         d0[x + 1] = YUV_PACK(YUVTab.y[y0[x + 1]], ro, go, bo);
         if(y1)
            d1[x + 1] = YUV_PACK(YUVTab.y[y1[x + 1]], ro, go, bo);
      }
   }
}

/* The plane the emulation thread may write: whichever one VDP2 has not
   latched. */
#define RGB_BACK() (RGBLatched ^ 1)

/* New RGB for the picture on screen after a SET_FADE change, from the
   planes it was decoded into, which the decoder keeps for it. */
static void ApplyGain(void)
{
   const unsigned back = RGB_BACK();

   EmitRGB(FrameRGB[back], PicFront.y, PicFront.y_stride, PicFront.cb,
           PicFront.cr, PicFront.c_stride, FrameW, FrameH, FrameItpCH);
   RGBFront = (uint8_t)back;
}

/*
   A decoded picture becomes the front one: its RGB is made from the
   decoder's planes, and the decoder keeps those planes, for the
   luminance key and a later SET_FADE, until a newer picture is the
   front and VDP2 has let go of it.
*/
static void ConvertFrame(const rmpeg1_video_frame_t *f)
{
   unsigned w = f->width;
   unsigned h = f->height;
   const unsigned rb = RGB_BACK();

   if(w > MPEG_MAX_WIDTH)  w = MPEG_MAX_WIDTH;
   if(h > MPEG_MAX_HEIGHT) h = MPEG_MAX_HEIGHT;

   /* With the picture before released unless latched, a hold is free:
      the front and the latched picture take two at most. */
   if(HoldFront >= 0 && HoldFront != HoldLatched)
      rmpeg1_video_release(Video, HoldFront);
   HoldFront = rmpeg1_video_hold(Video, f);
   PicFront  = *f;

   /* CDC_MPITP_CH is sampled per picture, as before; vertical chroma
      interpolation (CDC_MPITP_CV) is not done yet. */
   FrameItpCH = (Display.itp & MPEG_ITP_CH) != 0;

   EmitRGB(FrameRGB[rb], f->y, f->y_stride, f->cb, f->cr, f->c_stride,
           w, h, FrameItpCH);

   FrameW   = w;
   FrameH   = h;
   RGBFront = (uint8_t)rb;

   /* The display window follows the decoded picture unless SET_WINDOW
      has said otherwise.  A Video CD is full-screen by default and the
      picture size is not known until the sequence header is parsed, so
      a fixed default would letterbox 352x288 PAL content inside a
      352x240 window for no reason. */
   if(!WindowSizeSet)
   {
      Display.w = (uint16_t)w;
      Display.h = (uint16_t)h;
   }
}

/*
 *
 * Audio ring
 *
 */

static void ARing_Push(const int16_t *pcm, uint32_t frames, uint32_t channels)
{
   uint32_t i;

   if(!ARing)
      return;

   for(i = 0; i < frames; i++)
   {
      int16_t l, r;

      if(ARing_Count >= MPEG_ARING_FRAMES)
      {
         /* Overrun: drop the oldest pair rather than the newest, so a
            momentarily starved drain resumes at the current position
            instead of replaying stale audio. */
         ARing_RP = (ARing_RP + 1) % MPEG_ARING_FRAMES;
         ARing_Count--;
         ADropped++;
      }

      if(channels >= 2)
      {
         l = pcm[i * 2 + 0];
         r = pcm[i * 2 + 1];
      }
      else
         l = r = pcm[i];

      ARing[ARing_WP * 2 + 0] = l;
      ARing[ARing_WP * 2 + 1] = r;

      ARing_WP = (ARing_WP + 1) % MPEG_ARING_FRAMES;
      ARing_Count++;
   }
}

/* Frames the decoder wrote at the ring's write position, in the stream's
   own channel layout, become the ring's: a mono stream's are spread to
   pairs where they lie, from the last one back. */
static void ARing_Commit(uint32_t frames, uint32_t channels)
{
   if(channels < 2)
   {
      int16_t *p = ARing + ARing_WP * 2;
      uint32_t i = frames;

      while(i--)
         p[i * 2 + 1] = p[i * 2] = p[i];
   }

   ARing_WP += frames;
   if(ARing_WP >= MPEG_ARING_FRAMES)
      ARing_WP -= MPEG_ARING_FRAMES;

   ARing_Count += frames;
}

/* Mute is live rather than baked in on the way to the ring, so a title
   toggling it hears the change immediately instead of after whatever is
   already buffered has drained.  Software sets MPEG_MUT_DFL whether it
   mutes or not, so only the channel bits count. */
static INLINE void ApplyMute(int16_t *l, int16_t *r)
{
   if(AudioMute & MPEG_MUT_L)
      *l = 0;

   if(AudioMute & MPEG_MUT_R)
      *r = 0;
}

uint32_t MPEG_ReadAudio(int16_t *out, uint32_t frames)
{
   uint32_t got = 0;

   if(!ARing || !out)
      return 0;

   while(got < frames && ARing_Count)
   {
      out[got * 2 + 0] = ARing[ARing_RP * 2 + 0];
      out[got * 2 + 1] = ARing[ARing_RP * 2 + 1];

      ApplyMute(&out[got * 2 + 0], &out[got * 2 + 1]);

      ARing_RP = (ARing_RP + 1) % MPEG_ARING_FRAMES;
      ARing_Count--;
      got++;
   }

   return got;
}

void MPEG_GetAudioFormat(uint32_t *rate, uint32_t *channels)
{
   if(rate)     *rate     = AudioRate;
   if(channels) *channels = AudioChannels;
}

bool MPEG_GetAudioSample(uint16_t *out)
{
   if(!Present || !ARing || !out)
      return false;

   /* Nothing decoded yet: leave the SCSP's external input to CD-DA
      rather than muting it.  Substituting silence here would cut CD
      audio the moment the card was enabled. */
   if(!ACurValid && !ARing_Count)
      return false;

   ARatePhase += ARateStep;

   /* Refill as the ring runs dry rather than only once per picture
      period: one Layer II frame is 1152 samples and a picture period
      at 29.97 Hz is 1471, so a stream that has just started, with one
      frame decoded, would otherwise run dry before the next period.
      Not while paused: decoding stops with the picture, as it does
      when MPEG_Update skips the decode. */
   if(ARatePhase >= (1U << 16) && !ARing_Count && (AFIFO.count || AEndPending)
      && PauseIntvl != MPEG_INTVL_HOLD)
      RunAudio();

   while(ARatePhase >= (1U << 16))
   {
      if(!ARing_Count)
      {
         /* Underrun.  Hold the last sample rather than emitting a zero:
            a dropout in the middle of a decoded stream is a click, and
            holding is both quieter and a better signal that the decoder
            fell behind than silence is. */
         break;
      }

      ACur[0] = ARing[ARing_RP * 2 + 0];
      ACur[1] = ARing[ARing_RP * 2 + 1];

      ARing_RP = (ARing_RP + 1) % MPEG_ARING_FRAMES;
      ARing_Count--;

      ACurValid   = true;
      ARatePhase -= (1U << 16);
   }

   /* An underrun leaves phase above unity; clear it so the backlog does
      not turn into a burst of consumption once audio resumes. */
   if(ARatePhase >= (1U << 16))
      ARatePhase = 0;

   {
      int16_t l = ACur[0];
      int16_t r = ACur[1];

      ApplyMute(&l, &r);

      out[0] = (uint16_t)l;
      out[1] = (uint16_t)r;
   }

   return true;
}

/*
 *
 * Decode
 *
 */

/* Drain the audio ES FIFO through rmp3.  Separate from the picture
   cadence: an MPEG audio frame is 1152 samples and lines up with
   nothing in particular on the video side. */
static void RunAudio(void)
{
   uint8_t staging[4096];

   if(!Audio || (!AFIFO.count && !AEndPending) || !AudioTransfers())
      return;

   while(ARing_Count < MPEG_ARING_HOLD)
   {
      uint32_t avail = AEndPending ? AEndBytes : AFIFO.count;
      uint32_t take  = (avail > sizeof(staging)) ? (uint32_t)sizeof(staging) : avail;
      size_t   read  = 0;
      size_t   wrote = 0;
      int16_t *pcm   = APCM;
      int      st;

      if(!take && !AEndPending)
         break;

      rmp3_stream_set_in(Audio, FIFO_Window(&AFIFO, staging, take), take);
      /* The decoder writes into the ring itself where the run up to
         the ring's end takes a whole frame.  The ring is under its hold
         level here, so that run is free. */
      if(ARing && ARing_WP + RMP3_MAX_SAMPLES_PER_FRAME / 2 <= MPEG_ARING_FRAMES)
         pcm = ARing + ARing_WP * 2;

      rmp3_stream_set_out_s16(Audio, pcm, RMP3_MAX_SAMPLES_PER_FRAME / 2);

      /* The window holds the rest of the stream that ended. */
      if(AEndPending && take == avail)
         rmp3_stream_set_eof(Audio);

      st = rmp3_stream_process(Audio, &read, &wrote);

      FIFO_Drop(&AFIFO, (uint32_t)read);
      if(AEndPending)
         AEndBytes -= (uint32_t)read;

      if(wrote)
      {
         unsigned ch = 2, rate = 44100;

         rmp3_stream_info(Audio, &ch, &rate);

         AudioChannels = ch ? ch : 2;
         AudioRate     = rate ? rate : 44100;

         /* Rounded rather than truncated: at 32000 Hz truncation would
            accumulate a sample of drift every few seconds. */
         ARateStep = (uint32_t)((((uint64_t)AudioRate << 16) + (MPEG_SCSP_RATE / 2))
                                / MPEG_SCSP_RATE);
         if(!ARateStep)
            ARateStep = 1U << 16;

         if(pcm == APCM)
            ARing_Push(APCM, (uint32_t)wrote, AudioChannels);
         else
            ARing_Commit((uint32_t)wrote, AudioChannels);

         AudioStatus = MPEG_STA_DEC | MPEG_STA_OUTL
                     | ((AudioChannels >= 2) ? MPEG_STA_OUTR : 0);

         if(!AudioReady)
         {
            AudioReady = true;
            RaiseInt(MPEG_INT_ASRDY);
         }

         RaiseInt(MPEG_INT_AORDY);

         if(!AudioStarted)
         {
            AudioStarted = true;
            RaiseInt(MPEG_INT_AOSTRT);
         }
      }

      if(st == RMP3_STREAM_END && AEndPending)
      {
         rmp3_stream_reset(Audio);
         AEndPending = false;
         continue;
      }

      if(st != RMP3_STREAM_OK)
         break;

      /* No forward progress on either side: the decoder wants a whole
         frame it has not been given yet.  Wait for more input rather
         than spinning on the same bytes. */
      if(!read && !wrote)
         break;
   }
}

bool MPEG_RunFrame(void)
{
   rmpeg1_video_frame_t frame;
   bool produced = false;
   bool flushed  = false;

   if(!Present || !Video)
      return false;

   /* A picture period that audio, ready to start, spends waiting for
      the first picture. */
   if(!VideoStarted && AState == MPEG_ASTV_TRNS && PlayMode == 0
      && Con[0].vidbufnum != MPEG_NUL_SEL && Con[0].audbufnum != MPEG_NUL_SEL
      && ASyncWait < MPEG_SYNC_WAIT)
      ASyncWait++;

   RunAudio();

   /* SeqSeen gates the frame-rate follow below and nothing else; the
      SQSTRT factor itself is raised by the start-code scanner, which
      sees the sequence header when it arrives rather than when the
      decoder gets round to it. */
   if(!SeqSeen && rmpeg1_video_has_sequence(Video))
      SeqSeen = true;

   {
      const uint32_t errs = rmpeg1_video_errors(Video);

      if(errs != LastVideoErrors)
      {
         LastVideoErrors = errs;
         VideoStatus |= MPEG_STV_ERR;
         RaiseInt(MPEG_INT_VDERR);
      }
   }

   if(!VideoTransfers())
      return false;

   /* The decoder reads the video buffer where it lies until a picture
      comes out, and the buffer gives up what it has read.  The span up
      to the ring's end is lent as one that ends there: the decoder keeps
      the unit it ends part way into, to complete from the ring's start. */
   for(;;)
   {
      const uint32_t run  = (VFIFO.size - VFIFO.rp < VFIFO.count)
                          ? VFIFO.size - VFIFO.rp : VFIFO.count;
      const bool     ends = run < VFIFO.count;
      size_t         used = 0;
      int            got  = rmpeg1_video_decode_lent(Video,
                               run ? VFIFO.data + VFIFO.rp : NULL, run, ends,
                               &used, &frame);

      FIFO_Drop(&VFIFO, (uint32_t)used);

      if(got)
      {
         /* Freeze holds the displayed picture while decoding
            continues, which is what separates strobe playback from slow
            playback: the stream advances either way, only the display
            refresh rate differs. */
         if(FreezeIntvl == MPEG_INTVL_HOLD)
            break;

         if(FreezeIntvl > MPEG_INTVL_NORMAL)
         {
            FreezeCount++;

            if(FreezeCount < FreezeIntvl)
               break;

            FreezeCount = 0;
         }

         ConvertFrame(&frame);

         FrameValid   = true;
         produced     = true;
         PictureInfo  = frame.coding_type;
         TemporalRef  = (uint8_t)frame.temporal_ref;

         VideoStatus = MPEG_STV_DEC | MPEG_STV_UPDPIC | MPEG_STV_RDY
                     | (Display.enabled ? MPEG_STV_DISP : 0);

         RaiseInt(MPEG_INT_VORDY);

         if(!VideoStarted)
         {
            VideoStarted = true;
            VideoStatus |= MPEG_STV_1STPIC;
            RaiseInt(MPEG_INT_VOSTRT);
         }

         break;
      }

      /* What follows is at the ring's start. */
      if(ends && used)
         continue;

      /* The decoder has read all it can of the stream up to the
         sequence end: let it release the picture it holds back, once. */
      if(SeqEndPending && !flushed)
      {
         rmpeg1_video_flush(Video);
         flushed = true;
         continue;
      }

      break;
   }

   if(flushed)
   {
      rmpeg1_video_reset(Video);
      SeqEndPending = false;
   }

   return produced;
}

bool MPEG_WantsPartition(uint8_t pnum)
{
   if(!Present || pnum >= 0x18)
      return false;

   /* CdcMpCon.bn is the buffer partition the decoder draws from.  This
      previously matched on cmod, which is not a selector at all but a
      set of switch and clear condition flags -- routing only appeared
      to work because both fields default to values that never matched
      a live partition.

      Either stream matching is enough and the sector is fed once: on a
      Video CD both elementary streams arrive interleaved in one Program
      Stream through one partition, and the card splits them.  Feeding
      twice because both connections name the same partition would
      duplicate every byte into the demuxer. */
   if(Con[0].vidbufnum != MPEG_NUL_SEL && Con[0].vidbufnum == pnum)
      return true;

   if(Con[0].audbufnum != MPEG_NUL_SEL && Con[0].audbufnum == pnum)
      return true;

   return false;
}

void MPEG_GetSourcePartitions(uint8_t src[2])
{
   src[0] = Present ? Con[0].vidbufnum : MPEG_NUL_SEL;
   src[1] = Present ? Con[0].audbufnum : MPEG_NUL_SEL;
}

bool MPEG_WantsSector(uint8_t pnum)
{
   if(!MPEG_ConsumesPartition(pnum))
      return false;

   if(Con[0].vidbufnum == pnum && VFIFO.count + MPEG_SECTOR_MAX > MPEG_VFIFO_HOLD)
      return false;

   if(Con[0].audbufnum == pnum && AFIFO.count + MPEG_SECTOR_MAX > MPEG_AFIFO_HOLD)
      return false;

   return true;
}

bool MPEG_ConsumesPartition(uint8_t pnum)
{
   if(!MPEG_WantsPartition(pnum))
      return false;

   if(Con[0].vidbufnum == pnum && (Con[0].vidcon & MPEG_CMOD_DEL))
      return true;

   if(Con[0].audbufnum == pnum && (Con[0].audcon & MPEG_CMOD_DEL))
      return true;

   return false;
}

void MPEG_Update(int64_t clocks)
{
   int64_t period;

   if(!Present || clocks <= 0)
      return;

   /* Follow the sequence header once the decoder has one.  11172-2
      codes exact rationals -- 30000/1001 and friends -- so this stays
      integer and the accumulated drift is zero rather than merely
      small. */
   if(SeqSeen && Video)
   {
      unsigned num = 0, den = 0;

      rmpeg1_video_framerate(Video, &num, &den);

      if(num && den)
      {
         FrameRateNum = num;
         FrameRateDen = den;
      }
   }

   period = (int64_t)(((uint64_t)MPEG_CDB_CLOCK * FrameRateDen) / FrameRateNum) << 32;

   if(period <= 0)
      return;

   FrameAccum += clocks;

   /* A long stall -- a savestate load, or a large timestamp jump --
      must not turn into thousands of decodes in one call.  Cap the
      backlog and drop the excess: real hardware that fell this far
      behind would have dropped those frames too, and catching up
      instantly would be worse than not catching up at all.

      MPEG_CATCHUP_FRAMES is well above anything normal operation
      produces -- the CD block's event handler runs far more often than
      once every four frames -- so this only bites on a genuine stall. */
   if(FrameAccum > period * MPEG_CATCHUP_FRAMES)
      FrameAccum = period * MPEG_CATCHUP_FRAMES;

   while(FrameAccum >= period)
   {
      FrameAccum -= period;

      VCounter = (uint16_t)(VCounter + 1);

      /* The CD block raises MPCM at each interval while the card is on,
         not only after a command. */
      if(CardOn)
         PendingHIRQ |= MPEG_HIRQ_MPCM;

      /* Video in preparation 2 starts its transfer at an interval,
         whether or not a picture is decoded in it: paused, in slow
         playback or with host-synced decode too. */
      VideoPrepared();

      /* Host-synced decode: the card waits for OUT_DECSYNC rather than
         decoding on its own VSYNC.  VCounter still advances, since it
         counts display intervals and not pictures. */
      if(Mode.dectimingmode == MPEG_DEC_HOST)
      {
         /* The strobe came before the picture was complete. */
         if(DecodePending && MPEG_RunFrame())
            DecodePending = false;
         continue;
      }

      /* Pause holds the decoder; VCounter keeps running because it is
         the card's vertical counter, not a picture counter, and
         software polls it to notice that the card is still alive. */
      if(PauseIntvl == MPEG_INTVL_HOLD)
         continue;

      if(PauseIntvl > MPEG_INTVL_NORMAL)
      {
         PauseCount++;

         if(PauseCount < PauseIntvl)
            continue;

         PauseCount = 0;
      }

      MPEG_RunFrame();
   }
}

const uint8_t *MPEG_GetFrameLuma(uint32_t *pitch)
{
   if(pitch)
      *pitch = FrameValid ? PicFront.y_stride : 0;
   return FrameValid ? PicFront.y : NULL;
}

const uint16_t *MPEG_LatchFrame(const uint8_t **luma, uint32_t *luma_pitch,
                                uint32_t *width, uint32_t *height)
{
   /* VDP2 lets go of the picture it had; it keeps the front one now, if
      there is one.  The render thread is idle here. */
   if(HoldLatched >= 0 && HoldLatched != HoldFront)
      rmpeg1_video_release(Video, HoldLatched);
   HoldLatched = -1;

   if(!FrameValid || !FrameMem)
   {
      if(luma)       *luma       = NULL;
      if(luma_pitch) *luma_pitch = 0;
      if(width)      *width      = 0;
      if(height)     *height     = 0;
      return NULL;
   }

   RGBLatched  = RGBFront;
   HoldLatched = HoldFront;
   PicLatched  = PicFront;

   if(luma)       *luma       = PicLatched.y;
   if(luma_pitch) *luma_pitch = PicLatched.y_stride;
   if(width)      *width      = FrameW;
   if(height)     *height     = FrameH;

   return FrameRGB[RGBLatched];
}

const uint16_t *MPEG_GetFrame(uint32_t *width, uint32_t *height)
{
   if(!FrameValid)
   {
      if(width)  *width  = 0;
      if(height) *height = 0;
      return NULL;
   }

   if(width)  *width  = FrameW;
   if(height) *height = FrameH;

   return FrameRGB[RGBFront];
}

const MPEG_DisplayState *MPEG_GetDisplayState(void)
{
   return &Display;
}

bool MPEG_HighDefinition(void)
{
   return Mode.vidplaymode == MPEG_ACT_HMOV || Mode.vidplaymode == MPEG_ACT_HSTL;
}

bool MPEG_DirectOutput(void)
{
   /* CDC_MPOUT_HOST routes the picture to host transfer rather than to
      VDP2's external background, so the compositor must stand down --
      otherwise a title that pulls frames into its own VRAM would also
      get them drawn underneath, which is not what it asked for. */
   return Present && (Mode.outmode == MPEG_OUT_VDP2);
}

/*
 *
 * Savestates
 *
 */

void MPEG_StateAction(StateMem *sm, const unsigned load, const bool data_only)
{
   SFORMAT StateRegs[] =
   {
      SFVAR(Present),
      SFVAR(AuthState),
      SFVAR(CardOn),

      SFVAR(IntFlags),
      SFVAR(IntMask),
      SFVAR(PendingHIRQ),
      SFVAR(SeqSeen),
      SFVAR(SCWindow),
      SFVAR(VideoStarted),
      SFVAR(AudioStarted),
      SFVAR(VideoReady),
      SFVAR(AudioReady),
      SFVAR(LastVideoErrors),

      SFVAR(Mode.vidplaymode),
      SFVAR(Mode.dectimingmode),
      SFVAR(Mode.outmode),
      SFVAR(Mode.slmode),

      SFVAR(Con->audcon,    2, sizeof(*Con), Con),
      SFVAR(Con->audlay,    2, sizeof(*Con), Con),
      SFVAR(Con->audbufnum, 2, sizeof(*Con), Con),
      SFVAR(Con->vidcon,    2, sizeof(*Con), Con),
      SFVAR(Con->vidlay,    2, sizeof(*Con), Con),
      SFVAR(Con->vidbufnum, 2, sizeof(*Con), Con),

      SFVAR(Stm->audstm,     2, sizeof(*Stm), Stm),
      SFVAR(Stm->audstmid,   2, sizeof(*Stm), Stm),
      SFVAR(Stm->audchannum, 2, sizeof(*Stm), Stm),
      SFVAR(Stm->vidstm,     2, sizeof(*Stm), Stm),
      SFVAR(Stm->vidstmid,   2, sizeof(*Stm), Stm),
      SFVAR(Stm->vidchannum, 2, sizeof(*Stm), Stm),

      SFVAR(ActionStatus),
      SFVAR(VState),
      SFVAR(AState),
      SFVAR(VCounter),
      SFVAR(PictureInfo),
      SFVAR(AudioStatus),
      SFVAR(VideoStatus),

      SFVAR(AudioMute),
      SFVAR(PauseIntvl),
      SFVAR(FreezeIntvl),
      SFVAR(PauseCount),
      SFVAR(FreezeCount),
      SFVAR(TemporalRef),
      SFVAR(ImgFB),
      SFVAR(ImgWin->x, MPEG_NUM_FBUF, sizeof(*ImgWin), ImgWin),
      SFVAR(ImgWin->y, MPEG_NUM_FBUF, sizeof(*ImgWin), ImgWin),
      SFVAR(ImgWin->w, MPEG_NUM_FBUF, sizeof(*ImgWin), ImgWin),
      SFVAR(ImgWin->h, MPEG_NUM_FBUF, sizeof(*ImgWin), ImgWin),
      SFVAR(LSIRegs[0]),
      SFVAR(LSIRegs[1]),

      SFVAR(Display.enabled),
      SFVAR(Display.fbn),
      SFVAR(Display.ofs_x),
      SFVAR(Display.ofs_y),
      SFVAR(Display.rat_x),
      SFVAR(Display.rat_y),
      SFVAR(Display.fade_c),
      SFVAR(Display.itp),
      SFVAR(Display.trp),
      SFVAR(Display.moz_h),
      SFVAR(Display.moz_v),
      SFVAR(Display.soft_h),
      SFVAR(Display.soft_v),
      SFVAR(Display.x),
      SFVAR(Display.y),
      SFVAR(Display.w),
      SFVAR(Display.h),
      SFVAR(Display.src_x),
      SFVAR(Display.src_y),
      SFVAR(Display.border_color),
      SFVAR(Display.fade),

      SFVAR(ARatePhase),
      SFVAR(ARateStep),
      SFVAR(AudioRate),
      SFVAR(AudioChannels),

      SFVAR(WindowSizeSet),
      SFVAR(WinReg.src_x),
      SFVAR(WinReg.src_y),
      SFVAR(WinReg.rat_x),
      SFVAR(WinReg.rat_y),
      SFVAR(WinReg.x),
      SFVAR(WinReg.y),
      SFVAR(WinReg.w),
      SFVAR(WinReg.h),
      SFVAR(WinReg.ofs_x),
      SFVAR(WinReg.ofs_y),
      SFVAR(WinReg.size_set),
      SFVAR(FrameAccum),
      SFVAR(FrameRateNum),
      SFVAR(FrameRateDen),

      SFVAR(VideoPTS),
      SFVAR(PlayMode),
      SFVAR(TransferModeA),
      SFVAR(TransferModeV),
      SFVAR(VPrepSectors),
      SFVAR(APrepSectors),
      SFVAR(VBVBytes),
      SFVAR(SeqHdr),
      SFVAR(SeqHdrFill),
      SFVAR(SyncWait),
      SFVAR(ASyncWait),
      SFVAR(SeqEndPending),
      SFVAR(AEndPending),
      SFVAR(AEndBytes),
      SFVAR(DecodePending),
      SFVAR(AudioPTS),
      SFVAR(LastSCR),

      SFEND
   };

   /* A state that does not say the card is on holds a card that is
      off, and audio that has not waited for a picture. */
   if(load)
   {
      CardOn    = false;
      ASyncWait = 0;
   }

   MDFNSS_StateAction(sm, load, data_only, StateRegs, "MPEG", true);

   if(load)
   {
      /* Neither the ES FIFOs nor the demuxer's parse state are
         serialised.  The demuxer holds a partially-parsed packet and a
         start-code hunt position; restoring elementary stream that a
         stale parser then appended to would splice two unrelated
         packets together.  Dropping both is correct and cheap: the CD
         block re-feeds from the restored disc position and the parser
         resynchronises on the next start code, which is exactly the
         mid-stream entry case rmpeg1_ps is built to handle.

         The timestamps above are kept, because they are what the
         decode-timing comparison against SCR needs in order to resume
         at the right presentation point rather than from zero. */
      if(Demux)
         rmpeg1_ps_reset(Demux);

      /* Same reasoning applies one layer down.  rmpeg1_video holds
         reference pictures and a partially-decoded slice, rmp3 holds
         filter-bank history; neither is serialised, and feeding
         restored ES into stale state would decode against the wrong
         references.  Both resynchronise on the next start code, and
         rmpeg1_video counts the unreconstructable pictures it steps
         over rather than emitting garbage. */
      if(Video)
         rmpeg1_video_reset(Video);

      if(Audio)
      {
         rmp3_stream_free(Audio);
         Audio = rmp3_stream_new();
      }

      FIFO_Clear(&VFIFO);
      FIFO_Clear(&AFIFO);
      AEndPending = false;

      ARing_RP    = 0;
      ARing_WP    = 0;
      ARing_Count = 0;

      VDropped   = 0;
      ADropped   = 0;

      FrameValid = false;
   }
}
