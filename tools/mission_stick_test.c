/* The Mission Stick from input.c's block to the bytes the SMPC reads off it.
 *   gcc -std=gnu99 -I. -Ilibretro-common/include -Imednafen -o mission_stick_test tools/mission_stick_test.c && ./mission_stick_test */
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

static void check(const char *what, int x, int y, int throttle, unsigned dpad, unsigned ax, unsigned ay, unsigned at)
{
	IODevice *dev = IODevice_Mission_Create( false );
	uint8_t data[ 32 ];
	uint8_t n[ 14 ];
	unsigned got[ 4 ];

	memset( data, 0, sizeof( data ) );
	mission_put_stick( data, 0, x, y, throttle );
	dev->vt->Power( dev );
	dev->vt->UpdateInput( dev, data, 0 );
	report( dev, n, 14 );       /* the D-pad's nibble lags the stick by a report */
	report( dev, n, 14 );
	got[ 0 ] = n[ 2 ] ^ 0xf;
	got[ 1 ] = ( n[ 6 ] << 4 ) | n[ 7 ];
	got[ 2 ] = ( n[ 8 ] << 4 ) | n[ 9 ];
	got[ 3 ] = ( n[ 10 ] << 4 ) | n[ 11 ];
	if ( n[ 1 ] != 0x5 || got[ 0 ] != dpad || got[ 1 ] != ax || got[ 2 ] != ay || got[ 3 ] != at )
	{
		printf( "FAIL %s: id %x dpad %x axes %02x %02x %02x\n", what, n[ 1 ], got[ 0 ], got[ 1 ], got[ 2 ], got[ 3 ] );
		failed = 1;
	}
	else
		printf( "ok   %s\n", what );
}

int main(void)
{
	check( "at rest",       0,      0,      0,      0x0, 0x80, 0x80, 0x80 );
	check( "left",          -32767, 0,      0,      0x4, 0x00, 0x80, 0x80 );
	check( "right",         32767,  0,      0,      0x8, 0xff, 0x80, 0x80 );
	check( "up",            0,      -32767, 0,      0x1, 0x80, 0x00, 0x80 );
	check( "down",          0,      32767,  0,      0x2, 0x80, 0xff, 0x80 );
	check( "throttle up",   0,      0,      32767,  0x0, 0x80, 0x80, 0x00 );
	check( "throttle down", 0,      0,      -32767, 0x0, 0x80, 0x80, 0xff );
	return failed;
}
