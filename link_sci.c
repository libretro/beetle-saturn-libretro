/* A Saturn Link Cable carried by the frontend's link bus
 * (RETRO_ENVIRONMENT_GET_LINK_INTERFACE), wire "saturn-sci".
 *
 * The cable joins the two consoles' Communication Connectors, which carry the
 * serial port of each SH-2. What crosses here is bytes: a byte is stamped
 * with the moment it finishes arriving and lands when this console's clock
 * gets there, so when it lands depends on emulated time alone.
 *
 * Clocked mode has an extra half. The end driving SCK shifts the other end's
 * transmit register in while shifting its own out, so it needs to know what
 * the other end had LOADED at that instant. Each end therefore announces its
 * loaded byte (a HOLD) as it loads it, and the clocking end takes the latest
 * one that has landed by the transfer. The bus never grants a console past
 * the other's promise, so by the time the clocking end reaches tick T every
 * HOLD stamped before T is on the bus, and the far end applies the same rule
 * when the clock arrives: the two never disagree about a byte.
 *
 * Messages stay on the bus until they land. After each advance the head of
 * the port's queue is peeked, and a message is taken only at its landing
 * tick, so the core keeps no queue of its own: what is in flight is the bus's,
 * and saved with the session.
 *
 * The clock is the master clock (SS_LinkClock), and every retro_run spans
 * SS_LinkFrameSpan() ticks of it. retro_run starts with the frame-start
 * advance (link_sci_frame_begin) and ends with the frame-end publish
 * (link_sci_frame_end); in between the master SH-2 meets the bus on its
 * FRT/WDT deadline (sl_drv_poll).
 *
 * An attached port with nothing cabled bounds nobody and carries nothing,
 * and the SCI behaves as a console with an empty socket.
 *
 * Payload, 12 bytes, sent to every peer:
 *   0 type (1 BYTE, 2 HOLD)  1 sender's bus index  2 cpu  3 value
 *   4 flags (bit 0 SYNC, bit 1 ARMED)  5 SMR frame bits  6-7 zero
 *   8-11 one bit's time in master cycles, little-endian
 * BYTE is a byte off a TxD, stamped when it finishes arriving; HOLD is what
 * an end on an external clock has loaded, stamped when it loaded it. */

#include <string.h>

#include "link_sci.h"
#include "mednafen/ss/sci_link.h"

#define SL_PROTOCOL RETRO_LINK_PROTOCOL_SATURN_SCI

enum
{
   SL_BYTE = 1,
   SL_HOLD
};

enum
{
   SL_FLAG_SYNC  = 1,
   SL_FLAG_ARMED = 2
};

#define SL_MSG_SIZE 12

/* Rendezvous intervals, as fractions of a second of emulated time.
 *
 * IDLE is for a port with nothing on the other end. CABLED is the ceiling
 * once a partner is there, and it is a latency bound: a promise, once
 * published, cannot be taken back, so the first byte a game sends after a
 * quiet spell is stamped no earlier than the promise made DURING the quiet
 * spell. At two thousand a second that was half a millisecond, and Daytona
 * USA's hello arrived four byte-times late and was answered into a handshake
 * that never finished. While a wired SH-2 has its port enabled the interval
 * is one frame of the fastest port instead, floored at BUSY_MAX so a port set
 * to a rate no game uses cannot make the consoles do nothing but meet. */
#define SL_IDLE_HZ     2000
#define SL_CABLED_HZ   20000
#define SL_BUSY_MAX_HZ 400000

/* Which SH-2s the cable wires, a bit per CPU: the SLAVE only.
 *
 * The Communication Connector carries both SH-2s' serial lines, but crossing
 * the master's as well cannot be what the cable does. Every Saturn disc boots
 * through a Sega library routine that puts the MASTER SH-2's port in clocked
 * mode, sends a four-byte probe (80 11 3B 74) and listens for an answer; with
 * the master lines crossed, two cabled consoles answer each other's probe on
 * time and both boot into waiting for a development host that is not there.
 * Real consoles boot with the cable in, and the link games measured
 * (Steeldom, GunGriffon II, Daytona USA CCE) talk on the slave SH-2's port. */
