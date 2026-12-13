#ifndef SWITCHOS_SETUP_EULA_H
#define SWITCHOS_SETUP_EULA_H

#include "types.h"
#include <stdio.h>

bool setup_eula_show(FILE *romfs, size_t romfs_size, u64 language,
                     const u8 *argument, size_t argument_size);
bool setup_eula_present(const char *title, const char *text);

#endif
