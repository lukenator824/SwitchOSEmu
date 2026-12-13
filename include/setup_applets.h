#ifndef SWITCHOS_SETUP_APPLETS_H
#define SWITCHOS_SETUP_APPLETS_H

#include "types.h"
#include <stddef.h>

/* NetConnect's Setup-specific input follows the common library applet arguments. */
bool setup_netconnect(const u8 *input, size_t input_size, u8 output[4]);

#endif