#define SL_WIRED 0x2u
#define SL_IS_WIRED(cpu) ((SL_WIRED >> ((cpu) & 1)) & 1u)

#define SL_UNBOUNDED RETRO_LINK_UNBOUNDED

struct sl_hold
{
   bool     armed;
   uint8_t  value;
   uint64_t tick;
};

static struct retro_link_interface sl_link;
static retro_link_port_t *sl_handle;
static bool sl_attached;
static bool sl_in_frame;

static int      sl_self_id;
static unsigned sl_peers;

static uint64_t sl_rate;
static uint64_t sl_safe;           /* the highest promise published */
static uint64_t sl_granted;        /* the latest grant, or SL_UNBOUNDED */
static uint64_t sl_frame_end;      /* this retro_run's frame-end tick */
static uint64_t sl_last_stamp[2];  /* per SH-2: a wire carries one byte at a time */
static uint32_t sl_last_span[2];

/* What the other console has armed, as far as this one may know by now. */
static struct sl_hold sl_peer_hold[2];
/* What this console armed, and the tick the other end can first see it. */
static struct sl_hold sl_my_hold[2];
/* A reset took back an armed byte: a bit per CPU, told at the next frame
 * start, as retro_reset may not send. */
static uint8_t sl_disarm;

static void sl_put32(uint8_t *p, uint32_t v)
{
   p[0] = (uint8_t)v;
   p[1] = (uint8_t)(v >> 8);
   p[2] = (uint8_t)(v >> 16);
   p[3] = (uint8_t)(v >> 24);
}

static uint32_t sl_get32(const uint8_t *p)
{
   return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16)
        | ((uint32_t)p[3] << 24);
}

static uint64_t sl_stamp_floor(uint64_t tick)
{
   return tick < sl_safe ? sl_safe : tick;
}

static bool sl_cabled(void)
{
   return sl_attached && sl_in_frame && sl_peers >= 2;
}

static void sl_send(uint64_t tick, uint8_t type, unsigned cpu, uint8_t value,
      uint8_t flags, const ss_sci_format *fmt)
{
   uint8_t msg[SL_MSG_SIZE];

   memset(msg, 0, sizeof(msg));
   msg[0] = type;
   msg[1] = (uint8_t)sl_self_id;
   msg[2] = (uint8_t)cpu;
   msg[3] = value;
   msg[4] = flags;
   if (fmt)
   {
      msg[5] = fmt->frame;
      sl_put32(msg + 8, fmt->bit_master);
   }
   sl_link.send_msg(sl_handle, tick, RETRO_LINK_BROADCAST, msg, sizeof(msg));
}

/* Tell a freshly cabled peer what this end is holding: a HOLD sent before
 * the cable existed went nowhere. */
static void sl_reannounce(void)
{
   unsigned cpu;

   for (cpu = 0; cpu < 2; cpu++)
   {
      if (!sl_my_hold[cpu].armed)
         continue;
      sl_my_hold[cpu].tick = sl_safe;
      sl_send(sl_safe, SL_HOLD, cpu, sl_my_hold[cpu].value,
            SL_FLAG_SYNC | SL_FLAG_ARMED, NULL);
   }
}

static void sl_read_peers(void)
{
   unsigned count = 0;
   int id         = sl_link.peers(sl_handle, &count);

   if (id < 0 || count > 2)
   {
      sl_self_id = 0;
      sl_peers   = 0;
   }
   else
   {
      sl_self_id = id;
      sl_peers   = count;
   }
}

static void sl_refresh_peers(void)
{
   unsigned was = sl_peers;

   sl_read_peers();
   if (sl_peers == was)
      return;

   /* Whatever this end knew of the other came from a bus that is gone. */
   memset(sl_peer_hold, 0, sizeof(sl_peer_hold));
   if (sl_peers >= 2)
      sl_reannounce();
}

