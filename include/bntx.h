#ifndef SWITCHOS_BNTX_H
#define SWITCHOS_BNTX_H

#include "types.h"

int bntx_decode_bc4(const u8 *bntx_data, u32 bntx_size,
                    u8 *rgba_out, u32 fb_w, u32 fb_h);

#endif
