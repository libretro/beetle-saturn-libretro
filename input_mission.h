#ifndef INPUT_MISSION_H
#define INPUT_MISSION_H

#include <stdint.h>

#include <retro_inline.h>

/* Input block layout read by mednafen/ss/smpc_iodevice.c: buttons in bytes 0-2,
 * then X, Y and throttle per stick, little-endian 16-bit, 0x8000 at rest. */

#define MISSION_AXES 0x3

static INLINE void mission_put_axis(uint8_t *data, unsigned axis, int value)
{
	uint16_t pos;

	if ( value < -32768 )
		value = -32768;
	if ( value > 32767 )
		value = 32767;
	pos = (uint16_t)( value + 32768 );

	data[ MISSION_AXES + axis * 2 ]     = (uint8_t)( pos & 0xff );
	data[ MISSION_AXES + axis * 2 + 1 ] = (uint8_t)( pos >> 8 );
}

/* Positive is right, down and throttle up; the device reads throttle up as 0. */
static INLINE void mission_put_stick(uint8_t *data, unsigned stick, int x, int y, int throttle)
{
	mission_put_axis( data, stick * 3,     x );
	mission_put_axis( data, stick * 3 + 1, y );
	mission_put_axis( data, stick * 3 + 2, -throttle );
}

#endif