static void sl_apply(uint64_t tick, uint8_t type, unsigned cpu, uint8_t value,
      uint8_t flags, const ss_sci_format *fmt)
{
   if (type == SL_HOLD)
   {
      sl_peer_hold[cpu].armed = (flags & SL_FLAG_ARMED) != 0;
      sl_peer_hold[cpu].value = value;
      sl_peer_hold[cpu].tick  = tick;
   }
   else
   {
      /* The peer clocked this end, if it drove SCK: did it see our HOLD? */
      bool seen = sl_my_hold[cpu].armed && sl_my_hold[cpu].tick <= tick;

      if (fmt->sync && seen)
         sl_my_hold[cpu].armed = false;
      SS_SCI_Receive(cpu, value, fmt, seen);
   }
}

/* What may have landed by `now`: never past the grant. The CPU overshoots
 * its rendezvous by an instruction, or a block under the JIT, and the slave
 * SH-2 runs a slice ahead of the master; a byte due past the grant may not
 * be on the bus yet. */
static uint64_t sl_visible(uint64_t now)
{
   return now > sl_granted ? sl_granted : now;
}

/* Land everything due by `now`, in the bus's order. */
static void sl_release(uint64_t now)
{
   if (!sl_attached || !sl_in_frame)
      return;

   now = sl_visible(now);
   for (;;)
   {
      uint64_t tick = 0;
      size_t len    = 0;
      const uint8_t *m = (const uint8_t*)sl_link.peek(sl_handle, &tick, NULL, &len);
      uint8_t type, cpu, value, flags;
      ss_sci_format fmt;

      if (!m || tick > now)
         return;

      type           = m[0];
      cpu            = m[2] & 1;
      value          = m[3];
      flags          = m[4];
      fmt.sync       = (m[4] & SL_FLAG_SYNC) != 0;
      fmt.frame      = m[5];
      fmt.bit_master = sl_get32(m + 8);
      /* taken before it is applied: applying it may send */
      sl_link.recv_msg(sl_handle, NULL, NULL, NULL, NULL);

      if (len == SL_MSG_SIZE && (type == SL_BYTE || type == SL_HOLD) && SL_IS_WIRED(cpu))
         sl_apply(tick, type, cpu, value, flags, &fmt);
   }
}

/* Publish `now` and a promise covering `request`, and wait for the grant.
 * The local tick never passes the latest grant: past it the CPU is finishing
 * an instruction, which counts as standing at the grant. */
static void sl_advance(uint64_t now, uint64_t request)
{
   uint32_t wake  = RETRO_LINK_WAKE_NONE;
   uint64_t local = sl_visible(now);
   uint64_t grant;

   if (request > sl_frame_end)
      request = sl_frame_end;
   if (request < local)
      request = local;
   if (sl_safe < request)
      sl_safe = request;

   grant = sl_link.advance(sl_handle, local, sl_safe, request, &wake);
   sl_granted = (wake & RETRO_LINK_WAKE_DETACHED) ? SL_UNBOUNDED : grant;
   if (wake & (RETRO_LINK_WAKE_TOPOLOGY | RETRO_LINK_WAKE_DETACHED))
      sl_refresh_peers();
}

/* -- the driver the SCI sees ---------------------------------------------- */

