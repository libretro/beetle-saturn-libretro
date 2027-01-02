/*
   Standalone regression oracle for the Video CD Card command surface.

   Links mednafen/ss/mpeg.c against stubs for the savestate and VFS
   layers so the CD-block-visible behaviour can be exercised without
   standing up a whole Saturn.

   Build:
     cc -std=gnu89 -Wall -Wextra -Wdeclaration-after-statement -g \
        -I. -Imednafen -Imednafen/include -Ilibretro-common/include \
        -D__LIBRETRO__ \
        tools/mpeg_cmd_test.c mednafen/ss/mpeg.c \
        libretro-common/formats/mp3/rmp3.c \
        libretro-common/formats/mpeg1/rmpeg1_ps.c \
        libretro-common/formats/mpeg1/rmpeg1_video.c \
        -lm -o mpeg_cmd_test
     ./mpeg_cmd_test

   The end-to-end decode section is skipped unless MPEG_TEST_STREAM
   points at a Video CD elementary file. Generate one with:

     ffmpeg -f lavfi -i testsrc=size=352x240:rate=30000/1001:duration=1.5 \
            -f lavfi -i sine=frequency=440:sample_rate=44100:duration=1.5 \
            -target ntsc-vcd vcd.mpg

   The colour conversion was cross-checked against ffmpeg's own decode
   of the same picture: mean absolute error 0.73/255, max 9, with 0.01%
   of samples differing by more than 8. That residual is RGB555
   quantisation plus the chroma upsampler -- swscale interpolates, this
   replicates, matching what the card did at 352x240.
*/

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "mednafen/ss/mpeg.h"
#include <formats/rmpeg1_ps.h>
#include <formats/rmpeg1_video.h>
#include <formats/rmp3.h>

/* ---- stubs ------------------------------------------------------- */

int MDFNSS_StateAction(void *st, int load, int data_only,
                       SFORMAT *sf, const char *name, bool optional)
{
   (void)st; (void)load; (void)data_only; (void)sf; (void)name; (void)optional;
   return 1;
}

/* The harness never opens a real ROM.  MPEG_Init(TEST_ROM) reads a
   stand-in through these, which is enough for MPEG_Auth() to succeed. */
static uint8_t TestROM[16];
static int64_t TestROMPos;

#define TEST_ROM ((RFILE *)(void *)TestROM)

int64_t filestream_seek(RFILE *stream, int64_t offset, int seek_position)
{
   if(stream != TEST_ROM)
      return -1;

   TestROMPos = offset;
   if(seek_position == RETRO_VFS_SEEK_POSITION_END)
      TestROMPos += (int64_t)sizeof(TestROM);

   return 0;
}

int64_t filestream_tell(RFILE *stream)
{
   return (stream == TEST_ROM) ? TestROMPos : -1;
}

int64_t filestream_read(RFILE *stream, void *data, int64_t len)
{
   if(stream != TEST_ROM || TestROMPos < 0 || TestROMPos + len > (int64_t)sizeof(TestROM))
      return -1;

   memcpy(data, TestROM + TestROMPos, (size_t)len);
   TestROMPos += len;

   return len;
}

/* ---- harness ----------------------------------------------------- */

static int failures;
static int checks;

static void expect_eq(const char *what, unsigned long got, unsigned long want)
{
   checks++;
   if(got != want)
   {
      failures++;
      printf("  FAIL %-42s got 0x%04lX want 0x%04lX\n", what, got, want);
   }
}

static void expect_true(const char *what, int cond)
{
   checks++;
   if(!cond)
   {
      failures++;
      printf("  FAIL %-42s\n", what);
   }
}

/* ---- MPEG-1 Program Stream fixture ------------------------------- */

/* A minimal but structurally valid ISO/IEC 11172-1 stream: one pack
   header, then a video packet with a PTS, an audio packet with a PTS, a
   padding packet, a second video packet without a PTS, and the end
   code.  Payload sizes are chosen to be distinctive so a mis-sliced
   packet shows up as a wrong byte count rather than a plausible one. */

#define PS_VIDEO_A_BYTES 1000
#define PS_VIDEO_B_BYTES  600
#define PS_AUDIO_BYTES    800
#define PS_VIDEO_BYTES   (PS_VIDEO_A_BYTES + PS_VIDEO_B_BYTES)

#define PS_VIDEO_PTS 0x00012345UL
#define PS_AUDIO_PTS 0x00012300UL

static uint8_t *put_startcode(uint8_t *p, uint8_t id)
{
   *p++ = 0x00; *p++ = 0x00; *p++ = 0x01; *p++ = id;
   return p;
}

/* 33-bit timestamp in the 5-byte marker-interleaved form.  tag is 0x02
   for a lone PTS. */
static uint8_t *put_ts(uint8_t *p, uint8_t tag, uint64_t ts)
{
   *p++ = (uint8_t)((tag << 4) | (((ts >> 30) & 0x07) << 1) | 1);
   *p++ = (uint8_t)((ts >> 22) & 0xFF);
   *p++ = (uint8_t)((((ts >> 15) & 0x7F) << 1) | 1);
   *p++ = (uint8_t)((ts >> 7) & 0xFF);
   *p++ = (uint8_t)(((ts & 0x7F) << 1) | 1);
   return p;
}

static uint8_t *put_packet(uint8_t *p, uint8_t stream_id,
                           uint64_t pts, size_t payload, uint8_t fill)
{
   size_t hdr = (pts != RMPEG1_PS_NO_PTS) ? 5 : 1;
   size_t len = payload + hdr;
   size_t i;

   p = put_startcode(p, stream_id);
   *p++ = (uint8_t)(len >> 8);
   *p++ = (uint8_t)(len & 0xFF);

   if(pts != RMPEG1_PS_NO_PTS)
      p = put_ts(p, 0x02, pts);
   else
      *p++ = 0x0F;   /* no PTS/DTS */

   for(i = 0; i < payload; i++)
      *p++ = fill;

   return p;
}

static size_t build_ps(uint8_t *buf, size_t cap)
{
   uint8_t *p = buf;
   size_t i;

   (void)cap;

   /* pack header: start code, SCR (tag 0x02), mux_rate */
   p = put_startcode(p, 0xBA);
   p = put_ts(p, 0x02, 0x00012000UL);
   *p++ = 0x80 | ((3528 >> 15) & 0x7F);
   *p++ = (uint8_t)((3528 >> 7) & 0xFF);
   *p++ = (uint8_t)(((3528 & 0x7F) << 1) | 1);

   p = put_packet(p, 0xE0, PS_VIDEO_PTS, PS_VIDEO_A_BYTES, 0x11);
   p = put_packet(p, 0xC0, PS_AUDIO_PTS, PS_AUDIO_BYTES,   0x22);

   /* padding packet -- must be consumed and never surface */
   p = put_startcode(p, 0xBE);
   *p++ = 0x00; *p++ = 0x20;
   for(i = 0; i < 0x20; i++)
      *p++ = 0xFF;

   p = put_packet(p, 0xE0, RMPEG1_PS_NO_PTS, PS_VIDEO_B_BYTES, 0x33);

   p = put_startcode(p, 0xB9);   /* ISO_11172_end_code */

   return (size_t)(p - buf);
}

/* Eight 64x48 pictures, I, P and B, as FFmpeg's mpeg1video encoder
   wrote them from testsrc2: a sequence header, a GOP and the pictures,
   with no sequence end, so that copies of it run on as one stream. */
