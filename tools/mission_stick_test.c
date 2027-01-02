/* The Mission Stick and Dual Mission Sticks, from the RetroPad through
 * input.c to the bytes the SMPC reads off them.
 *   sh tools/mission_stick_test.sh */
#include "../mednafen/ss/smpc_iodevice.c"
#include "../input_mission.h"
#include "../input.h"

#define RETRO_DEVICE_SS_MISSION   RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 2)
#define RETRO_DEVICE_SS_MISSION2  RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 3)

MDFNGI *MDFNGameInfo;
int setting_gun_crosshair;

/* What input.c takes from the rest of the core */
int ActiveCartType;
int setting_gun_input;
bool setting_multitap_port1;
bool setting_multitap_port2;
bool opposite_directions;
static uint8_t *test_port_data;

static void RETRO_CALLCONV test_log(enum retro_log_level level, const char *fmt, ...)
{
}
retro_log_printf_t log_cb = test_log;

void SS_SetInput(unsigned port, const char *type, uint8_t *ptr)
{
	if ( !port )
		test_port_data = ptr;
}

void SMPC_SetMultitap(unsigned sport, bool enabled)
{
}

void STVIO_InsertCoin(void)
{
}

/* The RetroPad on port 0 */
static unsigned test_pad_buttons;
static int16_t test_pad_analog[ 2 ][ 2 ];

static int16_t RETRO_CALLCONV test_input_state(unsigned port, unsigned device, unsigned idx, unsigned id)
{
	if ( port )
		return 0;
	if ( ( device & RETRO_DEVICE_MASK ) == RETRO_DEVICE_ANALOG )
		return ( idx < 2 && id < 2 ) ? test_pad_analog[ idx ][ id ] : 0;
	if ( ( device & RETRO_DEVICE_MASK ) != RETRO_DEVICE_JOYPAD )
		return 0;
	if ( id == RETRO_DEVICE_ID_JOYPAD_MASK )
		return (int16_t)test_pad_buttons;
	return ( test_pad_buttons >> id ) & 1;
}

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

/* One frame of the RetroPad through input.c, then the device's report. */
static void pad_frame(IODevice *dev, bool bitmasks, uint8_t *n, unsigned count)
{
	if ( bitmasks )
		input_update_with_bitmasks( test_input_state );
	else
		input_update( test_input_state );
	dev->vt->UpdateInput( dev, test_port_data, 0 );
	report( dev, n, count );
	report( dev, n, count );
}

static void expect(const char *what, bool bitmasks, const uint8_t *n, unsigned count, const char *want)
{
	char got[ 23 ];
	unsigned i;

	for ( i = 0; i < count; ++i )
		got[ i ] = "0123456789abcdef"[ n[ i ] ];
	got[ count ] = 0;
	if ( strcmp( got, want ) )
	{
		printf( "FAIL %s (%s): %s, not %s\n", what, bitmasks ? "bitmasks" : "polled", got, want );
		failed = 1;
	}
	else
		printf( "ok   %s (%s)\n", what, bitmasks ? "bitmasks" : "polled" );
}

static void pad_clear(void)
{
	test_pad_buttons = 0;
	memset( test_pad_analog, 0, sizeof( test_pad_analog ) );
}

/* Reports read: lead-in, id, D-pad, B C A Start, Z Y X R, L, then X, Y and
 * throttle a stick, all buttons active low. */
static void pad_checks(bool bitmasks)
{
	IODevice *dev = IODevice_Mission_Create( false );
	uint8_t n[ 22 ];

	input_init();
	retro_set_controller_port_device( 0, RETRO_DEVICE_SS_MISSION );
	dev->vt->Power( dev );

	pad_clear();
	pad_frame( dev, bitmasks, n, 14 );
	expect( "pad at rest", bitmasks, n, 14, "15ffff80808001" );

	test_pad_analog[ RETRO_DEVICE_INDEX_ANALOG_LEFT ][ RETRO_DEVICE_ID_ANALOG_X ] = 32767;
	test_pad_analog[ RETRO_DEVICE_INDEX_ANALOG_LEFT ][ RETRO_DEVICE_ID_ANALOG_Y ] = -32767;
	pad_frame( dev, bitmasks, n, 14 );
	expect( "left stick up and right", bitmasks, n, 14, "156fffff008001" );

	pad_clear();
	test_pad_buttons = ( 1 << RETRO_DEVICE_ID_JOYPAD_A ) | ( 1 << RETRO_DEVICE_ID_JOYPAD_L2 );
	pad_frame( dev, bitmasks, n, 14 );
	expect( "A and L2 are B and L", bitmasks, n, 14, "15fef780808001" );

	/* the right stick is the throttle; R3 holds it where it is */
	pad_clear();
	test_pad_analog[ RETRO_DEVICE_INDEX_ANALOG_RIGHT ][ RETRO_DEVICE_ID_ANALOG_Y ] = -32767;
	pad_frame( dev, bitmasks, n, 14 );
	expect( "throttle up", bitmasks, n, 14, "15ffff8080ff01" );
	test_pad_buttons = 1 << RETRO_DEVICE_ID_JOYPAD_R3;
	pad_frame( dev, bitmasks, n, 14 );
	pad_clear();
	pad_frame( dev, bitmasks, n, 14 );
	expect( "throttle held by R3", bitmasks, n, 14, "15ffff8080ff01" );
	test_pad_buttons = 1 << RETRO_DEVICE_ID_JOYPAD_R3;
	pad_frame( dev, bitmasks, n, 14 );
	pad_clear();
	pad_frame( dev, bitmasks, n, 14 );
	expect( "throttle let go by R3", bitmasks, n, 14, "15ffff80808001" );
	free( dev );

	/* the right stick is the first of the two, and drives the D-pad */
	dev = IODevice_Mission_Create( true );
	retro_set_controller_port_device( 0, RETRO_DEVICE_SS_MISSION2 );
	dev->vt->Power( dev );
	pad_clear();
	test_pad_analog[ RETRO_DEVICE_INDEX_ANALOG_RIGHT ][ RETRO_DEVICE_ID_ANALOG_X ] = -32767;
	test_pad_analog[ RETRO_DEVICE_INDEX_ANALOG_LEFT ][ RETRO_DEVICE_ID_ANALOG_Y ]  = 32767;
	pad_frame( dev, bitmasks, n, 22 );
	expect( "dual sticks", bitmasks, n, 22, "19bfff0080800080ff8001" );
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
	pad_checks( false );
	pad_checks( true );
	return failed;
}