static void sl_drv_tx(unsigned cpu, uint8_t value, const ss_sci_format *fmt, int32_t ts)
{
   uint64_t land;
   /* A frame's length from SMR's shape bits: start, 7 or 8 data, parity,
    * 1 or 2 stop. */
   uint32_t bits = fmt->sync ? 8u : 1u + ((fmt->frame & 0x40) ? 7u : 8u)
         + ((fmt->frame & 0x20) ? 1u : 0u) + ((fmt->frame & 0x08) ? 2u : 1u);

   cpu &= 1;
   if (!sl_cabled() || !SL_IS_WIRED(cpu))
      return;

   land = sl_stamp_floor(SS_LinkClock(ts));
   /* Bytes leave a serial port a frame apart, and arrive that way, however
    * far the promise pushed the one before. */
   if (sl_last_span[cpu] && land < sl_last_stamp[cpu] + sl_last_span[cpu])
      land = sl_last_stamp[cpu] + sl_last_span[cpu];
   sl_last_stamp[cpu] = land;
   sl_last_span[cpu]  = fmt->bit_master * bits;

   sl_send(land, SL_BYTE, cpu, value, fmt->sync ? SL_FLAG_SYNC : 0, fmt);
}

static bool sl_drv_sample(unsigned cpu, uint8_t *value, int32_t ts)
{
   uint64_t now = SS_LinkClock(ts);
   struct sl_hold *h;

   cpu &= 1;
   if (!sl_cabled() || !SL_IS_WIRED(cpu))
      return false;

   sl_release(now);

   h = &sl_peer_hold[cpu];
   if (!h->armed || h->tick > sl_visible(now))
      return false;

   *value   = h->value;
   h->armed = false;   /* clocked out; the peer arms the next one itself */
   return true;
}

static void sl_drv_hold(unsigned cpu, uint8_t value, bool armed, int32_t ts)
{
   uint64_t tick = sl_stamp_floor(SS_LinkClock(ts));

   cpu &= 1;
   if (!SL_IS_WIRED(cpu))
      return;
   sl_my_hold[cpu].armed = armed;
   sl_my_hold[cpu].value = value;
   sl_my_hold[cpu].tick  = tick;

   if (sl_cabled())
      sl_send(tick, SL_HOLD, cpu, value,
            SL_FLAG_SYNC | (armed ? SL_FLAG_ARMED : 0), NULL);
}

static void sl_drv_sync(int32_t ts)
{
   sl_release(SS_LinkClock(ts));
}

static int32_t sl_drv_poll(int32_t ts)
{
   uint64_t now, grain, cycles, fastest, ceiling;
   int32_t div = SS_ClockDiv();

   if (!sl_attached)
      return 1 << 20;

   /* The promise is the lookahead every byte is announced with, so it may
    * not be longer than the fastest frame a wired port is set up for: a byte
    * starting now lands one frame from now, and it may not be stamped any
    * later than that. With the ports off the consoles only have to agree
    * nobody is talking. */
   fastest = SS_SCI_FastestFrameMaster(SL_WIRED);
   ceiling = sl_rate / (sl_peers >= 2 ? SL_CABLED_HZ : SL_IDLE_HZ);
   if (sl_peers >= 2 && fastest)
   {
      grain = fastest;
      if (grain < sl_rate / SL_BUSY_MAX_HZ)
         grain = sl_rate / SL_BUSY_MAX_HZ;
      if (grain > ceiling)
         grain = ceiling;
   }
   else
      grain = ceiling;
   if (grain < 1)
      grain = 1;

   /* Outside retro_run (the deadline kicked as the driver is installed)
    * there is nothing to meet: the frame-start advance does that. */
   if (sl_in_frame)
   {
      uint64_t tick = 0;

      now = SS_LinkClock(ts);
      sl_advance(now, now + grain);
      sl_release(now);

      /* Never run past the grant: that is what makes "everything the peer
       * stamped up to now is on the bus" true, which sampling relies on. */
      if (sl_granted != SL_UNBOUNDED && sl_granted > now && sl_granted - now < grain)
         grain = sl_granted - now;

      /* And wake for the next byte at the tick it is due, not at the next
       * rendezvous: releasing only there hands a receiver two bytes on the
       * same cycle, the second an overrun. */
      if (sl_link.peek(sl_handle, &tick, NULL, NULL) && tick > now && tick - now < grain)
         grain = tick - now;
   }

   cycles = (grain + (uint64_t)div - 1) / (uint64_t)div;
   if (cycles < 1)
      cycles = 1;
   if (cycles > (1u << 20))
      cycles = 1u << 20;
   return (int32_t)cycles;
}

