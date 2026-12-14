#ifndef LINK_SCI_H__
#define LINK_SCI_H__

#include <boolean.h>
#include <libretro.h>

/* The Saturn Link Cable over the frontend's link bus. See link_sci.c. */

/* In retro_load_game, once the machine exists: true when the frontend hosts
 * a link bus and the Communication Connector is attached to it. */
bool link_sci_attach(retro_environment_t environ_cb);
void link_sci_detach(void);
/* In retro_reset, after the machine's reset. */
void link_sci_reset(void);
/* In retro_unserialize, after a state loaded. */
void link_sci_loaded(void);
/* Either side of Emulate() in retro_run: the frame-start advance and the
 * frame-end publish. */
void link_sci_frame_begin(void);
void link_sci_frame_end(void);

#endif