static const uint8_t VideoES[] =
{
   0x00, 0x00, 0x01, 0xb3, 0x04, 0x00, 0x30, 0x13, 0xff, 0xff, 0xe0, 0x18, 0x00, 0x00, 0x01, 0xb8,
   0x00, 0x08, 0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0f, 0xff, 0xf8, 0x00, 0x00, 0x01, 0x01,
   0x23, 0xf9, 0xc2, 0x30, 0x06, 0x84, 0x20, 0x18, 0x06, 0x13, 0x40, 0xaa, 0x86, 0xa4, 0x95, 0x98,
   0x0c, 0xf4, 0x96, 0x94, 0xa7, 0xe4, 0x21, 0x05, 0x14, 0xe9, 0x4a, 0x78, 0xe4, 0x6f, 0xcd, 0xb7,
   0x80, 0x84, 0x84, 0x00, 0xb8, 0x07, 0x64, 0xc2, 0x89, 0xa5, 0xa0, 0x6a, 0x10, 0x1a, 0x92, 0x66,
   0xce, 0x05, 0x70, 0x6e, 0x26, 0xbe, 0xdc, 0x30, 0x06, 0xdb, 0xe0, 0xd2, 0x5b, 0x81, 0xe1, 0x8e,
   0xcb, 0x66, 0xac, 0x01, 0x8a, 0x0b, 0x28, 0x10, 0x44, 0xc0, 0x76, 0x4b, 0x00, 0xb0, 0x30, 0x30,
   0x00, 0xe4, 0xa4, 0x81, 0x5f, 0xb2, 0x50, 0x42, 0x2c, 0x86, 0x8e, 0x50, 0x61, 0x69, 0xdc, 0x0f,
   0x12, 0xcd, 0xe1, 0x00, 0x4f, 0xe7, 0xbb, 0x01, 0xa5, 0x13, 0x40, 0x04, 0x20, 0x06, 0x60, 0x37,
   0x70, 0x28, 0x08, 0x60, 0xe0, 0x06, 0xa4, 0xac, 0x06, 0x39, 0x37, 0x00, 0xc0, 0x06, 0xdc, 0x9a,
   0x4a, 0x38, 0x94, 0x03, 0x70, 0x3e, 0x08, 0x60, 0xae, 0xa1, 0xb7, 0x9c, 0x00, 0xb0, 0x01, 0x61,
   0x30, 0x01, 0xe0, 0x63, 0x06, 0x13, 0x7a, 0x0b, 0x25, 0x04, 0x96, 0x56, 0x03, 0x00, 0x65, 0x21,
   0x9d, 0x25, 0x62, 0xb8, 0xcd, 0xc0, 0xba, 0x73, 0xa4, 0x92, 0x94, 0xac, 0x91, 0xcf, 0xbe, 0x88,
   0x02, 0xe0, 0x0c, 0x52, 0x82, 0x18, 0x06, 0x80, 0x3b, 0x0c, 0x26, 0x20, 0xa0, 0xd4, 0x21, 0x03,
   0x0b, 0xcc, 0x4b, 0x0c, 0xc4, 0x32, 0x66, 0x25, 0x96, 0x4b, 0x74, 0x71, 0x9b, 0x7f, 0x92, 0x48,
   0xdf, 0x65, 0xa7, 0x5e, 0x04, 0x80, 0x28, 0x00, 0x54, 0x01, 0x88, 0x0e, 0x8b, 0x18, 0x05, 0x09,
   0x68, 0x1a, 0x31, 0x38, 0x0c, 0x80, 0xed, 0x09, 0x42, 0x50, 0x9c, 0xe8, 0x4a, 0x39, 0x68, 0x2d,
   0x1f, 0x73, 0x3e, 0xde, 0xea, 0x90, 0xc0, 0x08, 0x00, 0x0c, 0x00, 0xa2, 0x32, 0x43, 0x40, 0x4c,
   0xdb, 0xfc, 0x8c, 0x08, 0x5f, 0x40, 0x27, 0xfd, 0x29, 0xe7, 0x21, 0x08, 0x41, 0x37, 0xa5, 0x3f,
   0x8e, 0xdb, 0xdc, 0xa0, 0x18, 0x20, 0x0c, 0x80, 0x08, 0x48, 0x69, 0x1a, 0x03, 0xb2, 0x60, 0x69,
   0x44, 0x22, 0x80, 0xc9, 0x48, 0x60, 0x03, 0xfe, 0x4c, 0x26, 0x72, 0x89, 0xa0, 0x61, 0x1b, 0xe3,
   0xd2, 0xfb, 0x74, 0x04, 0x7e, 0x48, 0xf5, 0xe0, 0x27, 0x41, 0x2b, 0x80, 0x5c, 0x4d, 0x40, 0xd0,
   0x28, 0x18, 0x18, 0x50, 0x69, 0x43, 0x4b, 0xce, 0x01, 0x57, 0x0d, 0x26, 0x64, 0x06, 0x12, 0xf7,
   0xfc, 0xee, 0xae, 0x35, 0x4e, 0x7f, 0xbc, 0x40, 0xc2, 0x68, 0x0e, 0xca, 0x2f, 0x95, 0x80, 0x62,
   0x03, 0xbd, 0x8f, 0x50, 0x69, 0x79, 0x60, 0x63, 0x24, 0x61, 0xee, 0x35, 0xc2, 0x09, 0x0e, 0x28,
   0xcb, 0xc3, 0x00, 0xcc, 0x03, 0x32, 0x18, 0x0e, 0xf2, 0x09, 0xa4, 0xd0, 0x2e, 0x91, 0x83, 0x1d,
   0x3f, 0xa4, 0x23, 0x10, 0xd2, 0x50, 0xdc, 0xff, 0xe2, 0x53, 0x01, 0x70, 0x1c, 0xb2, 0xcf, 0x65,
   0xdf, 0x8d, 0x00, 0x33, 0x00, 0x7c, 0x01, 0x60, 0x05, 0xa4, 0xb0, 0x80, 0x1b, 0x80, 0x58, 0xc3,
   0x09, 0xa0, 0x64, 0x06, 0xe3, 0x46, 0x00, 0xd8, 0x06, 0xcc, 0x03, 0x70, 0x32, 0xe0, 0x24, 0x18,
   0x35, 0x96, 0xcd, 0x5e, 0x1a, 0x18, 0x01, 0x80, 0x03, 0xb2, 0x90, 0x5a, 0x30, 0x19, 0xc5, 0x24,
   0x34, 0xae, 0xe0, 0x64, 0xa4, 0x94, 0x5e, 0xfb, 0x25, 0x05, 0x95, 0xc6, 0x25, 0x09, 0xcc, 0x72,
   0x76, 0xe6, 0x9b, 0x7a, 0xb0, 0x30, 0x43, 0x04, 0x1e, 0xb0, 0x01, 0x18, 0x05, 0xa0, 0x84, 0x10,
   0x08, 0x61, 0x00, 0x02, 0x52, 0x52, 0x00, 0xc0, 0x05, 0xa0, 0x07, 0x40, 0x16, 0x00, 0x5a, 0x4a,
   0x38, 0x0c, 0x00, 0x5a, 0xa1, 0xa0, 0x86, 0x0a, 0xea, 0x1a, 0xd7, 0x2c, 0x04, 0xc5, 0x00, 0xdc,
   0xb0, 0x06, 0xe0, 0x54, 0xb1, 0xa0, 0x21, 0x21, 0x13, 0x43, 0x08, 0x41, 0x80, 0x64, 0xa4, 0x0c,
   0x00, 0x3b, 0xe0, 0x50, 0x0a, 0x72, 0x88, 0x60, 0x36, 0x42, 0x3e, 0x3d, 0x2f, 0x91, 0xd1, 0xc6,
   0x7e, 0xa4, 0x25, 0x57, 0xd9, 0x93, 0x40, 0x0c, 0x00, 0x1e, 0x01, 0x44, 0x62, 0xca, 0x0c, 0x26,
   0x39, 0x28, 0xa2, 0xdc, 0x0c, 0x14, 0x10, 0x92, 0xcb, 0xc8, 0xe0, 0x50, 0x02, 0x62, 0xb0, 0x19,
   0x46, 0xfd, 0x3d, 0xd2, 0x84, 0xb6, 0x58, 0x66, 0xcb, 0xbd, 0x02, 0x68, 0x08, 0x4b, 0x01, 0x88,
   0x62, 0x43, 0x03, 0x4a, 0x42, 0x51, 0xd3, 0xd1, 0xd0, 0x9c, 0xf9, 0x28, 0x40, 0x4e, 0x26, 0xb7,
   0x4a, 0x40, 0xb7, 0xfb, 0x6c, 0x11, 0xf3, 0x9c, 0x9f, 0x75, 0x80, 0x3f, 0x00, 0x74, 0x00, 0xd8,
   0xa0, 0x29, 0xc0, 0x2b, 0x0c, 0x08, 0x2d, 0x25, 0x23, 0x62, 0x59, 0x0f, 0xa5, 0x29, 0xe9, 0xcc,
   0x84, 0x20, 0xa4, 0x8d, 0x4f, 0x14, 0x8c, 0xf7, 0x6c, 0x10, 0x45, 0x80, 0x10, 0x01, 0x80, 0x32,
   0x01, 0x60, 0x41, 0x2c, 0x06, 0xcc, 0x4b, 0x01, 0x89, 0x2c, 0x0c, 0xbb, 0x01, 0x80, 0x30, 0x4b,
   0x03, 0x24, 0xb0, 0x1e, 0x0c, 0x76, 0x59, 0xd7, 0x38, 0x01, 0xe9, 0x44, 0xa0, 0x41, 0x13, 0x21,
   0x95, 0x8b, 0x01, 0x81, 0x08, 0x98, 0x18, 0x4d, 0x0c, 0x25, 0x96, 0x87, 0xe0, 0x3a, 0xe4, 0xd2,
   0x12, 0x0a, 0x26, 0x01, 0x94, 0x27, 0xf3, 0xba, 0xbf, 0x4f, 0x19, 0xba, 0x93, 0xd7, 0x77, 0x09,
   0x41, 0xa0, 0x02, 0x50, 0x03, 0x70, 0x32, 0x08, 0x40, 0xc0, 0x86, 0x0c, 0x00, 0x6e, 0x33, 0x12,
   0x80, 0x6e, 0x00, 0x7c, 0x03, 0x60, 0x32, 0x30, 0xe2, 0x50, 0x19, 0x03, 0xe0, 0x13, 0x3a, 0x86,
   0xdc, 0x40, 0x1a, 0x00, 0x30, 0x01, 0x02, 0x49, 0x8e, 0x10, 0x80, 0x82, 0xcb, 0x52, 0x11, 0x9d,
   0x28, 0x2f, 0xa3, 0x10, 0x9b, 0x14, 0x9c, 0x4b, 0x4e, 0xd9, 0x2a, 0x4a, 0x52, 0xb5, 0x15, 0xcf,
   0xb8, 0xc0, 0x1d, 0x00, 0x39, 0x01, 0xd8, 0x03, 0x82, 0x17, 0x26, 0x00, 0x98, 0x02, 0x82, 0x8b,
   0x02, 0xb8, 0x69, 0x44, 0xcf, 0xca, 0xc8, 0x1a, 0x18, 0x53, 0x81, 0x54, 0xe4, 0x06, 0x94, 0xe8,
   0x43, 0x64, 0x7f, 0xd0, 0x8c, 0xa5, 0x97, 0xa0, 0x00, 0x00, 0x01, 0x02, 0x23, 0xf9, 0x58, 0x03,
   0xe0, 0x43, 0x09, 0x0c, 0x01, 0x18, 0x00, 0xd7, 0xd5, 0x81, 0x50, 0x3c, 0x1e, 0x44, 0xac, 0x00,
   0x7c, 0x08, 0x61, 0x21, 0x80, 0x23, 0x00, 0x1a, 0xfa, 0xb0, 0x2a, 0x07, 0x83, 0xc8, 0x97, 0x02,
   0x41, 0x0f, 0xe9, 0x20, 0x2b, 0x49, 0x16, 0xf6, 0x80, 0x10, 0x12, 0x00, 0x32, 0x04, 0x70, 0x64,
   0x02, 0x58, 0x35, 0xec, 0x26, 0x80, 0xe3, 0x87, 0x11, 0xed, 0x96, 0x32, 0x68, 0x0e, 0x38, 0x71,
   0x1e, 0xd9, 0x73, 0x06, 0x1c, 0x1f, 0x7c, 0xf8, 0x08, 0x40, 0x27, 0xc0, 0x2a, 0xc4, 0x7f, 0x7e,
   0x56, 0xd0, 0x05, 0x40, 0xf0, 0x79, 0x12, 0xcf, 0x68, 0x02, 0xa0, 0x78, 0x3c, 0x89, 0x7d, 0x91,
   0x44, 0x9d, 0x74, 0x80, 0xc4, 0x10, 0xc1, 0x52, 0x1c, 0x47, 0xd7, 0xb0, 0x9a, 0x03, 0x8e, 0x1c,
   0x47, 0xb6, 0x58, 0xc9, 0xa0, 0x38, 0xe1, 0xc4, 0x7b, 0x65, 0xc2, 0x18, 0x70, 0x7d, 0xc6, 0x00,
   0xd0, 0x10, 0xc1, 0xd2, 0x08, 0xff, 0x9c, 0x00, 0x68, 0x88, 0x00, 0x00, 0x01, 0x03, 0x23, 0xf9,
   0xa0, 0x06, 0x80, 0x1a, 0x81, 0x42, 0x60, 0x14, 0x28, 0xa2, 0xcb, 0x6f, 0x86, 0xbe, 0x18, 0x9e,
   0x7a, 0x7f, 0x33, 0x56, 0x80, 0x66, 0x00, 0xc4, 0x03, 0x00, 0x28, 0x4a, 0x03, 0x24, 0x31, 0x83,
   0x46, 0xb0, 0x16, 0x0d, 0xe7, 0x30, 0xe2, 0xbd, 0xd7, 0xbd, 0x00, 0x02, 0x50, 0x44, 0x07, 0x04,
   0x8f, 0xc0, 0x4c, 0x03, 0xbe, 0x70, 0x84, 0x01, 0x90, 0x61, 0x0c, 0x87, 0x9f, 0x96, 0x13, 0xd3,
   0xfb, 0x7c, 0x3b, 0xf1, 0xde, 0xfa, 0xf0, 0x40, 0x35, 0x00, 0xc4, 0x9a, 0x01, 0x78, 0x02, 0xf0,
   0x0b, 0x80, 0x2e, 0x0d, 0xc5, 0x62, 0x67, 0x41, 0x35, 0x03, 0x4a, 0xdf, 0x06, 0xb0, 0x60, 0x0c,
   0x03, 0x53, 0x97, 0xd3, 0xd0, 0xee, 0x8c, 0xe1, 0x17, 0xe7, 0x40, 0x62, 0x00, 0x56, 0x00, 0xd0,
   0x98, 0x4c, 0x4a, 0x4b, 0x01, 0x8b, 0x6c, 0xcf, 0xc0, 0x6c, 0x43, 0xe7, 0xfd, 0x8c, 0x0c, 0xba,
   0xc0, 0x83, 0xa2, 0x00, 0x98, 0x11, 0x7d, 0x01, 0x28, 0x1c, 0x07, 0x60, 0x9a, 0x0b, 0x7b, 0xc0,
   0x06, 0xa0, 0x86, 0x1a, 0x4d, 0x04, 0x80, 0x30, 0x4b, 0xfd, 0x45, 0xec, 0x6f, 0x9c, 0x01, 0x00,
   0x02, 0x00, 0x13, 0x13, 0x43, 0x3f, 0xe5, 0x81, 0x52, 0x4f, 0xca, 0x49, 0x43, 0xb0, 0x00, 0xa2,
   0xfc, 0xfc, 0x00, 0xbc, 0x0a, 0x20, 0x02, 0xe0, 0x10, 0x94, 0x18, 0x19, 0xff, 0xdc, 0x84, 0x82,
   0xc0, 0xbb, 0x7e, 0xfc, 0xb2, 0xf1, 0x99, 0x0a, 0x55, 0xfe, 0x48, 0x00, 0xb4, 0x30, 0x79, 0x3b,
   0x90, 0x2d, 0xc0, 0x19, 0x80, 0x62, 0x03, 0xa0, 0x28, 0x4a, 0x03, 0x25, 0x8c, 0x1a, 0x35, 0x82,
   0x13, 0xce, 0x61, 0xc8, 0xf4, 0xbd, 0x08, 0x02, 0x50, 0x44, 0x07, 0x04, 0x8f, 0xc0, 0x4c, 0x03,
   0xbf, 0xa4, 0x00, 0x60, 0x00, 0x62, 0x02, 0x70, 0xd2, 0x6a, 0x11, 0xca, 0x02, 0x8d, 0xdc, 0xe4,
   0x16, 0x3b, 0x82, 0x37, 0xe5, 0xec, 0x00, 0x2b, 0x2f, 0x80, 0x80, 0x02, 0xe2, 0x19, 0x0c, 0xa6,
   0xe9, 0x28, 0x94, 0xd9, 0x2b, 0xcb, 0x0d, 0x46, 0x5b, 0x37, 0x34, 0x7d, 0xe3, 0x01, 0x88, 0x02,
   0xb0, 0x0b, 0x89, 0x84, 0xc4, 0xa5, 0x24, 0x36, 0xd9, 0x9f, 0x81, 0x82, 0x6f, 0x3f, 0xec, 0x61,
   0x57, 0x54, 0x10, 0x76, 0xc0, 0x19, 0x02, 0x2f, 0xb8, 0x25, 0x02, 0x81, 0x50, 0x4d, 0x04, 0xbd,
   0x38, 0x03, 0x70, 0x43, 0x0c, 0x26, 0x82, 0x40, 0x18, 0x25, 0xfe, 0xa2, 0xf6, 0x17, 0xcd, 0x00,
   0x80, 0x01, 0xf9, 0x34, 0x9a, 0x57, 0xfd, 0x05, 0x12, 0x59, 0x59, 0x23, 0xb0, 0x0f, 0x6f, 0x9f,
   0x04, 0x03, 0xe0, 0x10, 0x14, 0x00, 0xa4, 0x01, 0xb1, 0x0c, 0x07, 0x60, 0x3b, 0xe9, 0x29, 0x25,
   0x00, 0x84, 0xb2, 0x66, 0xc4, 0xcf, 0xb2, 0x06, 0x62, 0x61, 0x09, 0x2f, 0xc6, 0xe2, 0xfb, 0xba,
   0x79, 0xb0, 0x00, 0x00, 0x01, 0x00, 0x00, 0xd7, 0xff, 0xf8, 0x80, 0x00, 0x00, 0x01, 0x01, 0x22,
   0x98, 0x84, 0x23, 0x32, 0xf1, 0xe4, 0x77, 0x65, 0x01, 0xa3, 0xb7, 0x33, 0x7f, 0x00, 0x6e, 0x06,
   0xb1, 0xeb, 0x16, 0x6c, 0x04, 0x0e, 0x1e, 0x72, 0x8e, 0x0b, 0x6d, 0xbb, 0x63, 0xb6, 0x80, 0x6a,
   0x15, 0x80, 0xe0, 0x1c, 0x5c, 0x02, 0x10, 0x0b, 0xc0, 0x2f, 0x01, 0x88, 0x03, 0xf0, 0x13, 0x96,
   0x05, 0x48, 0x61, 0xa4, 0xde, 0x4c, 0xe5, 0x80, 0xec, 0xb2, 0x61, 0x09, 0x20, 0x3b, 0x2c, 0x9a,
   0x80, 0x1d, 0x62, 0x69, 0x34, 0x97, 0x83, 0x03, 0x10, 0x5a, 0x1b, 0x64, 0x23, 0x15, 0xb7, 0xc4,
   0xac, 0xc1, 0x18, 0xac, 0x83, 0xe2, 0x10, 0x0e, 0x80, 0x74, 0x42, 0x01, 0x81, 0x0b, 0x14, 0x18,
   0x51, 0x43, 0x46, 0x06, 0x62, 0xcb, 0xc4, 0xcc, 0x57, 0x0d, 0x03, 0x05, 0x74, 0x12, 0xf8, 0xce,
   0x35, 0xff, 0x4f, 0xeb, 0xfc, 0xf4, 0xad, 0x7d, 0xaa, 0x61, 0x10, 0x80, 0x45, 0x56, 0x0e, 0x6e,
   0x48, 0xfa, 0x00, 0xdf, 0xb0, 0x0b, 0xcf, 0xe7, 0x6f, 0x01, 0x00, 0x01, 0xb9, 0xac, 0xb1, 0x8f,
   0xa2, 0x20, 0xf0, 0x38, 0x25, 0x96, 0xea, 0x66, 0xec, 0xef, 0x03, 0xa7, 0xf8, 0xb8, 0x8a, 0x2c,
   0x9c, 0x41, 0xcb, 0x38, 0x2e, 0xa6, 0x00, 0x72, 0x21, 0x88, 0x82, 0xc0, 0x7b, 0x00, 0x6c, 0x4f,
   0x1c, 0x1c, 0xca, 0x6d, 0xbf, 0x80, 0x07, 0x40, 0x2e, 0x16, 0xeb, 0x88, 0x87, 0x11, 0x03, 0xdc,
   0xe5, 0x0f, 0x35, 0xff, 0xd0, 0x07, 0x27, 0x13, 0x9c, 0x8e, 0x77, 0x76, 0x83, 0xce, 0x06, 0x4f,
   0xfc, 0xbc, 0xb7, 0x6d, 0xea, 0x60, 0x00, 0xe0, 0x7f, 0x7f, 0xf3, 0x9a, 0xad, 0xf9, 0x23, 0x78,
   0x1a, 0x7f, 0xc0, 0xd1, 0xb0, 0x32, 0xff, 0xe5, 0xb6, 0xe2, 0x0f, 0xcd, 0xbf, 0x80, 0x5c, 0x02,
   0xf5, 0x01, 0xc8, 0x0d, 0x80, 0x7a, 0xa5, 0x0a, 0x63, 0x1b, 0x78, 0x00, 0x72, 0x01, 0xe2, 0xd4,
   0x33, 0x40, 0x00, 0x00, 0x01, 0x02, 0x22, 0x88, 0x00, 0x0f, 0xfc, 0x00, 0x3f, 0xf0, 0x00, 0xfe,
   0x03, 0x92, 0x38, 0x00, 0x00, 0x01, 0x03, 0x22, 0x89, 0x03, 0x28, 0x09, 0xd0, 0x00, 0xe4, 0x8f,
   0xa0, 0x63, 0x01, 0x80, 0x80, 0x51, 0xc3, 0xcf, 0x23, 0x3b, 0x31, 0x95, 0x1c, 0x12, 0x03, 0x30,
   0xb3, 0xe0, 0x63, 0x01, 0x81, 0xac, 0x04, 0xca, 0x8e, 0x80, 0xb4, 0x3c, 0x8f, 0xa0, 0x01, 0xdc,
   0x06, 0x89, 0xed, 0xb9, 0x3a, 0xa3, 0x80, 0x03, 0xf0, 0xfe, 0x7f, 0x80, 0xdc, 0x45, 0x58, 0xa3,
   0x07, 0x70, 0x34, 0xcc, 0xa1, 0xf0, 0x00, 0x00, 0x01, 0x00, 0x00, 0x5f, 0xff, 0xf8, 0x88, 0x00,
   0x00, 0x01, 0x01, 0x22, 0xf1, 0xc4, 0xff, 0xdc, 0x08, 0xc0, 0x20, 0x00, 0xb8, 0x02, 0xe0, 0x18,
   0x00, 0x3e, 0x01, 0x31, 0x44, 0x22, 0x10, 0x61, 0x33, 0x13, 0x70, 0x60, 0x0e, 0x8a, 0x21, 0x81,
   0x52, 0x80, 0x60, 0x51, 0x09, 0x20, 0x3b, 0xe4, 0x20, 0xc1, 0x9c, 0x34, 0xbe, 0x52, 0x7a, 0x7f,
   0x49, 0x7d, 0x3d, 0x92, 0x4b, 0x67, 0x71, 0xae, 0xa8, 0x86, 0x03, 0xb0, 0x1d, 0x90, 0xc0, 0x62,
   0x43, 0xe1, 0xa5, 0xa5, 0x23, 0x06, 0x86, 0xf2, 0x8a, 0xe1, 0xbc, 0xbc, 0x18, 0x4b, 0x4b, 0x8c,
   0xcf, 0xb6, 0xdb, 0x6d, 0xb2, 0x98, 0x43, 0x57, 0x9c, 0x0f, 0xff, 0xf0, 0x3f, 0xff, 0xd7, 0x8f,
   0x80, 0xca, 0x00, 0x1e, 0x40, 0x76, 0xbd, 0x60, 0xe7, 0xff, 0x00, 0x00, 0x00, 0x01, 0x02, 0x22,
   0xb4, 0xb0, 0x00, 0x00, 0x01, 0x03, 0x22, 0xb7, 0x7e, 0xf0, 0x00, 0x00, 0x01, 0x00, 0x00, 0x9f,
   0xff, 0xf8, 0x88, 0x00, 0x00, 0x01, 0x01, 0x22, 0xf1, 0xc4, 0xff, 0xdc, 0x08, 0xc0, 0x20, 0x00,
   0xb8, 0x02, 0xe0, 0x18, 0x00, 0x3e, 0x01, 0x31, 0x44, 0x22, 0x10, 0x61, 0x33, 0x13, 0x70, 0x60,
   0x0e, 0x8a, 0x21, 0x81, 0x52, 0x80, 0x60, 0x51, 0x09, 0x20, 0x3b, 0xe4, 0x20, 0xc1, 0x9c, 0x34,
   0xbe, 0x52, 0x7a, 0x7f, 0x49, 0x7d, 0x3d, 0x92, 0x4b, 0x67, 0x71, 0xae, 0xa8, 0x86, 0x03, 0xb0,
   0x1d, 0x90, 0xc0, 0x62, 0x43, 0xe1, 0xa5, 0xa5, 0x23, 0x06, 0x86, 0xf2, 0x8a, 0xe1, 0xbc, 0xbc,
   0x18, 0x4b, 0x4b, 0x8c, 0xcf, 0xb6, 0xdb, 0x6d, 0xb2, 0x98, 0x43, 0x57, 0x9c, 0x0f, 0xff, 0xf0,
   0x3f, 0xff, 0xd7, 0x8f, 0x80, 0xca, 0x00, 0x1e, 0x40, 0x76, 0xbd, 0x60, 0xe7, 0xff, 0x00, 0x00,
   0x00, 0x01, 0x02, 0x22, 0xb4, 0xb0, 0x00, 0x00, 0x01, 0x03, 0x22, 0xb7, 0x7e, 0xf0, 0x00, 0x00,
   0x01, 0x00, 0x01, 0x97, 0xff, 0xf8, 0x80, 0x00, 0x00, 0x01, 0x01, 0x22, 0x8f, 0x03, 0x58, 0x0d,
   0x92, 0xd3, 0xf3, 0x74, 0x33, 0x1a, 0x30, 0xa1, 0x07, 0xa0, 0x27, 0xb8, 0x1b, 0x5a, 0xa5, 0x32,
   0xdd, 0x62, 0x79, 0x15, 0x4a, 0x01, 0xfe, 0xa9, 0xc0, 0xff, 0xff, 0x03, 0xff, 0xfd, 0x47, 0xc0,
   0x65, 0x00, 0x0f, 0x20, 0x3b, 0x55, 0x83, 0x9f, 0xfc, 0x00, 0x00, 0x01, 0x02, 0x22, 0x74, 0x70,
   0x00, 0x00, 0x01, 0x03, 0x22, 0x76, 0xac, 0x1d, 0x3f, 0xe9, 0xc0, 0x00, 0x00, 0x01, 0x00, 0x01,
   0x1f, 0xff, 0xf8, 0x88, 0x00, 0x00, 0x01, 0x01, 0x22, 0xf1, 0xd3, 0xa8, 0x95, 0xb7, 0x71, 0xae,
   0xe6, 0x39, 0x62, 0x4e, 0xe1, 0x19, 0x80, 0xd2, 0xa5, 0xba, 0x98, 0x9d, 0x88, 0x8b, 0x01, 0x6d,
   0x7e, 0x80, 0x6f, 0x37, 0xac, 0x03, 0x78, 0x00, 0x00, 0x01, 0x02, 0x22, 0xb4, 0xb0, 0x00, 0x00,
   0x01, 0x03, 0x22, 0xb4, 0xb0, 0x00, 0x00, 0x01, 0x00, 0x01, 0x5f, 0xff, 0xf8, 0x88, 0x00, 0x00,
   0x01, 0x01, 0x22, 0xf1, 0xd3, 0xa8, 0x95, 0xb7, 0x71, 0xae, 0xe6, 0x39, 0x62, 0x4e, 0xe1, 0x19,
   0x80, 0xd2, 0xa5, 0xba, 0x98, 0x9d, 0x88, 0x8b, 0x01, 0x6d, 0x7e, 0x80, 0x6f, 0x37, 0xac, 0x03,
   0x78, 0x00, 0x00, 0x01, 0x02, 0x22, 0xb4, 0xb0, 0x00, 0x00, 0x01, 0x03, 0x22, 0xb4, 0xb0, 0x00,
   0x00, 0x01, 0x00, 0x01, 0xd7, 0xff, 0xf8, 0x80, 0x00, 0x00, 0x01, 0x01, 0x22, 0x9a, 0x4b, 0x67,
   0x40, 0xce, 0x10, 0x10, 0x61, 0xfc, 0x94, 0xb3, 0xc0, 0x7a, 0x12, 0x46, 0x54, 0x30, 0x59, 0xae,
   0x47, 0x20, 0x2a, 0xba, 0x01, 0xbc, 0xd5, 0x80, 0x6f, 0x00, 0x00, 0x00, 0x01, 0x02, 0x22, 0x74,
   0x70, 0x00, 0x00, 0x01, 0x03, 0x22, 0x74, 0x70
};