static const ss_sci_driver sl_driver = {
   sl_drv_tx,
   sl_drv_sample,
   sl_drv_hold,
   sl_drv_sync,
   sl_drv_poll,
};

/* -- attach and detach ---------------------------------------------------- */

bool link_sci_attach(retro_environment_t environ_cb)
{
   static struct retro_link_port_info info;
   static const struct retro_link_port_info *ports[2];

   if (sl_attached || !environ_cb)
      return sl_attached;

   sl_rate = SS_LinkClockRate();
   if (!sl_rate)
      return false;

   memset(&info, 0, sizeof(info));
   info.port        = 0;
   info.protocol_id = SL_PROTOCOL;
   info.desc        = "Communication Connector";
   info.clock_rate  = sl_rate;
   info.max_ports   = 2;
   ports[0]         = &info;
   ports[1]         = NULL;

   memset(&sl_link, 0, sizeof(sl_link));
   sl_link.interface_version = RETRO_LINK_INTERFACE_VERSION;
   sl_link.ports             = ports;
   if (!environ_cb(RETRO_ENVIRONMENT_GET_LINK_INTERFACE, &sl_link))
      return false;

   sl_handle = sl_link.attach(0, SL_PROTOCOL, sl_rate);
   if (!sl_handle)
      return false;

   sl_attached = true;
   sl_in_frame = false;
   sl_self_id  = 0;
   sl_peers    = 0;
   sl_safe     = 0;
   sl_granted  = SL_UNBOUNDED;
   sl_disarm   = 0;
   memset(sl_last_stamp, 0, sizeof(sl_last_stamp));
   memset(sl_last_span, 0, sizeof(sl_last_span));
   memset(sl_peer_hold, 0, sizeof(sl_peer_hold));
   memset(sl_my_hold, 0, sizeof(sl_my_hold));

   SS_SCI_SetDriver(&sl_driver);
   return true;
}

void link_sci_detach(void)
{
   SS_SCI_SetDriver(NULL);

   if (sl_attached)
      sl_link.detach(sl_handle);
   sl_attached = false;
   sl_in_frame = false;
   sl_handle   = NULL;
   sl_peers    = 0;
   sl_granted  = SL_UNBOUNDED;
}

/* The console's reset button. Messages in flight stay on the bus and land
 * after it; only what this SCI had armed is gone. */
void link_sci_reset(void)
{
   unsigned cpu;

   for (cpu = 0; cpu < 2; cpu++)
   {
      if (sl_my_hold[cpu].armed)
         sl_disarm |= (uint8_t)(1u << cpu);
      sl_my_hold[cpu].armed = false;
   }
}

/* After a state load: the bus's membership is the session's, read again
 * without treating it as a change, since the state holds what this end knew
 * of its peer. */
void link_sci_loaded(void)
{
   if (sl_attached)
      sl_read_peers();
   sl_granted = SL_UNBOUNDED;
}

/* -- frame edges ---------------------------------------------------------- */

void link_sci_frame_begin(void)
{
   uint64_t edge;
   unsigned cpu;

   if (!sl_attached)
      return;

   edge         = SS_LinkFrameBase();
   sl_frame_end = edge + SS_LinkFrameSpan();
   sl_in_frame  = true;
   sl_granted   = SL_UNBOUNDED;
   if (sl_safe < edge)
      sl_safe = edge;

   /* The frame-start advance: the tick at the edge, asking for nothing. */
   sl_advance(edge, edge);

   for (cpu = 0; cpu < 2; cpu++)
   {
      if (!(sl_disarm & (1u << cpu)))
         continue;
      if (sl_peers >= 2)
         sl_send(sl_safe, SL_HOLD, cpu, 0, SL_FLAG_SYNC, NULL);
   }
   sl_disarm = 0;

   sl_release(edge);
   SS_SCI_KickPoll();
}

