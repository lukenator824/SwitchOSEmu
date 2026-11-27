#ifndef SWITCHOS_SHARED_FONT_H
#define SWITCHOS_SHARED_FONT_H
#include "types.h"
/* Decode a firmware BFTTF buffer to a separately allocated TTF payload. */
bool shared_font_decode(const u8 *source, size_t source_size, u8 **font, size_t *font_size);
#endif
