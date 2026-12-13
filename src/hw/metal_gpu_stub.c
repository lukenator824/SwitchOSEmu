/* Non-Apple builds: no Metal backend, the CPU rasterizer handles everything. */
#include "metal_gpu.h"

bool metal_gpu_init(void) { return false; }
bool metal_gpu_enabled(void) { return false; }
void metal_gpu_bind_memory(MaxwellMemory memory, void *context) { (void)memory; (void)context; }
bool metal_gpu_has_texture(u64 key) { (void)key; return false; }
bool metal_gpu_can_border(const float border[4]) { (void)border; return false; }
bool metal_gpu_draw(const MetalTarget *target, const MetalDraw *draw) { (void)target; (void)draw; return false; }
bool metal_gpu_clear(const MetalTarget *target, const u8 rgba[4], bool scissor, u32 x0, u32 y0, u32 x1, u32 y1) {
    (void)target; (void)rgba; (void)scissor; (void)x0; (void)y0; (void)x1; (void)y1;
    return false;
}
bool metal_gpu_sync(u64 address, u64 size) { (void)address; (void)size; return true; }
bool metal_gpu_flush(void) { return true; }
void metal_gpu_stats(u64 *gpu_draws, u64 *cpu_draws) { *gpu_draws = 0; *cpu_draws = 0; }
void metal_gpu_count_cpu_draw(void) {}

bool metal_gpu_has_shader(u64 key) { (void)key; return false; }
bool metal_gpu_range_dirty(u64 address, u64 size) { (void)address; (void)size; return false; }
void metal_gpu_submit(void) {}
