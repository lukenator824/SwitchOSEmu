#ifndef SWITCHOS_SETUP_STATE_H
#define SWITCHOS_SETUP_STATE_H

#include "loader_probe.h"

#define STARTER_TITLE_ID 0x0100000000001012ULL
#define HOME_MENU_TITLE_ID 0x0100000000001000ULL

char *setup_state_path(void);
bool setup_state_load(const char *path, LoaderProbe *probe);
bool setup_state_save(const char *path, const LoaderProbe *probe);
bool setup_state_end_message(const u8 *bytes, size_t size);
bool setup_state_is_complete(const LoaderProbe *probe);

#endif