void link_sci_frame_end(void)
{
   uint32_t wake = RETRO_LINK_WAKE_NONE;

   if (!sl_attached)
      return;

   /* The frame-end publish, which asks for nothing and does not wait. */
   if (sl_safe < sl_frame_end)
      sl_safe = sl_frame_end;
   sl_link.advance(sl_handle, sl_frame_end, sl_safe, sl_frame_end, &wake);
   if (wake & (RETRO_LINK_WAKE_TOPOLOGY | RETRO_LINK_WAKE_DETACHED))
      sl_refresh_peers();
   sl_in_frame = false;
   sl_granted  = SL_UNBOUNDED;
}

/* -- the driver's state, in the savestate's LINK section ------------------ */

#define SL_STATE_MAGIC   0x4b4e4c53u /* "SLNK" */
#define SL_STATE_VERSION 2u

/* Packed by hand, little-endian, every byte written: padding left to chance
 * would make two identical states hash differently. */
struct sl_packer
{
   uint8_t *p;
   const uint8_t *q;
};

static void sl_w8(struct sl_packer *k, uint8_t v) { *k->p++ = v; }
static void sl_w32(struct sl_packer *k, uint32_t v) { sl_put32(k->p, v); k->p += 4; }
static void sl_w64(struct sl_packer *k, uint64_t v) { sl_w32(k, (uint32_t)v); sl_w32(k, (uint32_t)(v >> 32)); }
static uint8_t sl_r8(struct sl_packer *k) { return *k->q++; }
static uint32_t sl_r32(struct sl_packer *k) { uint32_t v = sl_get32(k->q); k->q += 4; return v; }
static uint64_t sl_r64(struct sl_packer *k) { uint64_t lo = sl_r32(k); return lo | ((uint64_t)sl_r32(k) << 32); }

/* 4 + 4 + 8 + 2 * 12 + 4 * 10 + 1 */
typedef char sl_state_fits[(81 <= SS_LINK_STATE_BYTES) ? 1 : -1];

static void sl_w_hold(struct sl_packer *k, const struct sl_hold *h)
{
   sl_w8(k, h->armed ? 1 : 0);
   sl_w8(k, h->value);
   sl_w64(k, h->tick);
}

static void sl_r_hold(struct sl_packer *k, struct sl_hold *h)
{
   h->armed = sl_r8(k) != 0;
   h->value = sl_r8(k);
   h->tick  = sl_r64(k);
}

void SS_LinkDriverStateSave(uint8_t *blob)
{
   struct sl_packer k;
   unsigned i;

   k.p = blob;
   k.q = NULL;
   sl_w32(&k, SL_STATE_MAGIC);
   sl_w32(&k, SL_STATE_VERSION);
   sl_w64(&k, sl_safe);
   for (i = 0; i < 2; i++)
   {
      sl_w64(&k, sl_last_stamp[i]);
      sl_w32(&k, sl_last_span[i]);
   }
   for (i = 0; i < 2; i++)
      sl_w_hold(&k, &sl_peer_hold[i]);
   for (i = 0; i < 2; i++)
      sl_w_hold(&k, &sl_my_hold[i]);
   sl_w8(&k, sl_disarm);
}

bool SS_LinkDriverStateLoad(const uint8_t *blob)
{
   struct sl_packer k;
   unsigned i;

   k.p = NULL;
   k.q = blob;
   if (sl_r32(&k) != SL_STATE_MAGIC || sl_r32(&k) != SL_STATE_VERSION)
      return false;
   sl_safe = sl_r64(&k);
   for (i = 0; i < 2; i++)
   {
      sl_last_stamp[i] = sl_r64(&k);
      sl_last_span[i]  = sl_r32(&k);
   }
   for (i = 0; i < 2; i++)
      sl_r_hold(&k, &sl_peer_hold[i]);
   for (i = 0; i < 2; i++)
      sl_r_hold(&k, &sl_my_hold[i]);
   sl_disarm = sl_r8(&k);
   return true;
}
