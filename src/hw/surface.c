#include "surface.h"
#include <string.h>

u64 surface_block_linear_offset(u32 x, u32 y, u32 pitch, u32 block_height_log2) {
    u64 bh = 1u << block_height_log2;
    u64 gobs = ((u64)pitch + 63) / 64;
    return ((u64)y/(8*bh))*512*bh*gobs + ((u64)x/64)*512*bh +
           ((y%(8*bh))/8)*512 + ((x%64)/32)*256 + ((y%8)/2)*64 +
           ((x%32)/16)*32 + (y%2)*16 + x%16;
}

bool surface_decode_rgba8(const u8 *source, size_t source_size, u32 width, u32 height,
                          u32 pitch, bool tiled, u32 block_height_log2,
                          u8 *output, size_t output_size) {
    if (!source || !output || !width || !height || width > UINT32_MAX/4 ||
        (u64)width*height*4 > output_size || pitch < width*4 || block_height_log2 > 5) return false;
    u32 row_bytes = width * 4;
    for (u32 y = 0; y < height; ++y) {
        u8 *row = output + (u64)y*row_bytes;
        if (!tiled) {
            u64 addr = (u64)y*pitch;
            if (addr > source_size || row_bytes > source_size - addr) return false;
            memcpy(row, source+addr, row_bytes);
            continue;
        }
        const u64 row_base = surface_block_linear_offset(0,y,pitch,block_height_log2);
        const u64 gob_stride = 512ULL << block_height_log2;
        const u32 sector_offsets[] = {0,32,256,288};
        for (u32 x = 0; x < row_bytes; x += 16) {
            u64 addr = row_base + (x/64)*gob_stride + sector_offsets[(x/16)%4];
            u32 bytes = row_bytes - x < 16 ? row_bytes - x : 16;
            if (addr > source_size || bytes > source_size - addr) return false;
            memcpy(row+x,source+addr,bytes);
        }
    }
    return true;
}

bool surface_encode_rgba8(const u8 *pixels, u32 width, u32 height, u32 pitch, bool tiled,
                          u32 block_height_log2, u8 *surface, size_t surface_size) {
    if (!pixels || !surface || !width || !height || width > UINT32_MAX/4 ||
        pitch < width*4 || block_height_log2 > 5) return false;
    u32 row_bytes = width * 4;
    const u64 gob_stride = 512ULL << block_height_log2;
    const u32 sector_offsets[] = {0,32,256,288};
    for (u32 y = 0; y < height; ++y) {
        const u8 *row = pixels + (u64)y*row_bytes;
        if (!tiled) {
            u64 addr = (u64)y*pitch;
            if (addr > surface_size || row_bytes > surface_size - addr) return false;
            memcpy(surface+addr,row,row_bytes);
            continue;
        }
        const u64 row_base = surface_block_linear_offset(0,y,pitch,block_height_log2);
        for (u32 x = 0; x < row_bytes; x += 16) {
            u64 addr = row_base + (x/64)*gob_stride + sector_offsets[(x/16)%4];
            u32 bytes = row_bytes - x < 16 ? row_bytes - x : 16;
            if (addr > surface_size || bytes > surface_size - addr) return false;
            memcpy(surface+addr,row+x,bytes);
        }
    }
    return true;
}