/* FNV-1a over the visible part of a luma plane. */
static uint32_t luma_hash(const uint8_t *y, unsigned pitch, unsigned w, unsigned h)
{
   uint32_t hash = 2166136261u;
   unsigned r, c;

   for(r = 0; r < h; r++)
      for(c = 0; c < w; c++)
         hash = (hash ^ y[(size_t)r * pitch + c]) * 16777619u;

   return hash;
}

/* ---- harness state ----------------------------------------------- */

static uint16_t Out[4];
static uint16_t Hirq;

static bool Cmd(uint8_t op, uint16_t c1, uint16_t c2, uint16_t c3, uint16_t c4)
{
   uint16_t cd[4];

   cd[0] = c1; cd[1] = c2; cd[2] = c3; cd[3] = c4;

   memset(Out, 0, sizeof(Out));
   Hirq = 0;

   return MPEG_Command(op, cd, 0x01 /* STATUS_PAUSE */, Out, &Hirq);
}

/* Play sectors [first, last) of a Program Stream on an audio-only
   connection that ends on the EOR bit, set on sector last - 1 when eor
   is set, appending the card's audio to out.  Returns the sample pairs
   appended. */
static uint64_t PlayAudio(const uint8_t *file, size_t first, size_t last,
                          bool eor, int16_t *out)
{
   uint64_t n = 0;
   size_t i;
   unsigned k;

   Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
   Cmd(MPEG_CMD_SET_CONNECTION, 0x0001, 0x0001, 0x0000, 0x00FF);
   Cmd(MPEG_CMD_PLAY, 0x0001, 0x01FF, 0, 0x00FF);

   for(i = first; i < last; i++)
   {
      uint32_t got;

      MPEG_FeedSector(file + i * 2324, 2324, (eor && i + 1 == last) ? 0x01 : 0x00, 0x01);
      MPEG_RunFrame();
      while((got = MPEG_ReadAudio(out + n * 2, 4096)) > 0)
         n += got;
   }

   for(k = 0; k < (eor ? 400U : 0U); k++)
   {
      uint32_t got;

      MPEG_RunFrame();
      while((got = MPEG_ReadAudio(out + n * 2, 4096)) > 0)
         n += got;
   }

   return n;
}

