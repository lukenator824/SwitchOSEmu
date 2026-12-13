#ifndef SWITCHOS_SURFACE_H
#define SWITCHOS_SURFACE_H
#include "types.h"
u64 surface_block_linear_offset(u32 x_bytes, u32 y, u32 pitch, u32 block_height_log2);
/* Decode a single RGBA8 Tegra surface into tightly packed RGBA pixels. */
bool surface_decode_rgba8(const u8 *source, size_t source_size, u32 width, u32 height,
                          u32 pitch, bool block_linear, u32 block_height_log2,
                          u8 *output, size_t output_size);
/* Inverse of surface_decode_rgba8: scatter packed RGBA rows into a surface. */
bool surface_encode_rgba8(const u8 *pixels, u32 width, u32 height, u32 pitch, bool block_linear,
                          u32 block_height_log2, u8 *surface, size_t surface_size);
#endif
