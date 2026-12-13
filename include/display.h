#ifndef SWITCHOS_DISPLAY_H
#define SWITCHOS_DISPLAY_H

#include "types.h"

int  display_init(int width, int height, const char *title);
void display_update(const u8 *framebuffer, int width, int height);
bool display_poll_events(bool *input_changed);
bool display_take_home_press(void);
bool display_controller_attached(void);
u64  display_controller_input(bool *attached);
bool display_touch_input(u32 width, u32 height, u32 *x, u32 *y, u32 *attributes);
void display_shutdown(void);

#endif
