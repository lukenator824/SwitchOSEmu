#ifndef SWITCHOS_DISPLAY_H
#define SWITCHOS_DISPLAY_H

#include "types.h"

int  display_init(int width, int height, const char *title);
void display_update(const u8 *framebuffer, int width, int height);
bool display_poll_events(void);
u64  display_controller_input(bool *attached);
void display_shutdown(void);

#endif
