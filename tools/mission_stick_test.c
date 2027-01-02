/* The Mission Stick and Dual Mission Sticks, from input.c's block to the
 * bytes the SMPC reads off them.
 *   sh tools/mission_stick_test.sh */
#include "../mednafen/ss/smpc_iodevice.c"
#include "../input_mission.h"

MDFNGI *MDFNGameInfo;
int setting_gun_crosshair;

int MDFNSS_StateAction(void *st, int load, int data_only, SFORMAT *sf, const char *name, bool optional)
{
	return 1;
}

static int failed;

/* The report's nibbles, as the BIOS clocks them out: TH low, TR toggled. */
static void report(IODevice *dev, uint8_t *nib, unsigned count)
{
	unsigned i;

	dev->vt->UpdateBus( dev, 0, 0x60, 0x60 );
	for ( i = 0; i < count; ++i )
		nib[ i ] = dev->vt->UpdateBus( dev, 0, ( i & 1 ) ? 0x20 : 0x00, 0x60 ) & 0xf;
}

/* Values are libretro's: Y positive is down, so a stick pushed up is negative. */
static void check(const char *what, bool dual, unsigned stick, int x, int y, int throttle,
		unsigned dpad, unsigned ax, unsigned ay, unsigned at)
{
	IODevice *dev        = IODevice_Mission_Create( dual );
	const unsigned count = dual ? 22 : 14;
	const unsigned first = stick ? 14 : 6;  /* two empty nibbles part the sticks */
	const unsigned other = stick ? 6 : 14;
	uint8_t data[ 32 ];
	uint8_t n[ 22 ];
	unsigned got[ 4 ];
	unsigned i;
	int bad;

	memset( data, 0, sizeof( data ) );
	mission_put_stick( data, 0, 0, 0, 0 );
	mission_put_stick( data, 1, 0, 0, 0 );
	mission_put_stick( data, stick, x, y, throttle );
	dev->vt->Power( dev );
	dev->vt->UpdateInput( dev, data, 0 );
	report( dev, n, count );    /* the D-pad's nibble lags the stick by a report */
	report( dev, n, count );
	got[ 0 ] = n[ 2 ] ^ 0xf;
	got[ 1 ] = ( n[ first ] << 4 ) | n[ first + 1 ];
	got[ 2 ] = ( n[ first + 2 ] << 4 ) | n[ first + 3 ];
	got[ 3 ] = ( n[ first + 4 ] << 4 ) | n[ first + 5 ];
	bad = n[ 1 ] != ( dual ? 0x9 : 0x5 ) || got[ 0 ] != dpad || got[ 1 ] != ax || got[ 2 ] != ay || got[ 3 ] != at;
	/* the stick left alone stays at rest */
	for ( i = 0; dual && i < 6; i += 2 )
		bad |= n[ other + i ] != 0x8 || n[ other + i + 1 ] != 0x0;
	if ( bad )
	{
		printf( "FAIL %s: id %x dpad %x axes %02x %02x %02x\n", what, n[ 1 ], got[ 0 ], got[ 1 ], got[ 2 ], got[ 3 ] );
		failed = 1;
	}
	else
		printf( "ok   %s\n", what );
	free( dev );
}

int main(void)
{
	check( "at rest",            false, 0, 0,      0,      0,      0x0, 0x80, 0x80, 0x80 );
	check( "left",               false, 0, -32767, 0,      0,      0x4, 0x00, 0x80, 0x80 );
	check( "right",              false, 0, 32767,  0,      0,      0x8, 0xff, 0x80, 0x80 );
	check( "up",                 false, 0, 0,      -32767, 0,      0x1, 0x80, 0x00, 0x80 );
	check( "down",               false, 0, 0,      32767,  0,      0x2, 0x80, 0xff, 0x80 );
	check( "throttle up",        false, 0, 0,      0,      -32767, 0x0, 0x80, 0x80, 0xff );
	check( "throttle down",      false, 0, 0,      0,      32767,  0x0, 0x80, 0x80, 0x00 );
	check( "out of range",       false, 0, -40000, 40000,  -32768, 0x6, 0x00, 0xff, 0xff );
	check( "dual at rest",       true,  0, 0,      0,      0,      0x0, 0x80, 0x80, 0x80 );
	check( "dual first left",    true,  0, -32767, 0,      0,      0x4, 0x00, 0x80, 0x80 );
	check( "dual first down",    true,  0, 0,      32767,  0,      0x2, 0x80, 0xff, 0x80 );
	/* only the first stick drives the D-pad */
	check( "dual second right",  true,  1, 32767,  0,      0,      0x0, 0xff, 0x80, 0x80 );
	check( "dual second up",     true,  1, 0,      -32767, 0,      0x0, 0x80, 0x00, 0x80 );
	check( "dual second throttle", true, 1, 0,     0,      -32767, 0x0, 0x80, 0x80, 0xff );
	return failed;
}