int main(void)
{
   printf("MPEG card command surface\n");

   /* --- 1. No card: every opcode in range answers 0xFF/invalid ----- */
   printf("[no card]\n");
   expect_true("GET_STATUS claimed",      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0));
   expect_eq  ("  CR1",  Out[0], 0xFF00);
   expect_eq  ("  CR2",  Out[1], 0xFFFF);
   expect_eq  ("  HIRQ", Hirq,   MPEG_HIRQ_MPCM);
   expect_true("non-MPEG opcode not claimed", !Cmd(0x02, 0, 0, 0, 0));
   expect_eq  ("auth reports 0 with no card", MPEG_GetAuth(), 0);

   /* --- 2. Card present, no firmware ------------------------------ */
   printf("[card present, no firmware ROM]\n");
   expect_true("MPEG_Init", MPEG_Init(NULL));
   expect_true("IsPresent", MPEG_IsPresent());

   MPEG_Auth();
   expect_eq("auth refused without ROM", MPEG_GetAuth(), 0);

   /* INIT reports 0xFF00 while unauthenticated. */
   Cmd(MPEG_CMD_INIT, 0, 0, 0, 0);
   expect_eq("INIT CR1 unauthenticated", Out[0], 0xFF00);
   expect_eq("INIT HIRQ (hard)", Hirq, MPEG_HIRQ_MPED | MPEG_HIRQ_MPST);

   Cmd(MPEG_CMD_INIT, 0, 1, 0, 0);
   expect_eq("INIT HIRQ (soft, CR2 bit0)", Hirq,
             MPEG_HIRQ_MPED | MPEG_HIRQ_MPST | MPEG_HIRQ_MPCM);

   /* --- 3. Status report layout ----------------------------------- */
   printf("[status report]\n");
   Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
   /* Low byte is the MPEG operation status: video stopped, decode
      stopped, audio stopped.  SBL CDC_MPASTV_STOP | CDC_MPASTD_STOP |
      CDC_MPASTA_STOP. */
   expect_eq("CR1 = status<<8 | action", Out[0],
             0x0100 | MPEG_ASTV_STOP | MPEG_ASTD_STOP | MPEG_ASTA_STOP);
   expect_eq("HIRQ", Hirq, MPEG_HIRQ_MPCM);

   /* --- 4. Interrupt mask round trip + read-to-clear --------------- */
   printf("[interrupt]\n");
   Cmd(MPEG_CMD_SET_INT_MASK, 0x00AB, 0xCDEF, 0, 0);
   expect_eq("SET_INT_MASK CR1 report", Out[0],
             0x0100 | MPEG_ASTV_STOP | MPEG_ASTD_STOP | MPEG_ASTA_STOP);

   Cmd(MPEG_CMD_GET_INTERRUPT, 0, 0, 0, 0);
   expect_eq("GET_INTERRUPT CR1 (no flags)", Out[0], 0x0100);
   expect_eq("GET_INTERRUPT CR2 (no flags)", Out[1], 0x0000);

   /* --- 5. Connection round trip, both banks ---------------------- */
   printf("[connection]\n");
   Cmd(MPEG_CMD_SET_CONNECTION, 0x0011, 0x2233, 0x0044, 0x5566);
   Cmd(MPEG_CMD_GET_CONNECTION, 0, 0, 0x0000, 0);
   expect_eq("cur CR1 audcon",          Out[0], 0x0111);
   expect_eq("cur CR2 audlay|audbufnum", Out[1], 0x2233);
   expect_eq("cur CR3 vidcon",          Out[2], 0x0044);
   expect_eq("cur CR4 vidlay|vidbufnum", Out[3], 0x5566);

   /* Bank select lives in CR3's high byte; writing "next" must not
      disturb "current". */
   Cmd(MPEG_CMD_SET_CONNECTION, 0x0077, 0x8899, 0x012A, 0xBBCC);
   Cmd(MPEG_CMD_GET_CONNECTION, 0, 0, 0x0100, 0);
   expect_eq("next CR1", Out[0], 0x0177);
   expect_eq("next CR2", Out[1], 0x8899);
   expect_eq("next CR3", Out[2], 0x002A);
   expect_eq("next CR4", Out[3], 0xBBCC);

   Cmd(MPEG_CMD_GET_CONNECTION, 0, 0, 0x0000, 0);
   expect_eq("current bank undisturbed", Out[1], 0x2233);

   /* Bit 7 of a part's mode leaves that part alone. */
   Cmd(MPEG_CMD_SET_CONNECTION, 0x0080, 0x1234, 0x0180, 0x5678);
   Cmd(MPEG_CMD_GET_CONNECTION, 0, 0, 0x0100, 0);
   expect_eq("no change keeps the next audio", Out[1], 0x8899);
   expect_eq("no change keeps the next video", Out[3], 0xBBCC);

   /* A part left alone is not started, whatever its connection held
      when it stopped. */
   Cmd(MPEG_CMD_INIT, 0, 0, 0, 0);
   Cmd(MPEG_CMD_SET_CONNECTION, 0x0080, 0x0000, 0x0000, 0x0007);
   Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
   expect_eq("audio left alone stays stopped", Out[0] & 0x70, MPEG_ASTA_STOP);
   expect_eq("video connected is prepared",    Out[0] & 0x07, MPEG_ASTV_PRE1);

   /* Cutting the connection during preparation stops the part. */
   Cmd(MPEG_CMD_SET_CONNECTION, 0x0080, 0x0000, 0x0000, 0x00FF);
   Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
   expect_eq("a cut in preparation stops the video", Out[0] & 0x07, MPEG_ASTV_STOP);

   /* INIT stops both parts with no connection, current or next. */
   Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0x0001, 0x0000, 0x0002);
   Cmd(MPEG_CMD_INIT, 0, 0, 0, 0);
   Cmd(MPEG_CMD_GET_CONNECTION, 0, 0, 0x0000, 0);
   expect_eq("INIT drops the current audio partition", Out[1] & 0xFF, MPEG_NUL_SEL);
   expect_eq("INIT drops the current video partition", Out[3] & 0xFF, MPEG_NUL_SEL);
   Cmd(MPEG_CMD_GET_CONNECTION, 0, 0, 0x0100, 0);
   expect_eq("INIT drops the next audio partition", Out[1] & 0xFF, MPEG_NUL_SEL);
   expect_eq("INIT drops the next video partition", Out[3] & 0xFF, MPEG_NUL_SEL);

   /* --- 6. Stream round trip -------------------------------------- */
   printf("[stream]\n");
   Cmd(MPEG_CMD_SET_STREAM, 0x000E, 0x0102, 0x00E0, 0x0304);
   Cmd(MPEG_CMD_GET_STREAM, 0, 0, 0x0000, 0);
   expect_eq("cur CR1 audstm", Out[0], 0x010E);
   expect_eq("cur CR2",        Out[1], 0x0102);
   expect_eq("cur CR3 vidstm", Out[2], 0x00E0);
   expect_eq("cur CR4",        Out[3], 0x0304);

   /* --- 7. Display state ------------------------------------------ */
   printf("[display]\n");
   {
      const MPEG_DisplayState *d;

      /* CDC_MpDisp(dspsw, fbn): switch in CR2's high byte, frame buffer
         number in the low byte.  A write to CR1 must do nothing -- that
         was the old misreading, and it kept the display permanently
         off. */
      Cmd(MPEG_CMD_DISPLAY, 0x0001, 0x0000, 0, 0);
      d = MPEG_GetDisplayState();
      expect_true("CR1 does not enable display", !d->enabled);

      Cmd(MPEG_CMD_DISPLAY, 0x0000, 0x0102, 0, 0);
      expect_true("CR2 high byte enables display", d->enabled);
      expect_eq  ("frame buffer number", d->fbn, 0x02);

      Cmd(MPEG_CMD_DISPLAY, 0x0000, 0x0000, 0, 0);
      expect_true("display disabled", !d->enabled);

      /* One opcode, five sub-functions selected by CR1's low byte;
         x in CR3, y in CR4. */
      Cmd(MPEG_CMD_SET_WINDOW, MPEG_WIN_FPOS, 0x0001, 0x0011, 0x0022);
      expect_eq("FPOS src_x", d->src_x, 0x11);
      expect_eq("FPOS src_y", d->src_y, 0x22);

      Cmd(MPEG_CMD_SET_WINDOW, MPEG_WIN_DPOS, 0x0001, 0x0033, 0x0044);
      expect_eq("DPOS x", d->x, 0x33);
      expect_eq("DPOS y", d->y, 0x44);

      Cmd(MPEG_CMD_SET_WINDOW, MPEG_WIN_DSIZ, 0x0001, 0x0140, 0x00F0);
      expect_eq("DSIZ w", d->w, 0x140);
      expect_eq("DSIZ h", d->h, 0x0F0);

      Cmd(MPEG_CMD_SET_WINDOW, MPEG_WIN_DOFS, 0x0001, 0x0055, 0x0066);
      expect_eq("DOFS x", d->ofs_x, 0x55);
      expect_eq("DOFS y", d->ofs_y, 0x66);

      Cmd(MPEG_CMD_SET_WINDOW, MPEG_WIN_FRAT, 0x0001, 0x0077, 0x0088);
      expect_eq("FRAT x", d->rat_x, 0x77);
      expect_eq("FRAT y", d->rat_y, 0x88);

      /* Change flag OFF registers without applying; ON applies every
         registered value. */
      Cmd(MPEG_CMD_SET_WINDOW, MPEG_WIN_DPOS, 0x0000, 0x0010, 0x0020);
      expect_eq("DPOS registered, not applied", d->x, 0x33);
      Cmd(MPEG_CMD_SET_WINDOW, MPEG_WIN_FPOS, 0x0001, 0xFFFF, 0xFFFF);
      expect_eq("ON applies the registered DPOS", d->x, 0x10);
      expect_eq("NOCHG keeps FPOS x", d->src_x, 0x11);
      Cmd(MPEG_CMD_SET_WINDOW, MPEG_WIN_DPOS, 0x0001, 0x0033, 0x0044);

      /* Each sub-function must touch only its own pair. */
      expect_eq("FPOS untouched by later writes", d->src_x, 0x11);
      expect_eq("DPOS untouched by later writes", d->x,     0x33);

      Cmd(MPEG_CMD_SET_BORDERCOL, 0, 0x7C1F, 0, 0);
      expect_eq("border color", d->border_color, 0x7C1F);

      /* CDC_MpSetFade(gain_y, gain_c): signed, -8 to 7. */
      Cmd(MPEG_CMD_SET_FADE, 0, 0xF807, 0, 0);
      expect_eq("fade luma",   (unsigned long)(d->fade + 8),   0);
      expect_eq("fade chroma", (unsigned long)(d->fade_c + 8), 15);
      expect_eq("fade accepted", Out[0] >> 8, 0x01);

      Cmd(MPEG_CMD_SET_FADE, 0, 0x0800, 0, 0);
      expect_eq("fade out of range rejected", Out[0] >> 8, 0xFF);
      expect_eq("rejected fade leaves luma",  (unsigned long)(d->fade + 8), 0);

      Cmd(MPEG_CMD_SET_FADE, 0, 0x0000, 0, 0);
      expect_eq("fade back to unity", (unsigned long)(d->fade + 8), 8);
   }

   /* --- 8. SET_MODE 0xFF-means-keep semantics --------------------- */
   printf("[mode]\n");
   Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
   {
      const uint16_t before = Out[0];

      Cmd(MPEG_CMD_SET_MODE, 0x0003, 0x0102, 0x0400, 0);
      Cmd(MPEG_CMD_SET_MODE, 0x00FF, 0xFFFF, 0xFF00, 0);
      /* No getter is exposed; the check is that the command is claimed
         and reports normally rather than clobbering to 0xFF and
         wedging. */
      expect_eq("SET_MODE report", Out[0], before);
   }

   /* --- 9. Unimplemented in-range opcodes are benign no-ops ------- */
   printf("[unimplemented opcodes]\n");
   {
      unsigned op;
      for(op = 0x90; op <= 0xAF; op++)
      {
         expect_true("claimed", Cmd((uint8_t)op, 0, 0, 0, 0));
         if(op != MPEG_CMD_INIT)
            expect_true("reports non-rejected status", (Out[0] >> 8) != 0xFF);
      }
   }

   /* --- 10. Reset clears volatile state --------------------------- */
   printf("[reset]\n");
   MPEG_Reset(false);
   Cmd(MPEG_CMD_GET_CONNECTION, 0, 0, 0, 0);
   expect_eq("audbufnum back to 0xFF", Out[1] & 0xFF, 0xFF);
   expect_true("display off after reset", !MPEG_GetDisplayState()->enabled);

   /* --- 11. Program Stream demux --------------------------------- */
   printf("[program stream demux]\n");
   {
      static uint8_t ps[8192];
      static uint8_t sec[2324];
      size_t len;
      unsigned i;
      uint32_t vfill, afill;

      /* Default stream selection is 0x00, which after the SET_STREAM
         above is no longer "match anything" -- reset to a known state
         and select "don't care" on both. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);

      len = build_ps(ps, sizeof(ps));

      /* Feed it a sector at a time, the way the CD block would. */
      for(i = 0; i < len; i += 2324)
      {
         size_t chunk = len - i;
         if(chunk > 2324)
            chunk = 2324;
         MPEG_FeedSector(ps + i, (uint32_t)chunk, 0x00, 0xFF);
      }

      vfill = MPEG_GetESFill(true);
      afill = MPEG_GetESFill(false);

      expect_eq  ("video ES demuxed", vfill, PS_VIDEO_BYTES);
      expect_eq  ("audio ES demuxed", afill, PS_AUDIO_BYTES);
      expect_true("padding not buffered", vfill + afill == PS_VIDEO_BYTES + PS_AUDIO_BYTES);
      expect_eq  ("video PTS recovered", (unsigned long)MPEG_GetPTS(true),  PS_VIDEO_PTS);
      expect_eq  ("audio PTS recovered", (unsigned long)MPEG_GetPTS(false), PS_AUDIO_PTS);

      /* The same stream in pieces that cut its packets anywhere, each
         from a buffer that is overwritten once it has been fed: the
         card takes everything it wants of a sector before it returns. */
      {
         static const unsigned piece[] = { 1, 3, 17, 255, 1000 };
         unsigned k;

         for(k = 0; k < sizeof(piece) / sizeof(piece[0]); k++)
         {
            MPEG_Reset(true);
            Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);

            for(i = 0; i < len; i += piece[k])
            {
               size_t chunk = len - i;
               if(chunk > piece[k])
                  chunk = piece[k];
               memcpy(sec, ps + i, chunk);
               MPEG_FeedSector(sec, (uint32_t)chunk, 0x00, 0xFF);
               memset(sec, 0xFF, sizeof(sec));
            }

            expect_eq("in pieces: video ES demuxed", MPEG_GetESFill(true),  PS_VIDEO_BYTES);
            expect_eq("in pieces: audio ES demuxed", MPEG_GetESFill(false), PS_AUDIO_BYTES);
            expect_eq("in pieces: video PTS recovered",
                      (unsigned long)MPEG_GetPTS(true),  PS_VIDEO_PTS);
            expect_eq("in pieces: audio PTS recovered",
                      (unsigned long)MPEG_GetPTS(false), PS_AUDIO_PTS);
         }
      }

      /* Substream selection must actually filter: ask for video
         stream 3 when the fixture carries stream 0. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xE300);

      for(i = 0; i < len; i += 2324)
      {
         size_t chunk = len - i;
         if(chunk > 2324)
            chunk = 2324;
         MPEG_FeedSector(ps + i, (uint32_t)chunk, 0x00, 0xFF);
      }

      expect_eq("unselected video stream dropped", MPEG_GetESFill(true), 0);
      expect_eq("audio still selected",            MPEG_GetESFill(false), PS_AUDIO_BYTES);

      /* Bare substream index form of the same selector. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0x0000);

      for(i = 0; i < len; i += 2324)
      {
         size_t chunk = len - i;
         if(chunk > 2324)
            chunk = 2324;
         MPEG_FeedSector(ps + i, (uint32_t)chunk, 0x00, 0xFF);
      }

      expect_eq("bare index selects stream 0", MPEG_GetESFill(true), PS_VIDEO_BYTES);

      /* Mid-stream entry: start the feed inside a packet.  The parser
         must resynchronise rather than deadlock or mis-slice. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      MPEG_FeedSector(ps + 37, (uint32_t)(len - 37), 0x00, 0xFF);
      expect_true("resynced mid-stream", MPEG_GetESFill(true) > 0);

      /* Garbage must not fault and must not be mistaken for a stream. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      memset(sec, 0xA5, sizeof(sec));
      for(i = 0; i < 64; i++)
         MPEG_FeedSector(sec, sizeof(sec), 0x00, 0xFF);
      expect_eq("garbage yields no video ES", MPEG_GetESFill(true), 0);
      expect_eq("garbage yields no audio ES", MPEG_GetESFill(false), 0);

      /* Overrun: feed the fixture until the ES FIFOs are saturated.
         Writes must clamp, never wrap past the end. */
      for(i = 0; i < 400; i++)
         MPEG_FeedSector(ps, (uint32_t)(len > 2324 ? 2324 : len), 0x00, 0xFF);

      MPEG_FeedSector(NULL, 0, 0x00, 0xFF);
      MPEG_FeedSector(sec, 0, 0x00, 0xFF);

      expect_true("no frame yet", MPEG_RunFrame() == false);
      expect_true("no frame buffer yet", MPEG_GetFrame(NULL, NULL) == NULL);
   }

   /* --- 12. End-to-end decode against a real VCD stream ----------- */
   printf("[end-to-end decode]\n");
   {
      const char *path = getenv("MPEG_TEST_STREAM");
      FILE *fp = path ? fopen(path, "rb") : NULL;

      if(!fp)
         printf("  skipped (set MPEG_TEST_STREAM to a VCD .mpg)\n");
      else
      {
         static uint8_t sec[2324];
         uint32_t w = 0, h = 0;
         uint32_t rate = 0, ch = 0;
         unsigned frames = 0;
         unsigned audio_frames = 0;
         size_t got;
         const int64_t sector_period = ((int64_t)(11289600 / 75)) << 32;
         uint16_t last_vc = 0;

         MPEG_Reset(true);
         Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);

         /* Feed at the real single-speed Video CD cadence -- 75
            sectors per second -- and clock the card between sectors,
            exactly as the CD block does. A tight feed loop would hide
            any imbalance between how fast the demuxer fills the ES
            FIFOs and how fast the decoders drain them. */
         while((got = fread(sec, 1, sizeof(sec), fp)) > 0)
         {
            int16_t pcm[4096 * 2];
            uint32_t n;

            MPEG_FeedSector(sec, (uint32_t)got, 0x00, 0xFF);
            MPEG_Update(sector_period);

            while((n = MPEG_ReadAudio(pcm, 4096)) > 0)
               audio_frames += n;

            /* VCounter advances once per decode period, so it is what
               says a new picture was due; MPEG_GetFrame() then says
               whether one actually came out. */
            Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);

            if(Out[1] != last_vc)
            {
               last_vc = Out[1];

               if(MPEG_GetFrame(&w, &h))
                  frames++;
            }
         }

         fclose(fp);

         MPEG_GetAudioFormat(&rate, &ch);

         expect_eq  ("no video ES dropped", MPEG_GetESDropped(true),  0);
         expect_eq  ("no audio ES dropped", MPEG_GetESDropped(false), 0);
         expect_true("decoded at least one picture", frames > 0);
         expect_eq  ("picture width",  w, 352);
         expect_eq  ("picture height", h, 240);
         expect_true("decoded audio",  audio_frames > 0);
         expect_eq  ("audio rate",     rate, 44100);
         expect_eq  ("audio channels", ch, 2);

         printf("  %u pictures, %u audio frames, %ux%u @ %u Hz x%u\n",
                frames, audio_frames, w, h, rate, ch);

         /* The display window must have followed the decoded picture,
            since SET_WINDOW never supplied a size.  VDP2 compositing
            reads these, so a stale 352x240 default would letterboxed
            PAL content for no reason. */
         {
            const MPEG_DisplayState *d = MPEG_GetDisplayState();

            expect_eq("window width follows picture",  d->w, w);
            expect_eq("window height follows picture", d->h, h);
         }

         /* Colour conversion must stay inside RGB555. */
         {
            const uint16_t *fb = MPEG_GetFrame(&w, &h);
            unsigned i, bad = 0;

            if(fb)
            {
               for(i = 0; i < w * h; i++)
                  if(fb[i] & 0x8000)
                     bad++;
            }

            expect_eq("no bits above RGB555", bad, 0);
         }
      }
   }

   /* --- 13. Partition routing gate -------------------------------- */
   printf("[partition routing]\n");
   {
      unsigned p;

      MPEG_Reset(true);

      /* Both bn fields reset to CDC_NUL_SEL, so nothing routes. */
      for(p = 0; p < 0x18; p++)
         expect_true("no routing before SET_CONNECTION", !MPEG_WantsPartition((uint8_t)p));

      /* cmod is a flags field, not a selector: setting it alone must
         not make anything route.  This is what the old filter-number
         reading got wrong. */
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0005, 0x00FF, 0x0007, 0x00FF);
      for(p = 0; p < 0x18; p++)
         expect_true("cmod alone routes nothing", !MPEG_WantsPartition((uint8_t)p));

      /* audio bn = 5, video bn = 7. */
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0x0005, 0x0000, 0x0007);

      expect_true("video partition routes",  MPEG_WantsPartition(7));
      expect_true("audio partition routes",  MPEG_WantsPartition(5));
      expect_true("other partition does not", !MPEG_WantsPartition(6));
      expect_true("out-of-range rejected",   !MPEG_WantsPartition(0x18));
      expect_true("NUL_SEL rejected",        !MPEG_WantsPartition(MPEG_NUL_SEL));

      /* CDC_MPCMOD_DEL controls whether the card consumes the sector. */
      expect_true("not consumed without DEL", !MPEG_ConsumesPartition(7));

      Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0x0005, 0x0004, 0x0007);
      expect_true("consumed with DEL on video", MPEG_ConsumesPartition(7));
      expect_true("audio still not consumed",  !MPEG_ConsumesPartition(5));

      /* The "next" bank must not affect routing. */
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0x0009, 0x0100, 0x000B);
      expect_true("next bank does not route", !MPEG_WantsPartition(0x0B));
      expect_true("current bank still routes", MPEG_WantsPartition(7));

      MPEG_Reset(true);
      expect_true("reset clears routing", !MPEG_WantsPartition(7));
   }

   /* --- 14. Decode clock ------------------------------------------ */
   printf("[decode clock]\n");
   {
      /* CD block clocks are 32.32 fixed point at 11289600 Hz. One NTSC
         frame period is 11289600 * 1001 / 30000 clocks. */
      const int64_t frame_ntsc = ((int64_t)((11289600ULL * 1001) / 30000)) << 32;
      uint16_t vc0, vc1;

      MPEG_Reset(true);

      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      vc0 = Out[1];

      /* Just under a frame: nothing should tick. */
      MPEG_Update(frame_ntsc - 1);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("vcounter idle below one frame", Out[1], vc0);

      /* Cross the boundary. */
      MPEG_Update(2);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("vcounter ticks at one frame", Out[1], (uint16_t)(vc0 + 1));

      /* Three frames in one call, below the catch-up cap. */
      MPEG_Update(frame_ntsc * 3);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      vc1 = Out[1];
      expect_eq("three frames tick three times", vc1, (uint16_t)(vc0 + 4));

      /* A long stall must be capped, not replayed as a burst.  The cap
         is MPEG_CATCHUP_FRAMES (4), plus at most one more for whatever
         was already accumulated. */
      MPEG_Update(frame_ntsc * 1000);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_true("stall capped, not replayed",
                  (uint16_t)(Out[1] - vc1) <= 5);
      expect_true("stall still advances", (uint16_t)(Out[1] - vc1) > 0);

      /* Negative and zero deltas are inert. */
      vc1 = Out[1];
      MPEG_Update(0);
      MPEG_Update(-frame_ntsc);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("non-positive delta inert", Out[1], vc1);
   }

   /* --- 15. SCSP audio pull --------------------------------------- */
   printf("[scsp pull]\n");
   {
      uint16_t smp[2];
      unsigned i;

      MPEG_Reset(true);

      /* Nothing decoded: the card must decline so CD-DA keeps the
         SCSP's external input. */
      smp[0] = 0xDEAD; smp[1] = 0xBEEF;
      expect_true("declines with no audio", !MPEG_GetAudioSample(smp));
      expect_eq  ("output untouched on decline", smp[0], 0xDEAD);

      /* Feed the real stream so the ring fills at 44.1 kHz. */
      if(getenv("MPEG_TEST_STREAM"))
      {
         FILE *fp = fopen(getenv("MPEG_TEST_STREAM"), "rb");

         if(fp)
         {
            static uint8_t sec[2324];
            size_t got;
            unsigned pulled = 0, nonzero = 0;
            uint32_t rate = 0, ch = 0;

            Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);

            /* Enough sectors to get well past the first audio frame. */
            for(i = 0; i < 64 && (got = fread(sec, 1, sizeof(sec), fp)) > 0; i++)
            {
               MPEG_FeedSector(sec, (uint32_t)got, 0x00, 0xFF);
               MPEG_RunFrame();
            }

            fclose(fp);

            MPEG_GetAudioFormat(&rate, &ch);
            expect_eq("stream is 44.1 kHz", rate, 44100);

            /* At 44.1 kHz the pull is 1:1, so a thousand calls must
               all succeed off a ring this full. */
            for(i = 0; i < 1000; i++)
            {
               if(!MPEG_GetAudioSample(smp))
                  break;

               pulled++;

               if(smp[0] || smp[1])
                  nonzero++;
            }

            expect_eq  ("1000 pulls at 44.1 kHz", pulled, 1000);
            expect_true("audio is not silence",   nonzero > 0);

            /* Drain to underrun: the card must keep answering (holding
               the last sample) rather than declining mid-stream, which
               would hand the SCSP back to a stopped CD-DA path. */
            for(i = 0; i < 200000; i++)
               if(!MPEG_GetAudioSample(smp))
                  break;

            expect_true("holds through underrun", MPEG_GetAudioSample(smp));
         }
      }

      MPEG_Reset(true);
      expect_true("reset returns input to CD-DA", !MPEG_GetAudioSample(smp));
   }

   /* --- 14b. Layer selection -------------------------------------- */
   printf("[layer selection]\n");
   {
      static uint8_t ps[8192];
      static uint8_t raw[1024];
      size_t len;
      unsigned i;

      len = build_ps(ps, sizeof(ps));

      /* System layer (lay 0): the card demultiplexes, so a Program
         Stream yields both elementary streams. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0x0005, 0x0000, 0x0007);

      for(i = 0; i < len; i += 2324)
      {
         size_t chunk = len - i;
         if(chunk > 2324)
            chunk = 2324;
         MPEG_FeedSector(ps + i, (uint32_t)chunk, 0x00, 0xFF);
      }

      expect_eq("system layer demuxes video", MPEG_GetESFill(true),  PS_VIDEO_BYTES);
      expect_eq("system layer demuxes audio", MPEG_GetESFill(false), PS_AUDIO_BYTES);

      /* Video layer (lay 1): the payload is already an elementary
         stream, so it must bypass the demuxer and arrive verbatim.
         Feeding raw bytes through a Program Stream parser would find no
         pack headers and discard every one of them. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0xFF00 | MPEG_NUL_SEL,
                                   0x0000, 0x0100 | 0x0007);

      memset(raw, 0x5A, sizeof(raw));
      MPEG_FeedSector(raw, sizeof(raw), 0x00, 0xFF);

      expect_eq("video layer bypasses demux", MPEG_GetESFill(true), sizeof(raw));
      expect_eq("nothing leaked to audio",    MPEG_GetESFill(false), 0);

      /* The picture-search bits in lay must not change the layer. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0xFF00 | MPEG_NUL_SEL,
                                   0x0000, (MPEG_SRCH_VIDEO << 8) | 0x0007);

      for(i = 0; i < len; i += 2324)
      {
         size_t chunk = len - i;
         if(chunk > 2324)
            chunk = 2324;
         MPEG_FeedSector(ps + i, (uint32_t)chunk, 0x00, 0xFF);
      }

      expect_eq("search bits do not select ES layer",
                MPEG_GetESFill(true), PS_VIDEO_BYTES);
   }

   /* --- 15b. Picture size query ----------------------------------- */
   printf("[picture size]\n");
   {
      /* CDC_MpGetPictSiz: horizontal in CR3, vertical in CR4. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_GET_PICT_SIZE, 0, 0, 0, 0);
      expect_eq("no picture yet: width",  Out[2], 0);
      expect_eq("no picture yet: height", Out[3], 0);

      if(getenv("MPEG_TEST_STREAM"))
      {
         FILE *fp = fopen(getenv("MPEG_TEST_STREAM"), "rb");

         if(fp)
         {
            static uint8_t sec[2324];
            size_t got;
            unsigned i;

            Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);

            for(i = 0; i < 64 && (got = fread(sec, 1, sizeof(sec), fp)) > 0; i++)
            {
               MPEG_FeedSector(sec, (uint32_t)got, 0x00, 0xFF);
               MPEG_RunFrame();
            }

            fclose(fp);

            Cmd(MPEG_CMD_GET_PICT_SIZE, 0, 0, 0, 0);
            expect_eq("picture width",  Out[2], 352);
            expect_eq("picture height", Out[3], 240);
         }
      }
   }

   /* --- 15c. Timestamp queries ------------------------------------ */
   printf("[timestamps]\n");
   {
      static uint8_t ps[8192];
      size_t len;
      unsigned i;

      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);

      /* Nothing decoded: both must answer zero rather than garbage. */
      Cmd(MPEG_CMD_GET_PTS, 0, 0, 0, 0);
      expect_eq("no PTS yet (hi)", Out[2], 0);
      expect_eq("no PTS yet (lo)", Out[3], 0);

      len = build_ps(ps, sizeof(ps));

      for(i = 0; i < len; i += 2324)
      {
         size_t chunk = len - i;
         if(chunk > 2324)
            chunk = 2324;
         MPEG_FeedSector(ps + i, (uint32_t)chunk, 0x00, 0xFF);
      }

      /* CDC_MpGetPts returns the audio PTS as one 32-bit value across
         CR3:CR4. */
      Cmd(MPEG_CMD_GET_PTS, 0, 0, 0, 0);
      expect_eq("audio PTS high half", Out[2], (uint16_t)(PS_AUDIO_PTS >> 16));
      expect_eq("audio PTS low half",  Out[3], (uint16_t)PS_AUDIO_PTS);

      /* Timecode is derived from the video PTS: 0x12345 / 90000 is 0
         seconds, so h:m:s must all be zero and only the picture index
         can be non-zero. */
      Cmd(MPEG_CMD_GET_TIMECODE, 0, 0, 0, 0);
      expect_eq("bank",        Out[0] & 0xFF, 0);
      expect_eq("hour",        Out[2] >> 8,   0);
      expect_eq("minute",      Out[2] & 0xFF, 0);
      expect_eq("second",      Out[3] >> 8,   0);

      /* A PTS an exact number of seconds in must come back as that
         many seconds with picture 0.  Build a stream whose video PTS
         is 90000 * 3661 -- one hour, one minute, one second. */
      {
         static uint8_t ps2[8192];
         uint8_t *p = ps2;
         const uint64_t pts = (uint64_t)90000 * 3661;

         MPEG_Reset(true);
         Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);

         p = put_startcode(p, 0xBA);
         p = put_ts(p, 0x02, 0);
         *p++ = 0x80; *p++ = 0x00; *p++ = 0x01;
         p = put_packet(p, 0xE0, pts, 64, 0x11);

         MPEG_FeedSector(ps2, (uint32_t)(p - ps2), 0x00, 0xFF);

         Cmd(MPEG_CMD_GET_TIMECODE, 0, 0, 0, 0);
         expect_eq("hour 1",    Out[2] >> 8,   1);
         expect_eq("minute 1",  Out[2] & 0xFF, 1);
         expect_eq("second 1",  Out[3] >> 8,   1);
         expect_eq("picture 0", Out[3] & 0xFF, 0);
      }
   }

   /* --- 15d. Image window ----------------------------------------- */
   printf("[image window]\n");
   {
      MPEG_Reset(true);

      /* Unconfigured: GET_IMAGE reports the whole decoded picture,
         which is zero before anything decodes. */
      Cmd(MPEG_CMD_GET_IMAGE, 0, 0, 0, 0);
      expect_eq("no image yet (hi)", Out[0] & 0xFF, 0);
      expect_eq("no image yet (lo)", Out[1], 0);

      /* SET_IMAGE: selector in CR1's low byte, frame buffer in CR2's
         low byte, x in CR3 and y in CR4. */
      Cmd(MPEG_CMD_SET_IMAGE, MPEG_IMG_SIZ, 0x0000, 352, 240);
      Cmd(MPEG_CMD_GET_IMAGE, 0, 0, 0, 0);

      /* 352*240 luma plus two 176*120 chroma planes, in longwords. */
      {
         const uint32_t expect_dw = (352u * 240u + 2u * 176u * 120u) / 4u;

         expect_eq("transfer size hi", Out[0] & 0xFF, (expect_dw >> 16) & 0xFF);
         expect_eq("transfer size lo", Out[1], expect_dw & 0xFFFF);
      }

      /* A second frame buffer keeps its own window. */
      Cmd(MPEG_CMD_SET_IMAGE, MPEG_IMG_SIZ, 0x0001, 176, 120);
      Cmd(MPEG_CMD_GET_IMAGE, 0, 0, 0, 0);
      {
         const uint32_t expect_dw = (176u * 120u + 2u * 88u * 60u) / 4u;

         expect_eq("second buffer size", Out[1], expect_dw & 0xFFFF);
      }

      /* Selecting the first again must report its own size back, not
         the one just written. */
      Cmd(MPEG_CMD_SET_IMAGE, MPEG_IMG_POS, 0x0000, 16, 32);
      Cmd(MPEG_CMD_GET_IMAGE, 0, 0, 0, 0);
      {
         const uint32_t expect_dw = (352u * 240u + 2u * 176u * 120u) / 4u;

         expect_eq("first buffer size preserved", Out[1], expect_dw & 0xFFFF);
      }

      /* Odd dimensions must round the chroma planes up, not down. */
      Cmd(MPEG_CMD_SET_IMAGE, MPEG_IMG_SIZ, 0x0002, 3, 3);
      Cmd(MPEG_CMD_GET_IMAGE, 0, 0, 0, 0);
      expect_eq("odd dimensions round up", Out[1], (3u * 3u + 2u * 2u * 2u + 3u) / 4u);

      /* An out-of-range frame buffer must be ignored, not written past
         the end of the array. */
      Cmd(MPEG_CMD_SET_IMAGE, MPEG_IMG_SIZ, 0x00FF, 640, 480);
      Cmd(MPEG_CMD_GET_IMAGE, 0, 0, 0, 0);
      expect_eq("out-of-range fbn ignored", Out[1], (3u * 3u + 2u * 2u * 2u + 3u) / 4u);

      /* READ_IMAGE and WRITE_IMAGE are recognised but unimplemented;
         they must answer with a normal status rather than a rejection. */
      Cmd(MPEG_CMD_READ_IMAGE, 0, 0, 0, 0);
      expect_true("READ_IMAGE not rejected", (Out[0] >> 8) != 0xFF);
      Cmd(MPEG_CMD_WRITE_IMAGE, 0, 0, 0, 0);
      expect_true("WRITE_IMAGE not rejected", (Out[0] >> 8) != 0xFF);
   }

   /* --- 15e. Pause, freeze and mute -------------------------------- */
   printf("[pause/freeze/mute]\n");
   if(getenv("MPEG_TEST_STREAM"))
   {
      const int64_t frame_ntsc = ((int64_t)((11289600ULL * 1001) / 30000)) << 32;
      static uint8_t buf[300000];
      size_t len;
      FILE *fp = fopen(getenv("MPEG_TEST_STREAM"), "rb");

      if(!fp)
         printf("  skipped\n");
      else
      {
         unsigned i, frames;
         uint16_t last_vc;

         len = fread(buf, 1, sizeof(buf), fp);
         fclose(fp);

         /* Normal speed: a picture per decode period. */
         MPEG_Reset(true);
         Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);

         for(i = 0; i + 2324 <= len && i < 2324 * 60; i += 2324)
            MPEG_FeedSector(buf + i, 2324, 0x00, 0xFF);

         frames = 0;
         for(i = 0; i < 20; i++)
         {
            MPEG_Update(frame_ntsc);
            if(MPEG_GetFrame(NULL, NULL))
               frames++;
         }
         expect_true("normal speed produces pictures", frames > 0);

         /* Pause: the decoder holds, but VCounter must keep running --
            it is the card's vertical counter, not a picture counter,
            and software polls it to see the card is alive. */
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         last_vc = Out[1];

         Cmd(MPEG_CMD_SET_DECMETHOD, 0x00FF, MPEG_INTVL_HOLD, 0, MPEG_NOCHG16);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_true("pause status bit set", (Out[3] & MPEG_STV_PAUSE) != 0);

         for(i = 0; i < 10; i++)
            MPEG_Update(frame_ntsc);

         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_eq("vcounter runs while paused", Out[1], (uint16_t)(last_vc + 10));

         /* Resuming must clear the status bit. */
         Cmd(MPEG_CMD_SET_DECMETHOD, 0x00FF, MPEG_INTVL_NORMAL, 0, MPEG_NOCHG16);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_true("pause bit cleared", (Out[3] & MPEG_STV_PAUSE) == 0);

         /* Freeze is a separate field and must not be disturbed by a
            pause-only write, nor vice versa. */
         Cmd(MPEG_CMD_SET_DECMETHOD, 0x00FF, MPEG_NOCHG16, 0, MPEG_INTVL_HOLD);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_true("freeze bit set",       (Out[3] & MPEG_STV_FREEZE) != 0);
         expect_true("pause still cleared",  (Out[3] & MPEG_STV_PAUSE) == 0);

         Cmd(MPEG_CMD_SET_DECMETHOD, 0x00FF, MPEG_INTVL_HOLD, 0, MPEG_NOCHG16);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_true("freeze survives a pause write", (Out[3] & MPEG_STV_FREEZE) != 0);
      }
   }

   printf("[mute]\n");
   {
      int16_t pcm[64 * 2];
      uint16_t smp[2];
      uint32_t n;
      unsigned i;
      int nonzero_l, nonzero_r;

      /* Drive the ring directly through a decode so there is audio to
         mute, then check each channel independently. */
      if(getenv("MPEG_TEST_STREAM"))
      {
         FILE *fp = fopen(getenv("MPEG_TEST_STREAM"), "rb");

         if(fp)
         {
            static uint8_t sec[2324];
            size_t got;

            MPEG_Reset(true);
            Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);

            for(i = 0; i < 64 && (got = fread(sec, 1, sizeof(sec), fp)) > 0; i++)
            {
               MPEG_FeedSector(sec, (uint32_t)got, 0x00, 0xFF);
               MPEG_RunFrame();

               /* The card stops decoding audio while its ring is full,
                  so play what is there to reach past the stream's
                  silent lead-in. */
               if(i < 63)
                  while(MPEG_ReadAudio(pcm, 64)) { }
            }
            fclose(fp);

            /* Default: nothing muted. */
            n = MPEG_ReadAudio(pcm, 64);
            nonzero_l = nonzero_r = 0;
            for(i = 0; i < n; i++)
            {
               if(pcm[i * 2 + 0]) nonzero_l = 1;
               if(pcm[i * 2 + 1]) nonzero_r = 1;
            }
            expect_true("left audible by default",  nonzero_l);
            expect_true("right audible by default", nonzero_r);

            /* Mute left only. */
            Cmd(MPEG_CMD_SET_DECMETHOD, MPEG_MUT_L, MPEG_NOCHG16, 0, MPEG_NOCHG16);
            n = MPEG_ReadAudio(pcm, 64);
            nonzero_l = nonzero_r = 0;
            for(i = 0; i < n; i++)
            {
               if(pcm[i * 2 + 0]) nonzero_l = 1;
               if(pcm[i * 2 + 1]) nonzero_r = 1;
            }
            expect_true("left muted",        !nonzero_l);
            expect_true("right still audible", nonzero_r);

            /* The SCSP pull path must mute too, not just the host one. */
            expect_true("scsp pull answers", MPEG_GetAudioSample(smp));
            expect_eq  ("scsp left muted",   smp[0], 0);

            /* Software sets the fixed bit with every value, so it must
               not undo the channel bits: SBL mutes both with 0x07. */
            Cmd(MPEG_CMD_SET_DECMETHOD, MPEG_MUT_DFL | MPEG_MUT_L | MPEG_MUT_R,
                MPEG_NOCHG16, 0, MPEG_NOCHG16);
            n = MPEG_ReadAudio(pcm, 64);
            nonzero_l = nonzero_r = 0;
            for(i = 0; i < n; i++)
            {
               if(pcm[i * 2 + 0]) nonzero_l = 1;
               if(pcm[i * 2 + 1]) nonzero_r = 1;
            }
            expect_true("audio left to mute",             n > 0);
            expect_true("left muted with the fixed bit",  !nonzero_l);
            expect_true("right muted with the fixed bit", !nonzero_r);

            /* Bit 7 leaves the mute alone, whatever the other bits say. */
            Cmd(MPEG_CMD_SET_DECMETHOD, MPEG_MUT_KEEP | MPEG_MUT_DFL,
                MPEG_NOCHG16, 0, MPEG_NOCHG16);
            n = MPEG_ReadAudio(pcm, 64);
            nonzero_l = nonzero_r = 0;
            for(i = 0; i < n; i++)
            {
               if(pcm[i * 2 + 0]) nonzero_l = 1;
               if(pcm[i * 2 + 1]) nonzero_r = 1;
            }
            expect_true("audio left to keep muted",   n > 0);
            expect_true("left mute kept by bit 7",    !nonzero_l);
            expect_true("right mute kept by bit 7",   !nonzero_r);

            Cmd(MPEG_CMD_SET_DECMETHOD, MPEG_MUT_DFL, MPEG_NOCHG16, 0, MPEG_NOCHG16);
            n = MPEG_ReadAudio(pcm, 64);
            nonzero_l = nonzero_r = 0;
            for(i = 0; i < n; i++)
            {
               if(pcm[i * 2 + 0]) nonzero_l = 1;
               if(pcm[i * 2 + 1]) nonzero_r = 1;
            }
            expect_true("left audible with the fixed bit alone",  nonzero_l);
            expect_true("right audible with the fixed bit alone", nonzero_r);
         }
      }
   }

   /* --- 15f. Video effects ----------------------------------------- */
   printf("[video effects]\n");
   {
      const MPEG_DisplayState *d;

      MPEG_Reset(true);
      d = MPEG_GetDisplayState();

      expect_eq("effects clear after reset", d->itp | d->trp | d->moz_h
                                           | d->moz_v | d->soft_h | d->soft_v, 0);

      /* CDC_MpSetVeff(itp, trp, moz_h, moz_v, soft_h, soft_v) packs six
         bytes across CR2..CR4, two per register. */
      Cmd(MPEG_CMD_SET_VIDEOEFF, 0,
          (MPEG_ITP_CH << 8) | MPEG_TRP_128,
          (0x03 << 8) | 0x07,
          (MPEG_SOFT_ON << 8) | MPEG_SOFT_ON);

      expect_eq("interpolation", d->itp,    MPEG_ITP_CH);
      expect_eq("luminance key", d->trp,    MPEG_TRP_128);
      expect_eq("mosaic h",      d->moz_h,  0x03);
      expect_eq("mosaic v",      d->moz_v,  0x07);
      expect_eq("soften h",      d->soft_h, MPEG_SOFT_ON);
      expect_eq("soften v",      d->soft_v, MPEG_SOFT_ON);

      /* No change in every byte but the soften ones, as MPG_WnSetSoft
         sends it.  Stored as a value, the key's would hide the darker
         half of the picture. */
      Cmd(MPEG_CMD_SET_VIDEOEFF, 0, 0xFFFF, 0xFFFF, 0x0000);

      expect_eq("interpolation kept", d->itp,    MPEG_ITP_CH);
      expect_eq("luminance key kept", d->trp,    MPEG_TRP_128);
      expect_eq("mosaic h kept",      d->moz_h,  0x03);
      expect_eq("mosaic v kept",      d->moz_v,  0x07);
      expect_eq("soften h set",       d->soft_h, 0);
      expect_eq("soften v set",       d->soft_v, 0);

      /* Bit 7 alone means no change too, but not in a mosaic byte. */
      Cmd(MPEG_CMD_SET_VIDEOEFF, 0, 0x8080, 0x0002, 0x0180);

      expect_eq("interpolation kept by bit 7", d->itp,    MPEG_ITP_CH);
      expect_eq("luminance key kept by bit 7", d->trp,    MPEG_TRP_128);
      expect_eq("mosaic h off",                d->moz_h,  0);
      expect_eq("mosaic v changed",            d->moz_v,  0x02);
      expect_eq("soften h on",                 d->soft_h, MPEG_SOFT_ON);
      expect_eq("soften v kept by bit 7",      d->soft_v, 0);

      /* The key levels are 64, 96 and 128, and the enlarge bit is not
         part of the level. */
      expect_eq("no key",        MPEG_TrpLevel(MPEG_TRP_DFL), 0);
      expect_eq("key below 64",  MPEG_TrpLevel(MPEG_TRP_64),  64);
      expect_eq("key below 96",  MPEG_TrpLevel(MPEG_TRP_96),  96);
      expect_eq("key below 128", MPEG_TrpLevel(MPEG_TRP_128), 128);
      expect_eq("key level with enlarge",
                MPEG_TrpLevel(MPEG_TRP_96 | MPEG_TRP_MAG), 96);

      /* The luma plane must track the decoded picture, since the
         luminance key thresholds on it and cannot recover it from the
         converted RGB. */
      expect_true("no luma before decode", MPEG_GetFrameLuma(NULL) == NULL);

      if(getenv("MPEG_TEST_STREAM"))
      {
         FILE *fp = fopen(getenv("MPEG_TEST_STREAM"), "rb");

         if(fp)
         {
            static uint8_t sec[2324];
            size_t got;
            unsigned i;
            uint32_t fw = 0, fh = 0;

            MPEG_Reset(true);
            Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);

            for(i = 0; i < 64 && (got = fread(sec, 1, sizeof(sec), fp)) > 0; i++)
            {
               MPEG_FeedSector(sec, (uint32_t)got, 0x00, 0xFF);
               MPEG_RunFrame();
            }
            fclose(fp);

            expect_true("luma available after decode", MPEG_GetFrameLuma(NULL) != NULL);
            expect_true("frame available", MPEG_GetFrame(&fw, &fh) != NULL);

            /* Luma must be real 8-bit video, not a constant. */
            {
               uint32_t pitch = 0;
               const uint8_t *l = MPEG_GetFrameLuma(&pitch);
               unsigned lo = 255, hi = 0;
               unsigned x, y;

               for(y = 0; y < fh; y++)
                  for(x = 0; x < fw; x++)
                  {
                     const unsigned v = l[y * pitch + x];

                     if(v < lo) lo = v;
                     if(v > hi) hi = v;
                  }

               expect_true("luma plane has range", hi > lo);
            }

            /* Chroma interpolation must change the converted output.
               Compare the same picture converted twice rather than two
               different pictures: decode a fixed prefix of the stream
               with the switch off, snapshot a row, then start over with
               the switch on and compare. */
            {
               static uint16_t before[MPEG_MAX_WIDTH];
               static uint8_t prefix[2324 * 64];
               size_t plen;
               const uint16_t *f;
               unsigned x, diff = 0;

               fp = fopen(getenv("MPEG_TEST_STREAM"), "rb");
               plen = fp ? fread(prefix, 1, sizeof(prefix), fp) : 0;
               if(fp)
                  fclose(fp);

               f = MPEG_GetFrame(NULL, NULL);
               memcpy(before, f + (size_t)(fh / 2) * MPEG_MAX_WIDTH,
                      fw * sizeof(uint16_t));

               MPEG_Reset(true);
               Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
               Cmd(MPEG_CMD_SET_VIDEOEFF, 0, MPEG_ITP_CH << 8, 0, 0);

               for(i = 0; i + 2324 <= plen; i += 2324)
               {
                  MPEG_FeedSector(prefix + i, 2324, 0x00, 0xFF);
                  MPEG_RunFrame();
               }

               f = MPEG_GetFrame(NULL, NULL);

               if(f)
               {
                  for(x = 0; x < fw; x++)
                     if(f[(size_t)(fh / 2) * MPEG_MAX_WIDTH + x] != before[x])
                        diff++;
               }

               expect_true("chroma interpolation changes output", diff > 0);
            }
         }
      }
   }

   /* --- 15g. Mode fields, decode strobe, connection switch --------- */
   printf("[mode / decsync / chgcon]\n");
   {
      const int64_t frame_ntsc = ((int64_t)((11289600ULL * 1001) / 30000)) << 32;
      const int64_t frame_pal  = ((int64_t)(11289600ULL / 25)) << 32;

      MPEG_Reset(true);

      /* Output mode gates the compositor. */
      expect_true("VDP2 output by default", MPEG_DirectOutput());

      Cmd(MPEG_CMD_SET_MODE, 0x00FF, (0x00FF << 8) | MPEG_OUT_HOST, 0xFF00, 0);
      expect_true("host output stands the compositor down", !MPEG_DirectOutput());

      Cmd(MPEG_CMD_SET_MODE, 0x00FF, (0x00FF << 8) | MPEG_OUT_VDP2, 0xFF00, 0);
      expect_true("VDP2 output restored", MPEG_DirectOutput());

      /* Scan mode sets the pre-sequence-header decode period.  Check it
         through VCounter, which ticks once per period. */
      {
         uint16_t vc0;

         MPEG_Reset(true);
         Cmd(MPEG_CMD_SET_MODE, 0x00FF, 0xFFFF, MPEG_SCN_PAL_NI << 8, 0);

         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         vc0 = Out[1];

         MPEG_Update(frame_pal - 1);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_eq("PAL period not yet elapsed", Out[1], vc0);

         MPEG_Update(2);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_eq("PAL period elapsed", Out[1], (uint16_t)(vc0 + 1));

         /* An NTSC period must not tick twice at PAL rate. */
         MPEG_Reset(true);
         Cmd(MPEG_CMD_SET_MODE, 0x00FF, 0xFFFF, MPEG_SCN_NTSC_NI << 8, 0);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         vc0 = Out[1];
         MPEG_Update(frame_ntsc);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_eq("NTSC period elapsed once", Out[1], (uint16_t)(vc0 + 1));
      }

      /* Host-synced decode: the clock must not decode on its own. */
      if(getenv("MPEG_TEST_STREAM"))
      {
         FILE *fp = fopen(getenv("MPEG_TEST_STREAM"), "rb");

         if(fp)
         {
            static uint8_t sec[2324];
            size_t got;
            unsigned i;

            MPEG_Reset(true);
            Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
            Cmd(MPEG_CMD_SET_MODE, 0x00FF, (MPEG_DEC_HOST << 8) | 0x00FF, 0xFF00, 0);

            for(i = 0; i < 64 && (got = fread(sec, 1, sizeof(sec), fp)) > 0; i++)
               MPEG_FeedSector(sec, (uint32_t)got, 0x00, 0xFF);
            fclose(fp);

            for(i = 0; i < 30; i++)
               MPEG_Update(frame_ntsc);

            expect_true("host-sync: clock does not decode",
                        MPEG_GetFrame(NULL, NULL) == NULL);

            /* The strobe does. */
            for(i = 0; i < 8; i++)
               Cmd(MPEG_CMD_OUT_DECSYNC, 0, 0x0002, 0, 0);

            expect_true("OUT_DECSYNC decodes", MPEG_GetFrame(NULL, NULL) != NULL);
            expect_eq  ("frame buffer selected",
                        MPEG_GetDisplayState()->fbn, 0x02);

            /* In VSYNC mode the strobe must be inert -- the clock is
               already driving the decoder. */
            MPEG_Reset(true);
            Cmd(MPEG_CMD_SET_MODE, 0x00FF, (MPEG_DEC_VSYNC << 8) | 0x00FF, 0xFF00, 0);
            Cmd(MPEG_CMD_OUT_DECSYNC, 0, 0x0003, 0, 0);
            expect_eq("VSYNC mode: strobe inert",
                      MPEG_GetDisplayState()->fbn, 0);
         }
      }

      /* CHANGE_CONN promotes the next bank to current. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0x0005, 0x0000, 0x0007);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0x0009, 0x0100, 0x000B);

      expect_true("next bank inactive before switch", !MPEG_WantsPartition(0x0B));

      Cmd(MPEG_CMD_CHANGE_CONN, 0,
          (MPEG_COF_CHG << 8) | MPEG_COF_CHG,
          (MPEG_CLA_OFF << 8) | MPEG_CLV_FRM, 0);

      expect_true("next video partition now active",  MPEG_WantsPartition(0x0B));
      expect_true("next audio partition now active",  MPEG_WantsPartition(0x09));
      expect_true("old video partition inactive",    !MPEG_WantsPartition(0x07));

      /* Abort disconnects instead of switching. */
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0x000D, 0x0100, 0x000E);
      Cmd(MPEG_CMD_CHANGE_CONN, 0,
          (MPEG_COF_ABT << 8) | MPEG_COF_ABT,
          (MPEG_CLA_ON << 8) | MPEG_CLV_FRM, 0);

      expect_true("abort disconnects video", !MPEG_WantsPartition(0x0E));
      expect_true("abort disconnects audio", !MPEG_WantsPartition(0x0D));
      expect_eq  ("buffers cleared", MPEG_GetESFill(true), 0);
   }

   /* --- 15h. Video start-code detection ---------------------------- */
   printf("[start codes]\n");
   {
      static uint8_t ps[8192];
      uint8_t *p;
      uint32_t pend;
      unsigned i;

      /* Build a video packet carrying a sequence header, a GOP header,
         two picture start codes and a sequence end code. */
      p = ps;
      p = put_startcode(p, 0xBA);
      p = put_ts(p, 0x02, 0);
      *p++ = 0x80; *p++ = 0x00; *p++ = 0x01;

      {
         static uint8_t es[64];
         uint8_t *e = es;

         e = put_startcode(e, 0xB3);   /* sequence header */
         *e++ = 0x16; *e++ = 0x01; *e++ = 0x20;
         e = put_startcode(e, 0xB8);   /* group start     */
         *e++ = 0x00; *e++ = 0x00; *e++ = 0x00;
         e = put_startcode(e, 0x00);   /* picture start   */
         *e++ = 0x00; *e++ = 0x0F;
         e = put_startcode(e, 0x00);   /* picture start   */
         *e++ = 0x00; *e++ = 0x0F;
         e = put_startcode(e, 0xB7);   /* sequence end    */

         p = put_packet(p, 0xE0, RMPEG1_PS_NO_PTS, (size_t)(e - es), 0x00);
         memcpy(p - (size_t)(e - es), es, (size_t)(e - es));
      }

      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      Cmd(MPEG_CMD_SET_INT_MASK, 0x00FF, 0xFFFF, 0, 0);

      MPEG_FeedSector(ps, (uint32_t)(p - ps), 0x00, 0xFF);

      Cmd(MPEG_CMD_GET_INTERRUPT, 0, 0, 0, 0);
      pend = ((uint32_t)(Out[0] & 0xFF) << 16) | Out[1];

      expect_true("sequence start detected", (pend & MPEG_INT_SQSTRT) != 0);
      expect_true("GOP start detected",      (pend & MPEG_INT_GSTRT)  != 0);
      expect_true("picture start detected",  (pend & MPEG_INT_PSTRT)  != 0);
      expect_true("sequence end detected",   (pend & MPEG_INT_SQEND)  != 0);

      /* A start code split across two feeds must still be seen: the
         scanner keeps a rolling window for exactly this. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      Cmd(MPEG_CMD_SET_INT_MASK, 0x00FF, 0xFFFF, 0, 0);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0xFF00 | MPEG_NUL_SEL,
                                   0x0000, 0x0100 | 0x0007);

      {
         static const uint8_t half1[] = { 0x11, 0x22, 0x00, 0x00 };
         static const uint8_t half2[] = { 0x01, 0xB8, 0x33 };

         MPEG_FeedSector(half1, sizeof(half1), 0x00, 0xFF);
         MPEG_FeedSector(half2, sizeof(half2), 0x00, 0xFF);
      }

      Cmd(MPEG_CMD_GET_INTERRUPT, 0, 0, 0, 0);
      pend = ((uint32_t)(Out[0] & 0xFF) << 16) | Out[1];
      expect_true("split start code detected", (pend & MPEG_INT_GSTRT) != 0);

      /* Bytes that merely resemble a start code must not fire. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      Cmd(MPEG_CMD_SET_INT_MASK, 0x00FF, 0xFFFF, 0, 0);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0xFF00 | MPEG_NUL_SEL,
                                   0x0000, 0x0100 | 0x0007);

      {
         static uint8_t junk[256];

         for(i = 0; i < sizeof(junk); i++)
            junk[i] = (uint8_t)(i | 0x40);

         MPEG_FeedSector(junk, sizeof(junk), 0x00, 0xFF);
      }

      Cmd(MPEG_CMD_GET_INTERRUPT, 0, 0, 0, 0);
      pend = ((uint32_t)(Out[0] & 0xFF) << 16) | Out[1];
      expect_eq("no false sequence start", pend & MPEG_INT_SQSTRT, 0);
      expect_eq("no false GOP start",      pend & MPEG_INT_GSTRT,  0);
   }

   /* --- 15i. Compositing geometry ---------------------------------- */
   printf("[compositing geometry]\n");
   {
      /* MPEG_MapRow/MapCol are the arithmetic DrawEXBG runs per pixel.
         Nothing in SBL describes the compositing, so this is not
         validated against hardware -- but it can be pinned against
         regression and against being self-inconsistent, which inside
         DrawEXBG was reachable only by running a game. */
      MPEG_DisplayState ds;
      int32_t sx, sy;
      unsigned i;

      memset(&ds, 0, sizeof(ds));
      ds.w = 352;
      ds.h = 240;

      /* Identity: display (0,0) maps to source (0,0). */
      expect_true("row 0 maps",  MPEG_MapRow(&ds, 0, 240, &sy));
      expect_eq  ("row 0 -> 0",  (uint32_t)sy, 0);
      expect_true("col 0 maps",  MPEG_MapCol(&ds, 0, 352, &sx));
      expect_eq  ("col 0 -> 0",  (uint32_t)sx, 0);

      expect_true("last row maps", MPEG_MapRow(&ds, 239, 240, &sy));
      expect_eq  ("last row",      (uint32_t)sy, 239);
      expect_true("last col maps", MPEG_MapCol(&ds, 351, 352, &sx));
      expect_eq  ("last col",      (uint32_t)sx, 351);

      /* One past the window is border, not a wrapped sample. */
      expect_true("row past window", !MPEG_MapRow(&ds, 240, 240, &sy));
      expect_true("col past window", !MPEG_MapCol(&ds, 352, 352, &sx));

      /* A picture smaller than the window: inside the window but past
         the picture must be border, not a read off the end. */
      expect_true("row past picture", !MPEG_MapRow(&ds, 200, 120, &sy));
      expect_true("col past picture", !MPEG_MapCol(&ds, 300, 176, &sx));

      /* DPOS moves the window; rows before it are border and the first
         row inside it maps to source 0. */
      ds.x = 32; ds.y = 16;
      expect_true("above DPOS is border", !MPEG_MapRow(&ds, 15, 240, &sy));
      expect_true("at DPOS maps",          MPEG_MapRow(&ds, 16, 240, &sy));
      expect_eq  ("DPOS row -> source 0",  (uint32_t)sy, 0);
      expect_true("left of DPOS is border", !MPEG_MapCol(&ds, 31, 352, &sx));
      expect_true("at DPOS col maps",       MPEG_MapCol(&ds, 32, 352, &sx));
      expect_eq  ("DPOS col -> source 0",   (uint32_t)sx, 0);

      /* FPOS shifts the source origin without moving the window. */
      ds.src_x = 8; ds.src_y = 4;
      expect_true("FPOS row maps", MPEG_MapRow(&ds, 16, 240, &sy));
      expect_eq  ("FPOS row",      (uint32_t)sy, 4);
      expect_true("FPOS col maps", MPEG_MapCol(&ds, 32, 352, &sx));
      expect_eq  ("FPOS col",      (uint32_t)sx, 8);

      /* DOFS adds on top of FPOS -- they are separate registers and
         must not overwrite each other. */
      ds.ofs_x = 2; ds.ofs_y = 3;
      expect_true("DOFS row maps", MPEG_MapRow(&ds, 16, 240, &sy));
      expect_eq  ("FPOS+DOFS row", (uint32_t)sy, 7);
      expect_true("DOFS col maps", MPEG_MapCol(&ds, 32, 352, &sx));
      expect_eq  ("FPOS+DOFS col", (uint32_t)sx, 10);

      /* FRAT magnification, CDC_MpSetWinFrat 22.3. */
      {
         uint32_t num, den;

         MPEG_RatFrac(0x0001, &num, &den);
         expect_eq("FRAT 0001 is 1", num * 1000 / den, 1000);
         MPEG_RatFrac(0x000F, &num, &den);
         expect_eq("FRAT 000F is 8/7", num * 7 + den * 1000, 8 * 7 + 7 * 1000);
         MPEG_RatFrac(0x0021, &num, &den);
         expect_eq("FRAT 0021 is 3", num * 1000 / den, 3000);
         MPEG_RatFrac(0x8009, &num, &den);
         expect_eq("FRAT 8009 is 1/1", num * 1000 / den, 1000);
         MPEG_RatFrac(0x8012, &num, &den);
         expect_eq("FRAT 8012 is 1/(1 + 1 - 1/2)", num * 3000 / den, 2000);
      }

      /* Lunar's movie window: FPOS 22, FRAT 000F, a 320 wide window
         over a 320 wide picture.  The last column lands inside it. */
      memset(&ds, 0, sizeof(ds));
      ds.w = 320; ds.h = 224;
      ds.src_x = 22;
      ds.rat_x = 0x000F;
      ds.rat_y = 0x0001;
      expect_true("FRAT first col maps", MPEG_MapCol(&ds, 0, 320, &sx));
      expect_eq  ("FRAT first col",      (uint32_t)sx, 22);
      expect_true("FRAT last col maps",  MPEG_MapCol(&ds, 319, 320, &sx));
      expect_eq  ("FRAT last col",       (uint32_t)sx, 22 + 319 * 7 / 8);
      expect_true("FRAT 1 row",          MPEG_MapRow(&ds, 223, 224, &sy));
      expect_eq  ("FRAT 1 row is identity", (uint32_t)sy, 223);

      /* Mosaic quantises to blocks of 2^N, anchored at source zero.
         Values above 10 give the largest block. */
      memset(&ds, 0, sizeof(ds));
      ds.w = 704; ds.h = 480;

      {
         static const struct { uint8_t n; uint32_t size; } moz[] =
         {
            { 0, 1 }, { 1, 2 }, { 2, 4 }, { 3, 8 }, { 4, 16 }, { 8, 256 },
            { 10, 1024 }, { 11, 1024 }, { 0xFE, 1024 }
         };
         unsigned m;

         for(m = 0; m < sizeof(moz) / sizeof(moz[0]); m++)
         {
            unsigned bad_col = 0, bad_row = 0;

            ds.moz_h = ds.moz_v = moz[m].n;

            for(i = 0; i < 704; i++)
               if(!MPEG_MapCol(&ds, i, 704, &sx)
                  || (uint32_t)sx != (i / moz[m].size) * moz[m].size)
                  bad_col++;

            for(i = 0; i < 480; i++)
               if(!MPEG_MapRow(&ds, i, 480, &sy)
                  || (uint32_t)sy != (i / moz[m].size) * moz[m].size)
                  bad_row++;

            expect_eq("mosaic cols off their block", bad_col, 0);
            expect_eq("mosaic rows off their block", bad_row, 0);
         }
      }

      /* The axes are separate. */
      ds.moz_h = 3;
      ds.moz_v = 1;
      expect_true("mosaic col maps",  MPEG_MapCol(&ds, 15, 704, &sx));
      expect_eq  ("mosaic col block", (uint32_t)sx, 8);
      expect_true("mosaic row maps",  MPEG_MapRow(&ds, 15, 480, &sy));
      expect_eq  ("mosaic row block", (uint32_t)sy, 14);

      ds.w = 352; ds.h = 240;

      /* Mosaic must not push a block origin outside the picture and
         then sample it anyway: quantisation happens before the range
         test, so a source coordinate is either valid or border. */
      ds.moz_h = 6;   /* 64-pixel blocks */
      for(i = 0; i < 352; i++)
      {
         if(MPEG_MapCol(&ds, i, 100, &sx))
            expect_true("mosaic stays in picture", sx >= 0 && sx < 100);
      }

      /* A zero-size window produces nothing rather than everything. */
      memset(&ds, 0, sizeof(ds));
      expect_true("zero-width window is border",  !MPEG_MapCol(&ds, 0, 352, &sx));
      expect_true("zero-height window is border", !MPEG_MapRow(&ds, 0, 240, &sy));

      /* A zero-size picture is border regardless of the window. */
      ds.w = 352; ds.h = 240;
      expect_true("no picture, no row", !MPEG_MapRow(&ds, 0, 0, &sy));
      expect_true("no picture, no col", !MPEG_MapCol(&ds, 0, 0, &sx));
   }

   /* --- 16. Interrupt factors ------------------------------------- */
   printf("[interrupts]\n");
   {
      static uint8_t ps[8192];
      size_t len;
      unsigned i;
      uint32_t pend;

      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);

      /* Masked off, no HIRQ may be owed.  GET_INTERRUPT still reports
         the factors and clears them: the mask selects only the factors
         that raise MPST. */
      Cmd(MPEG_CMD_SET_INT_MASK, 0x0000, 0x0000, 0, 0);
      (void)MPEG_TakePendingHIRQ();

      len = build_ps(ps, sizeof(ps));

      for(i = 0; i < len; i += 2324)
      {
         size_t chunk = len - i;
         if(chunk > 2324)
            chunk = 2324;
         MPEG_FeedSector(ps + i, (uint32_t)chunk, 0x00, 0xFF);
      }

      expect_true("masked: no MPST owed", MPEG_TakePendingHIRQ() == 0);

      Cmd(MPEG_CMD_GET_INTERRUPT, 0, 0, 0, 0);
      pend = ((uint32_t)(Out[0] & 0xFF) << 16) | Out[1];
      expect_true("masked: video stream ready reported", (pend & MPEG_INT_VSRDY) != 0);
      expect_true("masked: audio stream ready reported", (pend & MPEG_INT_ASRDY) != 0);

      Cmd(MPEG_CMD_GET_INTERRUPT, 0, 0, 0, 0);
      expect_eq  ("masked: factors cleared by read (hi)", Out[0] & 0xFF, 0);
      expect_eq  ("masked: factors cleared by read (lo)", Out[1], 0);

      /* Unmask everything and re-feed.  Both stream-ready factors must
         appear, and MPST must be owed to the CD block -- without that
         the host never knows to come and read this register. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      Cmd(MPEG_CMD_SET_INT_MASK, 0x00FF, 0xFFFF, 0, 0);
      (void)MPEG_TakePendingHIRQ();

      for(i = 0; i < len; i += 2324)
      {
         size_t chunk = len - i;
         if(chunk > 2324)
            chunk = 2324;
         MPEG_FeedSector(ps + i, (uint32_t)chunk, 0x00, 0xFF);
      }

      expect_true("MPST owed after factors set",
                  (MPEG_TakePendingHIRQ() & MPEG_HIRQ_MPST) != 0);
      expect_true("MPST drained by reading", MPEG_TakePendingHIRQ() == 0);

      Cmd(MPEG_CMD_GET_INTERRUPT, 0, 0, 0, 0);
      pend = ((uint32_t)(Out[0] & 0xFF) << 16) | Out[1];

      expect_true("video stream ready raised", (pend & MPEG_INT_VSRDY) != 0);
      expect_true("audio stream ready raised", (pend & MPEG_INT_ASRDY) != 0);
      /* The fixture ends with the Program Stream's ISO_11172_end_code,
         not a video sequence_end_code.  SQEND reports the latter, so it
         must NOT fire here -- the two are different layers and used to
         be conflated. */
      expect_eq  ("PS end is not a sequence end", pend & MPEG_INT_SQEND, 0);

      /* Read-to-clear. */
      Cmd(MPEG_CMD_GET_INTERRUPT, 0, 0, 0, 0);
      expect_eq("factors cleared by read (hi)", Out[0] & 0xFF, 0);
      expect_eq("factors cleared by read (lo)", Out[1], 0);

      /* MPST is owed each time a factor under the mask is set, also
         one the host has not read yet.  A video layer connection
         raises VTRG for each sector with the trigger bit. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_INT_MASK, 0x0000, MPEG_INT_VTRG, 0, 0);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0x00FF, 0x0000, 0x0100 | 0x0007);
      MPEG_FeedSector(ps, 64, 0x10, 0x07);
      expect_true("MPST owed for a trigger",
                  (MPEG_TakePendingHIRQ() & MPEG_HIRQ_MPST) != 0);
      MPEG_FeedSector(ps, 64, 0x10, 0x07);
      expect_true("MPST owed again before the factor is read",
                  (MPEG_TakePendingHIRQ() & MPEG_HIRQ_MPST) != 0);

      /* Sector trigger and EOR submode bits become factors, and only
         for the streams the sector actually carried. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      Cmd(MPEG_CMD_SET_INT_MASK, 0x00FF, 0xFFFF, 0, 0);

      for(i = 0; i < len; i += 2324)
      {
         size_t chunk = len - i;
         if(chunk > 2324)
            chunk = 2324;
         MPEG_FeedSector(ps + i, (uint32_t)chunk, 0x11, 0xFF);  /* trigger | EOR */
      }

      Cmd(MPEG_CMD_GET_INTERRUPT, 0, 0, 0, 0);
      pend = ((uint32_t)(Out[0] & 0xFF) << 16) | Out[1];

      expect_true("video trigger raised", (pend & MPEG_INT_VTRG) != 0);
      expect_true("video EOR raised",     (pend & MPEG_INT_VEOR) != 0);
      expect_true("audio trigger raised", (pend & MPEG_INT_ATRG) != 0);
      expect_true("audio EOR raised",     (pend & MPEG_INT_AEOR) != 0);

      /* A sector with no flags must not manufacture them. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      Cmd(MPEG_CMD_SET_INT_MASK, 0x00FF, 0xFFFF, 0, 0);
      MPEG_FeedSector(ps, (uint32_t)(len > 2324 ? 2324 : len), 0x00, 0xFF);

      Cmd(MPEG_CMD_GET_INTERRUPT, 0, 0, 0, 0);
      pend = ((uint32_t)(Out[0] & 0xFF) << 16) | Out[1];

      expect_eq("no trigger without the submode bit", pend & MPEG_INT_VTRG, 0);
      expect_eq("no EOR without the submode bit",     pend & MPEG_INT_VEOR, 0);

      /* INIT clears the register and anything owed. */
      Cmd(MPEG_CMD_INIT, 0, 0, 0, 0);
      (void)MPEG_TakePendingHIRQ();
      Cmd(MPEG_CMD_GET_INTERRUPT, 0, 0, 0, 0);
      expect_eq("INIT clears factors", ((uint32_t)(Out[0] & 0xFF) << 16) | Out[1], 0);

      /* Status fields must carry the SBL encodings, not placeholders. */
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("stopped action status after INIT",
                Out[0] & 0xFF, MPEG_ASTV_STOP | MPEG_ASTD_STOP | MPEG_ASTA_STOP);
      expect_eq("video buffer empty after INIT", Out[3], MPEG_STV_BEMPTY);
      expect_eq("audio buffer empty after INIT", Out[2] & 0xFF, MPEG_STA_BEMPTY);

      /* PLAY sets modes only; the connection drives the state. */
      Cmd(MPEG_CMD_PLAY, 0, 0, 0, 0);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("PLAY alone leaves the streams stopped",
                Out[0] & 0xFF, MPEG_ASTV_STOP | MPEG_ASTD_STOP | MPEG_ASTA_STOP);

      /* Current connection: audio from partition 1, video from 0, any
         stream ID, on a demultiplexer that holds nothing from the
         streams fed above. */
      MPEG_Reset(false);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0006, 0x0001, 0x0026, 0x0000);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("registration starts preparation",
                Out[0] & 0xFF, MPEG_ASTV_PRE1 | MPEG_ASTA_PRE1);

      /* A pack header with no packets still counts as a sector taken
         by neither stream; a video packet moves video to transfer. */
      {
         static const uint8_t vpkt[] =
         {
            0x00, 0x00, 0x01, 0xBA, 0x21, 0x00, 0x01, 0x00, 0x01, 0x80, 0x00, 0x01,
            0x00, 0x00, 0x01, 0xE0, 0x00, 0x08, 0x0F,
            0x00, 0x00, 0x01, 0xB3, 0x16, 0x00, 0xF0,
            0x00, 0x00, 0x01, 0xBA, 0x21, 0x00, 0x01, 0x00, 0x01, 0x80, 0x00, 0x01
         };

         /* Two sectors end preparation 1; video then waits for its
            STD buffer + 16 KiB in preparation 2. */
         MPEG_FeedSector(vpkt, sizeof(vpkt), 0x00, 0x00);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_eq("one video sector: still preparing",
                   Out[0] & 0xFF, MPEG_ASTV_PRE1 | MPEG_ASTA_PRE1);
         MPEG_FeedSector(vpkt, sizeof(vpkt), 0x00, 0x00);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_eq("two video sectors: preparation 2",
                   Out[0] & 0xFF, MPEG_ASTV_PRE2 | MPEG_ASTA_PRE1);
         MPEG_RunFrame();
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_eq("short of the STD buffer: no transfer yet",
                   Out[0] & 0xFF, MPEG_ASTV_PRE2 | MPEG_ASTA_PRE1);

         /* Forced transfer mode starts at once. */
         Cmd(MPEG_CMD_PLAY, 0x00FF, 0xFF01, 0, 0x00FF);
         MPEG_FeedSector(vpkt, sizeof(vpkt), 0x00, 0x00);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_eq("forced transfer",
                   Out[0] & 0xFF, MPEG_ASTV_TRNS | MPEG_ASTA_PRE1);
         Cmd(MPEG_CMD_PLAY, 0x00FF, 0xFF00, 0, 0x00FF);
      }

      /* CDC_PARA_NOCHG leaves a stream alone; COF_ABT stops it. */
      Cmd(MPEG_CMD_CHANGE_CONN, 0, 0xFF00, 0xFFFF, 0);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("abort video, keep audio",
                Out[0] & 0xFF, MPEG_ASTV_STOP | MPEG_ASTD_STOP | MPEG_ASTA_PRE1);
      Cmd(MPEG_CMD_GET_CONNECTION, 0, 0, 0, 0);
      expect_eq("aborted video connection is cleared", Out[3] & 0xFF, MPEG_NUL_SEL);
      expect_eq("kept audio connection", Out[1] & 0xFF, 0x01);

      /* A system end code ends a stream whose cmod asks for it. */
      {
         static const uint8_t endcode[] = { 0x00, 0x00, 0x01, 0xB9 };

         MPEG_FeedSector(endcode, sizeof(endcode), 0x00, 0x01);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_eq("system end code stops audio",
                   Out[0] & 0xFF, MPEG_ASTV_STOP | MPEG_ASTD_STOP | MPEG_ASTA_STOP);
      }
   }

   /* --- 16b. End of stream ---------------------------------------- */
   printf("[end of stream]\n");
   {
      /* 000001B9h inside a packet's payload is data, not an end code. */
      static uint8_t sec[64];
      static const uint8_t pack[] =
      {
         0x00, 0x00, 0x01, 0xBA, 0x21, 0x00, 0x01, 0x00, 0x01, 0x80, 0x00, 0x01
      };
      static const uint8_t vpkt[] =
      {
         0x00, 0x00, 0x01, 0xBA, 0x21, 0x00, 0x01, 0x00, 0x01, 0x80, 0x00, 0x01,
         0x00, 0x00, 0x01, 0xE0, 0x00, 0x08, 0x0F,
         0x00, 0x00, 0x01, 0xB3, 0x16, 0x00, 0xF0
      };
      static const uint8_t endcode[] = { 0x00, 0x00, 0x01, 0xB9 };
      uint8_t *q = sec;
      uint32_t fill;

      memcpy(q, pack, sizeof(pack));
      q += sizeof(pack);
      *q++ = 0x00; *q++ = 0x00; *q++ = 0x01; *q++ = 0xC0;
      *q++ = 0x00; *q++ = 0x09; *q++ = 0x0F;
      *q++ = 0xFF; *q++ = 0x00; *q++ = 0x00; *q++ = 0x01; *q++ = 0xB9;
      *q++ = 0x00; *q++ = 0x00; *q++ = 0x00;

      MPEG_Reset(false);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0006, 0x0001, 0x0026, 0x0001);
      MPEG_FeedSector(sec, (uint32_t)(q - sec), 0x00, 0x01);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("end code bytes in a payload end nothing",
                Out[0] & 0xFF, MPEG_ASTV_PRE1 | MPEG_ASTA_PRE1);

      /* The demuxer keeps going after an end code: the next pack is a
         new stream, for the connection registered after it. */
      MPEG_FeedSector(endcode, sizeof(endcode), 0x00, 0x01);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0006, 0x0001, 0x0026, 0x0001);
      fill = MPEG_GetESFill(true);
      MPEG_FeedSector(vpkt, sizeof(vpkt), 0x00, 0x01);
      expect_eq("a pack after the end code is demultiplexed",
                MPEG_GetESFill(true) - fill, 7);
   }

   if(getenv("MPEG_TEST_STREAM"))
   {
      /* The whole audio stream comes out: the card against rmp3 decoding
         the same elementary stream from memory, which decodes every
         frame to the last one. */
      FILE *fp = fopen(getenv("MPEG_TEST_STREAM"), "rb");
      static uint8_t file[16 * 1024 * 1024];
      static uint8_t aes[2 * 1024 * 1024];
      static int16_t ref[8 * 1024 * 1024];
      static int16_t got[8 * 1024 * 1024];
      size_t flen = 0, alen = 0;
      uint64_t refn = 0, gotn = 0;

      if(fp)
      {
         flen = fread(file, 1, sizeof(file), fp);
         fclose(fp);
      }

      if(!flen)
         printf("  skipped\n");
      else
      {
         rmpeg1_ps_t *ps = rmpeg1_ps_init(0);
         rmpeg1_ps_packet_t pk;
         rmp3 mp3;
         size_t off = 0;

         while(off < flen)
         {
            off += rmpeg1_ps_write(ps, file + off, flen - off);
            while(rmpeg1_ps_next(ps, &pk))
               if(pk.type == RMPEG1_PS_AUDIO && alen + pk.size <= sizeof(aes))
               {
                  memcpy(aes + alen, pk.data, pk.size);
                  alen += pk.size;
               }
         }
         rmpeg1_ps_free(ps);

         if(rmp3_init_memory(&mp3, aes, alen))
         {
            refn = rmp3_read_s16(&mp3, sizeof(ref) / 4, ref);
            rmp3_uninit(&mp3);
         }

         /* Audio only, transferred at once, ending at the EOR bit of the
            last sector as a disc track does. */
         MPEG_Reset(false);
         gotn = PlayAudio(file, 0, flen / 2324, true, got);

         expect_true("reference decoded", refn > 0);
         expect_eq("every audio sample played", (unsigned long)gotn, (unsigned long)refn);
         expect_true("samples match the reference",
                     gotn == refn && !memcmp(got, ref, (size_t)refn * 4));

         /* INIT empties the decoder (SBL 5.1.2): a stream played after
            it, as the Video CD player does after a track change, starts
            with its own first frame, not with what was left of the one
            before. */
         MPEG_Reset(false);
         PlayAudio(file, 0, 200, false, got);
         Cmd(MPEG_CMD_INIT, 0, 0, 0, 0);
         gotn = PlayAudio(file, 0, flen / 2324, true, got);
         expect_eq("after INIT, every sample of the new stream", (unsigned long)gotn, (unsigned long)refn);
         expect_true("after INIT, nothing of the old stream",
                     gotn == refn && !memcmp(got, ref, (size_t)refn * 4));
      }
   }

   /* --- 16c. A new audio connection ------------------------------- */
   printf("[new audio connection]\n");
   {
      /* An audio stream that ends on the EOR bit before its input is
         decoded leaves that input behind.  A new audio connection starts
         without it, so its sectors are taken. */
      static uint8_t es[2324];
      unsigned i;

      MPEG_Reset(false);
      Cmd(MPEG_CMD_SET_CONNECTION, MPEG_CMOD_EOR | MPEG_CMOD_DEL,
          (MPEG_LAY_ES << 8) | 0x01, 0x0000, 0x00FF);

      for(i = 0; i < 7; i++)
         MPEG_FeedSector(es, sizeof(es), (i == 6) ? 0x01 : 0x00, 0x01);

      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("EOR stops the audio", Out[0] & 0x70, MPEG_ASTA_STOP);

      Cmd(MPEG_CMD_SET_CONNECTION, MPEG_CMOD_DEL,
          (MPEG_LAY_ES << 8) | 0x02, 0x0000, 0x00FF);
      expect_eq  ("nothing of the stopped stream is left", MPEG_GetESFill(false), 0);
      expect_true("the new connection takes a sector", MPEG_WantsSector(0x02));
   }

   /* --- 16d. Video transfer start --------------------------------- */
   printf("[video transfer start]\n");
   {
      /* Video in preparation 2 starts its transfer at an interval once
         the STD buffer and 16 KiB more are buffered, also when no
         picture is decoded: paused, and with host-synced decode. */
      const int64_t frame_ntsc = ((int64_t)((11289600ULL * 1001) / 30000)) << 32;
      static uint8_t es[2324];
      unsigned pass, i;

      /* A sequence header with a vbv_buffer_size of 1, 2048 bytes. */
      es[0] = 0x00; es[1] = 0x00; es[2]  = 0x01; es[3]  = 0xB3;
      es[4] = 0x16; es[5] = 0x00; es[6]  = 0xF0; es[7]  = 0x14;
      es[8] = 0xFF; es[9] = 0xFF; es[10] = 0xE0; es[11] = 0x08;

      for(pass = 0; pass < 2; pass++)
      {
         MPEG_Reset(true);

         if(pass)
            Cmd(MPEG_CMD_SET_MODE, 0x00FF, (MPEG_DEC_HOST << 8) | 0x00FF, 0xFF00, 0);
         else
            Cmd(MPEG_CMD_SET_DECMETHOD, 0x00FF, MPEG_INTVL_HOLD, 0, MPEG_NOCHG16);

         Cmd(MPEG_CMD_SET_CONNECTION, 0x0000, 0x00FF, 0x0000, 0x0100 | 0x0007);

         /* 2048 + 16384 bytes: eight sectors. */
         for(i = 0; i < 8; i++)
            MPEG_FeedSector(es, sizeof(es), 0x00, 0x07);

         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_eq("buffered, before an interval: preparation 2",
                   Out[0] & 0x07, MPEG_ASTV_PRE2);

         MPEG_Update(frame_ntsc);
         Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
         expect_eq(pass ? "host-synced: transfer at an interval"
                        : "paused: transfer at an interval",
                   Out[0] & 0x07, MPEG_ASTV_TRNS);
      }
   }

   /* --- 16e. MPCM at each interval -------------------------------- */
   printf("[interval MPCM]\n");
   {
      /* The CD block raises MPCM at each interval while the card is
         on, which INIT with CR2 bit 0 set does on an authenticated card
         and INIT without it undoes. */
      const int64_t frame_ntsc = ((int64_t)((11289600ULL * 1001) / 30000)) << 32;

      expect_true("MPEG_Init with a ROM", MPEG_Init(TEST_ROM));
      MPEG_Auth();
      expect_true("authenticated", MPEG_GetAuth() != 0);

      (void)MPEG_TakePendingHIRQ();
      MPEG_Update(frame_ntsc);
      expect_eq("no MPCM at an interval before INIT",
                MPEG_TakePendingHIRQ() & MPEG_HIRQ_MPCM, 0);

      Cmd(MPEG_CMD_INIT, 0, 0x0001, 0, 0);
      MPEG_Update(frame_ntsc);
      expect_eq("MPCM at an interval once the card is on",
                MPEG_TakePendingHIRQ() & MPEG_HIRQ_MPCM, MPEG_HIRQ_MPCM);
      MPEG_Update(frame_ntsc);
      expect_eq("MPCM at the next interval",
                MPEG_TakePendingHIRQ() & MPEG_HIRQ_MPCM, MPEG_HIRQ_MPCM);

      Cmd(MPEG_CMD_INIT, 0, 0x0000, 0, 0);
      MPEG_Update(frame_ntsc);
      expect_eq("no MPCM at an interval once the card is off",
                MPEG_TakePendingHIRQ() & MPEG_HIRQ_MPCM, 0);
   }

   /* --- 16f. A stopped part switched to the next connection -------- */
   printf("[switch from stopped]\n");
   {
      /* A stopped part switched onto a registered connection prepares
         as a newly connected one does: two sectors end preparation 1,
         whatever the part counted before it stopped.  The clear mode
         is the one that leaves the frame buffers alone. */
      static uint8_t es[2324];

      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_CONNECTION, MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x01,
          MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x07);
      MPEG_FeedSector(es, sizeof(es), 0x00, 0x07);
      MPEG_FeedSector(es, sizeof(es), 0x00, 0x07);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("two sectors end video preparation 1", Out[0] & 0x07, MPEG_ASTV_PRE2);

      Cmd(MPEG_CMD_CHANGE_CONN, 0,
          (MPEG_COF_ABT << 8) | MPEG_COF_ABT,
          (MPEG_CLA_ON << 8) | MPEG_CLV_VBV, 0);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("abort stops the video", Out[0] & 0x07, MPEG_ASTV_STOP);
      expect_eq("abort stops the audio", Out[0] & 0x70, MPEG_ASTA_STOP);

      Cmd(MPEG_CMD_SET_CONNECTION, MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x02,
          0x0100 | MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x08);
      Cmd(MPEG_CMD_CHANGE_CONN, 0,
          (MPEG_COF_CHG << 8) | MPEG_COF_CHG,
          (MPEG_CLA_OFF << 8) | MPEG_CLV_VBV, 0);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("the switch prepares the video", Out[0] & 0x07, MPEG_ASTV_PRE1);
      expect_eq("the switch prepares the audio", Out[0] & 0x70, MPEG_ASTV_PRE1 << 4);

      MPEG_FeedSector(es, sizeof(es), 0x00, 0x08);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("one sector leaves the video in preparation 1",
                Out[0] & 0x07, MPEG_ASTV_PRE1);

      MPEG_FeedSector(es, sizeof(es), 0x00, 0x08);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("the second ends video preparation 1",
                Out[0] & 0x07, MPEG_ASTV_PRE2);
   }

   /* --- 16g. Audio status of a new connection --------------------- */
   printf("[new audio connection status]\n");
   {
      /* A new audio connection starts on an empty input and says so,
         whatever the stream before it left in the status.  The stream
         is Layer II frames with no bits allocated: 160 kbit/s at
         44.1 kHz, 522 bytes each. */
      static uint8_t es[4 * 522];
      unsigned i;

      for(i = 0; i < 4; i++)
      {
         es[i * 522 + 0] = 0xFF;
         es[i * 522 + 1] = 0xFD;
         es[i * 522 + 2] = 0x90;
      }

      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_CONNECTION, MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x01,
          0x0080, 0x0000);

      for(i = 0; i < 6; i++)
      {
         MPEG_FeedSector(es, sizeof(es), 0x00, 0x01);
         MPEG_RunFrame();
      }

      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_true("decoding audio", (Out[2] & MPEG_STA_DEC) != 0);
      expect_eq  ("decoding: not flagged empty", Out[2] & MPEG_STA_BEMPTY, 0);

      Cmd(MPEG_CMD_CHANGE_CONN, 0, (MPEG_COF_ABT << 8) | 0xFF,
          (MPEG_CLA_OFF << 8) | 0xFF, 0);
      Cmd(MPEG_CMD_SET_CONNECTION, MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x02,
          0x0080, 0x0000);
      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("the new connection reports an empty input",
                Out[2] & MPEG_STA_BEMPTY, MPEG_STA_BEMPTY);
   }

   /* --- 16j. Sectors go to the stream of their partition --------- */
   printf("[partition routing]\n");
   {
      /* A sector feeds only the streams connected to the partition it
         came from, on either layer. */
      static uint8_t es[2324];
      static uint8_t ps[8192];
      size_t len;

      memset(es, 0x5A, sizeof(es));

      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_CONNECTION, MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x01,
          MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x07);

      MPEG_FeedSector(es, sizeof(es), 0x00, 0x01);
      expect_eq("audio partition: into the audio buffer", MPEG_GetESFill(false), sizeof(es));
      expect_eq("audio partition: nothing into the video buffer", MPEG_GetESFill(true), 0);

      MPEG_FeedSector(es, sizeof(es), 0x00, 0x07);
      expect_eq("video partition: into the video buffer", MPEG_GetESFill(true), sizeof(es));
      expect_eq("video partition: nothing more into the audio buffer",
                MPEG_GetESFill(false), sizeof(es));

      /* A Program Stream on the audio's partition feeds only audio. */
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_STREAM, 0x0000, 0xFF00, 0x0000, 0xFF00);
      Cmd(MPEG_CMD_SET_CONNECTION, MPEG_CMOD_DEL, 0x0001,
          MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x07);

      len = build_ps(ps, sizeof(ps));
      MPEG_FeedSector(ps, (uint32_t)len, 0x00, 0x01);
      expect_eq("system layer: audio demultiplexed", MPEG_GetESFill(false), PS_AUDIO_BYTES);
      expect_eq("system layer: no video from the audio's partition",
                MPEG_GetESFill(true), 0);
   }

   /* --- 16k. Audio held for a picture that never comes ----------- */
   printf("[audio sync lapse]\n");
   {
      /* Synchronous playback holds audio for the first picture.  Video
         that never gets one, here a stream with no sequence header,
         holds it for MPEG_SYNC_WAIT picture periods and no longer. */
      static uint8_t aes[4 * 522];
      static uint8_t ves[2324];
      static int16_t pcm[4 * 1152 * 2];
      unsigned n, heard_at = 0;

      memset(aes, 0, sizeof(aes));
      for(n = 0; n < 4; n++)
      {
         aes[n * 522 + 0] = 0xFF;
         aes[n * 522 + 1] = 0xFD;
         aes[n * 522 + 2] = 0x90;
      }
      memset(ves, 0x5A, sizeof(ves));

      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_CONNECTION, MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x01,
          MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x07);

      for(n = 0; n < 3; n++)
      {
         MPEG_FeedSector(aes, sizeof(aes), 0x00, 0x01);
         MPEG_FeedSector(ves, sizeof(ves), 0x00, 0x07);
      }

      Cmd(MPEG_CMD_GET_STATUS, 0, 0, 0, 0);
      expect_eq("audio ready to start", Out[0] & 0x70, MPEG_ASTV_TRNS << 4);

      for(n = 1; n <= 200 && !heard_at; n++)
      {
         MPEG_RunFrame();
         if(MPEG_ReadAudio(pcm, 4 * 1152))
            heard_at = n;
      }

      expect_true("no audio while the first picture may still come", heard_at > 100);
      expect_true("audio once the wait lapses", heard_at && heard_at <= 130);
   }

   /* --- 16l. Video buffer at a switch that clears nothing ---------- */
   printf("[switch without a clear]\n");
   {
      /* CDC_PARA_NOCHG as the video clear mode leaves the video buffer
         as it is; a clear mode empties it. */
      static uint8_t ves[2324];

      memset(ves, 0x5A, sizeof(ves));

      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0080, 0x0000,
          MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x07);
      MPEG_FeedSector(ves, sizeof(ves), 0x00, 0x07);
      expect_eq("video buffered", MPEG_GetESFill(true), sizeof(ves));

      Cmd(MPEG_CMD_CHANGE_CONN, 0, 0xFFFF, (MPEG_CLA_OFF << 8) | MPEG_NOCHG8, 0);
      expect_eq("no clear keeps the video buffer", MPEG_GetESFill(true), sizeof(ves));

      Cmd(MPEG_CMD_CHANGE_CONN, 0, 0xFFFF, (MPEG_CLA_OFF << 8) | MPEG_CLV_VBV, 0);
      expect_eq("a clear empties it", MPEG_GetESFill(true), 0);
   }

   /* --- 16m. Pictures from the video buffer ---------------------- */
   printf("[pictures from the video buffer]\n");
   {
      /* An elementary stream that goes round the video buffer more than
         once: the pictures shown are the stream's, every one and in
         order, those whose bytes the buffer's end splits too.  A picture
         VDP2 latches every fifth stays as it was while the card decodes
         on, and so does the last one latched through pictures of another
         size. */
      enum { REPS = 260 };
      static const uint8_t seq_end[4] = { 0x00, 0x00, 0x01, 0xB7 };
      static uint32_t want[REPS * 8 + 8];
      static uint8_t sec[2324];
      rmpeg1_video_t *ref = rmpeg1_video_init();
      rmpeg1_video_frame_t f;
      const size_t total = REPS * sizeof(VideoES);
      size_t fed = 0, k;
      unsigned nwant = 0, ngot = 0, bad = 0, idle = 0, i, moved = 0;
      bool ended = false;
      const uint8_t *lat = NULL;
      uint32_t lat_pitch = 0, lat_w = 0, lat_h = 0, lat_hash = 0;

      expect_true("reference decoder", ref != NULL);

      for(i = 0; ref && i < REPS; i++)
      {
         size_t at = 0;

         while(at < sizeof(VideoES))
         {
            at += rmpeg1_video_write(ref, VideoES + at, sizeof(VideoES) - at);
            while(rmpeg1_video_decode(ref, &f) && nwant < REPS * 8 + 8)
               want[nwant++] = luma_hash(f.y, f.y_stride, f.width, f.height);
         }
      }
      if(ref)
      {
         rmpeg1_video_flush(ref);
         while(rmpeg1_video_decode(ref, &f) && nwant < REPS * 8 + 8)
            want[nwant++] = luma_hash(f.y, f.y_stride, f.width, f.height);
         rmpeg1_video_free(ref);
      }
      expect_eq("every picture of the stream decoded", nwant, REPS * 8);

      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0080, 0x0000,
          MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x07);

      while(ngot < nwant && idle < 64)
      {
         while(fed < total && MPEG_WantsSector(0x07))
         {
            k = total - fed < sizeof(sec) ? total - fed : sizeof(sec);
            for(i = 0; i < k; i++)
               sec[i] = VideoES[(fed + i) % sizeof(VideoES)];
            MPEG_FeedSector(sec, (uint32_t)k, 0x00, 0x07);
            fed += k;
         }

         /* The sequence end lets the last picture out. */
         if(fed == total && !ended)
         {
            MPEG_FeedSector(seq_end, sizeof(seq_end), 0x00, 0x07);
            ended = true;
         }

         if(MPEG_RunFrame())
         {
            uint32_t w = 0, h = 0, pitch = 0;
            const uint8_t *y = MPEG_GetFrameLuma(&pitch);

            MPEG_GetFrame(&w, &h);
            if(!y || luma_hash(y, pitch, w, h) != want[ngot])
               bad++;
            ngot++;
            idle = 0;

            if(lat && luma_hash(lat, lat_pitch, lat_w, lat_h) != lat_hash)
               moved++;
            if(!(ngot % 5))
            {
               (void)MPEG_LatchFrame(&lat, &lat_pitch, &lat_w, &lat_h);
               lat_hash = lat ? luma_hash(lat, lat_pitch, lat_w, lat_h) : 0;
            }
         }
         else
            idle++;
      }

      expect_true("the stream goes round the buffer", total > 256 * 1024);
      expect_eq("every picture shown", ngot, nwant);
      expect_eq("each the stream's picture", bad, 0);
      expect_eq("the latched picture as it was, decoding on", moved, 0);

      /* The same pictures half as wide make the decoder's planes again. */
      (void)MPEG_LatchFrame(&lat, &lat_pitch, &lat_w, &lat_h);
      lat_hash = lat ? luma_hash(lat, lat_pitch, lat_w, lat_h) : 0;
      expect_true("a picture latched", lat != NULL);
      MPEG_Reset(true);
      Cmd(MPEG_CMD_SET_CONNECTION, 0x0080, 0x0000,
          MPEG_CMOD_DEL, (MPEG_LAY_ES << 8) | 0x07);
      for(i = 0; i < 40; i++)
      {
         memcpy(sec, VideoES, sizeof(VideoES));
         sec[4] = (uint8_t)(sec[4] >> 1);
         MPEG_FeedSector(sec, sizeof(VideoES), 0x00, 0x07);
         (void)MPEG_RunFrame();
      }
      {
         uint32_t w = 0, h = 0;
         expect_true("pictures of the new size",
                     MPEG_GetFrame(&w, &h) != NULL && w == lat_w / 2);
      }
      expect_true("the latched picture as it was, a size later",
                  lat && luma_hash(lat, lat_pitch, lat_w, lat_h) == lat_hash);
      (void)MPEG_LatchFrame(&lat, &lat_pitch, &lat_w, &lat_h);
   }

   /* --- 16i. Decoded audio in the ring ---------------------------- */
   printf("[audio ring]\n");
   {
      /* What the card's ring gives is the stream's decode, sample for
         sample, through several laps of the ring, stereo and mono.  The
         stream is Layer II frames of arbitrary scale factors and
         samples: 160 kbit/s at 44.1 kHz, 522 bytes each. */
      enum { NFR = 64, FRSZ = 522, MAXF = NFR * 1152 };
      static uint8_t es[NFR * FRSZ];
      static int16_t ref[MAXF * 2];
      static int16_t got[MAXF * 2];
      static int16_t one[1152 * 2];
      unsigned pass;

      for(pass = 0; pass < 2; pass++)
      {
         rmp3_stream_t *rs = rmp3_stream_new();
         uint32_t seed = 0x1234567 + pass;
         size_t nref = 0, ngot = 0, pos = 0, in_pos = 0;
         unsigned ch = 0, rate = 0, idle = 0;
         size_t i;

         /* Bits are allocated to the lowest subbands only, so a frame
            holds all it codes; what follows the allocation is arbitrary,
            short of a sync pattern. */
         memset(es, 0, sizeof(es));

         for(i = 0; i < sizeof(es); i++)
         {
            const size_t o = i % FRSZ;

            seed = seed * 1664525 + 1013904223;

            if(o >= 28 && o < 300)
               es[i] = (uint8_t)(seed >> 24) & 0x7F;
         }

         for(i = 0; i < NFR; i++)
         {
            es[i * FRSZ + 0] = 0xFF;
            es[i * FRSZ + 1] = 0xFD;
            es[i * FRSZ + 2] = 0x90;
            es[i * FRSZ + 3] = pass ? 0xC0 : 0x00;
            es[i * FRSZ + 4] = 0x33;
            es[i * FRSZ + 5] = 0x33;
         }

         /* The reference: the same bytes through a decoder of the
            test's own. */
         expect_true("reference decoder", rs != NULL);
         if(!rs)
            break;

         rmp3_stream_set_eof(rs);
         for(;;)
         {
            size_t rd = 0, wr = 0, k;
            int    st;

            rmp3_stream_set_in(rs, es + in_pos, sizeof(es) - in_pos);
            rmp3_stream_set_out_s16(rs, one, 1152);
            st = rmp3_stream_process(rs, &rd, &wr);
            in_pos += rd;

            rmp3_stream_info(rs, &ch, &rate);

            for(k = 0; k < wr && nref < MAXF; k++, nref++)
            {
               ref[nref * 2 + 0] = (ch >= 2) ? one[k * 2 + 0] : one[k];
               ref[nref * 2 + 1] = (ch >= 2) ? one[k * 2 + 1] : one[k];
            }

            if(st != RMP3_STREAM_OK || (!rd && !wr))
               break;
         }
         rmp3_stream_free(rs);

         expect_eq  (pass ? "mono stream" : "stereo stream", ch, pass ? 1 : 2);
         expect_true("the reference laps the ring", nref > 2 * 22050);

         MPEG_Reset(true);
         Cmd(MPEG_CMD_SET_CONNECTION, MPEG_CMOD_EOR | MPEG_CMOD_DEL,
             (MPEG_LAY_ES << 8) | 0x01, 0x0080, 0x0000);

         while(idle < 4 && ngot < MAXF)
         {
            uint32_t n;

            if(pos < sizeof(es))
            {
               size_t chunk = sizeof(es) - pos;

               if(chunk > 2324)
                  chunk = 2324;

               /* The last sector ends the record, so the card decodes
                  the stream's tail too. */
               MPEG_FeedSector(es + pos, (uint32_t)chunk,
                               (pos + chunk == sizeof(es)) ? 0x01 : 0x00, 0x01);
               pos += chunk;
            }

            MPEG_RunFrame();

            n = MPEG_ReadAudio(got + ngot * 2, (uint32_t)(MAXF - ngot));
            ngot += n;
            idle  = (n || pos < sizeof(es)) ? 0 : idle + 1;
         }

         expect_eq("the card decodes the whole stream", ngot, nref);
         expect_true(pass ? "mono: the ring gives the decode"
                          : "stereo: the ring gives the decode",
                     ngot && !memcmp(got, ref, ngot * 2 * sizeof(int16_t)));

         {
            size_t nz = 0;

            for(i = 0; i < ngot * 2; i++)
               nz += got[i] != 0;

            expect_true("the decode is not silence", nz > ngot);
         }
      }
   }

   /* --- 16h. Card on state across a state load -------------------- */
   printf("[card on after a load]\n");
   {
      /* A state that carries no on state loads with the card off,
         whatever the card was before the load.  The harness's
         MDFNSS_StateAction() restores nothing, as such a state does. */
      const int64_t frame_ntsc = ((int64_t)((11289600ULL * 1001) / 30000)) << 32;

      expect_true("MPEG_Init with a ROM", MPEG_Init(TEST_ROM));
      MPEG_Auth();
      Cmd(MPEG_CMD_INIT, 0, 0x0001, 0, 0);
      MPEG_Update(frame_ntsc);
      expect_eq("on before the load",
                MPEG_TakePendingHIRQ() & MPEG_HIRQ_MPCM, MPEG_HIRQ_MPCM);

      MPEG_StateAction(NULL, 1, false);
      (void)MPEG_TakePendingHIRQ();
      MPEG_Update(frame_ntsc);
      expect_eq("off after a load that does not say",
                MPEG_TakePendingHIRQ() & MPEG_HIRQ_MPCM, 0);
   }

   /* --- 17. Double init must not leak ----------------------------- */
   printf("[double init]\n");
   expect_true("re-init", MPEG_Init(NULL));
   expect_true("still present", MPEG_IsPresent());

   MPEG_Kill();
   expect_true("absent after kill", !MPEG_IsPresent());
   MPEG_Kill();  /* idempotent */

   printf("\n%d checks, %d failures\n", checks, failures);
   return failures ? 1 : 0;
}
