#ifndef SWITCHOS_METAL_GPU_H
#define SWITCHOS_METAL_GPU_H

/* Metal backend for the Maxwell 3D engine.

   The CPU still runs vertex shaders, the geometry stage and clipping (a UI
   draw has a handful of vertices). Metal does the per-pixel work: raster,
   fragment shading, texture sampling and blending.

   Render targets live in GPU textures between draws. Guest memory stays the
   source of truth at every sync point:
     - any other access to a GPU-modified target range writes it back first
       (metal_gpu_sync, called by the Maxwell memory wrapper);
     - every guest submission ends with metal_gpu_flush. */

#include "maxwell.h"
#include <string.h>

#define METAL_VARYINGS 32
/* Per-vertex layout shared with the generated shaders:
   x, y (pixels), inv_w, then varying[i] * inv_w (linear in screen space). */
#define METAL_VERTEX_FLOATS (3 + METAL_VARYINGS)

typedef struct {
    u64 address;
    u32 width, height, pitch, block_height;
    bool tiled;
} MetalTarget;

typedef struct {
    u64 key;              /* content + layout hash; data may be NULL on a cache hit */
    const void *data;     /* tightly packed rows, layers consecutive */
    u32 width, height, layers;
    bool float32;         /* RGBA32Float, else RGBA8Unorm */
    bool array;
    bool linear_min_filter, linear_mag_filter, normalized;
    unsigned wrap[2];     /* 0 repeat, 1 mirror, 2 clamp edge, 3 border */
    float border[4];
} MetalTexture;

typedef struct {
    const char *msl;      /* NULL = flat color draw */
    u64 shader_key;
    float flat[4];
    const MetalTexture *textures;
    unsigned texture_count;
    const u32 *cbuf;      /* packed constant buffers */
    u32 cbuf_bytes;
    u32 cbuf_table[32][2]; /* per slot: word base, byte size */
    const float *vertices; /* METAL_VERTEX_FLOATS per vertex, triangle list */
    u32 vertex_count;
    bool blend;
    unsigned blend_source[2], blend_dest[2]; /* [0]=color [1]=alpha, ids 0..5 */
    bool scissor;
    u32 scissor_x0, scissor_y0, scissor_x1, scissor_y1;
} MetalDraw;

bool metal_gpu_init(void);
bool metal_gpu_enabled(void);
void metal_gpu_bind_memory(MaxwellMemory memory, void *context);
bool metal_gpu_has_texture(u64 key);
bool metal_gpu_has_shader(u64 key);
bool metal_gpu_range_dirty(u64 address, u64 size);
bool metal_gpu_can_border(const float border[4]);
bool metal_gpu_draw(const MetalTarget *target, const MetalDraw *draw);
/* Clears a target only if it is already GPU-resident; false = caller clears in memory. */
bool metal_gpu_clear(const MetalTarget *target, const u8 rgba[4], bool scissor,
                     u32 x0, u32 y0, u32 x1, u32 y1);
bool metal_gpu_sync(u64 address, u64 size);
bool metal_gpu_flush(void);
void metal_gpu_submit(void);
void metal_gpu_stats(u64 *gpu_draws, u64 *cpu_draws);
void metal_gpu_count_cpu_draw(void);

static inline u64 metal_hash(const void *data, size_t size, u64 seed) {
    const u8 *p = (const u8 *)data;
    u64 h[4] = {seed ^ 0x9e3779b97f4a7c15ULL, seed + 0x632be59bd9b4e019ULL,
                seed ^ 0x85ebca77c2b2ae63ULL, seed - 0x27d4eb2f165667c5ULL};
    size_t i = 0;
    for (; i + 32 <= size; i += 32)
        for (unsigned lane = 0; lane < 4; ++lane) {
            u64 w;
            memcpy(&w, p + i + lane * 8, 8);
            h[lane] = (h[lane] ^ w) * 0xff51afd7ed558ccdULL;
            h[lane] ^= h[lane] >> 32;
        }
    u64 tail = 0;
    for (unsigned shift = 0; i < size; ++i, shift += 8) {
        if (shift == 64) { h[0] = (h[0] ^ tail) * 0xc4ceb9fe1a85ec53ULL; tail = 0; shift = 0; }
        tail |= (u64)p[i] << shift;
    }
    u64 r = h[0] ^ (h[1] * 3) ^ (h[2] * 5) ^ (h[3] * 7) ^ tail ^ size;
    r ^= r >> 33; r *= 0xff51afd7ed558ccdULL; r ^= r >> 33;
    return r;
}

#endif
