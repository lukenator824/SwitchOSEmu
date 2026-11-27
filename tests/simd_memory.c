/* Regression: FP/SIMD transfers must never alter overlapping integer registers. */
#include "arm64.h"
#include "memory.h"
#include <stdint.h>
#include <string.h>

int main(void) {
    mem_init(&g_bus);
    if (mem_map_ram(&g_bus, 0x1000, 0x3000, "simd-test")) return 1;
    Arm64Cpu cpu;
    cpu_init(&cpu);
    cpu_reset(&cpu, 0x1000);
    cpu.x[0] = 0x2000;
    uint32_t a = 0x3f800000, b = 0x40000000;
    uint64_t d = UINT64_C(0x123456789abcdef0);
    memcpy(cpu.v[0], &a, 4); memcpy(cpu.v[1], &b, 4); memcpy(cpu.v[4], &d, 8);
    const uint32_t code[] = {0x2d120400, 0x2d520c02, 0xfd000c04, 0xfd400c05};
    for (unsigned i = 0; i < 4; i++) mem_write32(&g_bus, 0x1000 + 4 * i, code[i]);
    for (unsigned i = 0; i < 4; i++) cpu_step(&cpu);
    if (cpu.x[0] != 0x2000 || mem_read32(&g_bus, 0x2090) != a ||
        mem_read32(&g_bus, 0x2094) != b || mem_read64(&g_bus, 0x2018) != d) return 2;
    if (memcmp(cpu.v[2], &a, 4) || memcmp(cpu.v[3], &b, 4) || memcmp(cpu.v[5], &d, 8)) return 3;
    for (int i = 4; i < 16; i++) if (cpu.v[2][i] || cpu.v[3][i]) return 4;
    /* SCVTF s1,x8; FMUL s0,s0,s1; FCVTZS x8,s0. */
    const uint32_t math_code[] = {0x9e220101, 0x1e210800, 0x9e380008};
    float multiplier = 0.5f;
    memcpy(cpu.v[0], &multiplier, 4); cpu.x[8] = 7;
    for (unsigned i = 0; i < 3; i++) mem_write32(&g_bus, 0x1010 + 4*i, math_code[i]);
    for (unsigned i = 0; i < 3; i++) cpu_step(&cpu);
    if (cpu.x[8] != 3) return 5;
    /* FMUL d8,d0,d9; FMSUB d1,d0,d1,d9; FCVTZS x19,d0. */
    const uint32_t double_code[] = {0x1e690808, 0x1f41a401, 0x9e780013};
    double two=2.0, three=3.0, ten=10.0, result;
    memcpy(cpu.v[0], &two, 8); memcpy(cpu.v[1], &three, 8); memcpy(cpu.v[9], &ten, 8);
    for (unsigned i = 0; i < 3; i++) mem_write32(&g_bus, 0x101c + 4*i, double_code[i]);
    for (unsigned i = 0; i < 3; i++) cpu_step(&cpu);
    memcpy(&result, cpu.v[8], 8); if (result != 20.0) return 6;
    memcpy(&result, cpu.v[1], 8); if (result != 4.0 || cpu.x[19] != 2) return 7;
    /* qlaunch's PCM conversion uses overlapping SMULL and SQRSHRN operands. */
    const u32 pcm_code[] = {0x4f80a022, 0x0f80a021, 0x0f299c21, 0x4f299c41};
    s32 pcm_samples[] = {3, -3, INT32_MAX, INT32_MIN};
    s32 pcm_multiplier = 1 << 30;
    memcpy(cpu.v[1], pcm_samples, sizeof(pcm_samples));
    memcpy(cpu.v[0], &pcm_multiplier, sizeof(pcm_multiplier));
    for (unsigned i = 0; i < 4; ++i) mem_write32(&g_bus, 0x1028 + 4*i, pcm_code[i]);
    for (unsigned i = 0; i < 4; ++i) if (cpu_step(&cpu) < 0) return 8;
    const s32 expected[] = {384, -384, INT32_MAX, INT32_MIN};
    if (memcmp(cpu.v[1], expected, sizeof(expected)) || !(cpu.fpsr & (1u << 27))) return 9;
    /* Starter's vector loop relies on wrapping addition and unsigned masks. */
    const u32 starter_code[] = {0x4ea58401, 0x6ea73c02, 0x4ea01c42, 0x6eb06401,
                                0x6f000510, 0x4f000611, 0x0f0167e2};
    const u32 lhs[] = {0, UINT32_MAX, 17, 8};
    const u32 rhs[] = {1, 1, 2, UINT32_MAX};
    const u32 compare[] = {0, UINT32_MAX, UINT32_MAX, 0};
    const u32 added[] = {1, 0, 19, 7};
    const u32 maxima[] = {1, UINT32_MAX, 17, UINT32_MAX};
    const u32 inverted[] = {~8u, ~8u, ~8u, ~8u};
    const u32 immediate[] = {16, 16, 16, 16};
    memcpy(cpu.v[0], lhs, sizeof(lhs));
    memcpy(cpu.v[5], rhs, sizeof(rhs));
    memcpy(cpu.v[7], rhs, sizeof(rhs));
    memcpy(cpu.v[16], rhs, sizeof(rhs));
    for (unsigned i = 0; i < sizeof(starter_code) / sizeof(starter_code[0]); ++i)
        mem_write32(&g_bus, 0x1038 + 4*i, starter_code[i]);
    if (cpu_step(&cpu) < 0 || memcmp(cpu.v[1], added, sizeof(added))) return 10;
    if (cpu_step(&cpu) < 0 || memcmp(cpu.v[2], compare, sizeof(compare))) return 11;
    const u32 combined[] = {0, UINT32_MAX, UINT32_MAX, 8};
    if (cpu_step(&cpu) < 0 || memcmp(cpu.v[2], combined, sizeof(combined))) return 12;
    if (cpu_step(&cpu) < 0 || memcmp(cpu.v[1], maxima, sizeof(maxima))) return 13;
    if (cpu_step(&cpu) < 0 || memcmp(cpu.v[16], inverted, sizeof(inverted))) return 14;
    if (cpu_step(&cpu) < 0 || memcmp(cpu.v[17], immediate, sizeof(immediate))) return 15;
    const u32 shifted[] = {0x3f000000, 0x3f000000, 0, 0};
    if (cpu_step(&cpu) < 0 || memcmp(cpu.v[2], shifted, sizeof(shifted))) return 16;

    /* Assemble and transform a matrix row using the same scalar lanes as Starter. */
    const u32 matrix_code[] = {0x5e1c0420, 0x5fa19002, 0x6e140444,
                                0x4f811864, 0x4e23d484, 0x1e3000eb, 0x1e2800ec};
    const float weights[] = {1,2,3,4}, row[] = {1,2,3,4}, original[] = {1,1,1,1};
    const float negative = -1.75f;
    memcpy(cpu.v[1],weights,sizeof(weights));
    memcpy(cpu.v[3],row,sizeof(row));
    memcpy(cpu.v[4],original,sizeof(original));
    memcpy(cpu.v[7],&negative,4);
    for (unsigned i = 0; i < sizeof(matrix_code)/sizeof(matrix_code[0]); ++i)
        mem_write32(&g_bus,0x1054+4*i,matrix_code[i]);
    for (unsigned i = 0; i < sizeof(matrix_code)/sizeof(matrix_code[0]); ++i) cpu_step(&cpu);
    const float transformed[] = {5,9,20,17};
    if (memcmp(cpu.v[4],transformed,sizeof(transformed))) return 17;
    if (cpu.x[11] != (u32)-2 || cpu.x[12] != (u32)-1) return 18;
    /* SCVTF s0,w9,#6 scales a signed fixed-point value. */
    cpu.x[9] = (u32)-96;
    mem_write32(&g_bus,0x1070,0x1e02e920);
    if (cpu_step(&cpu) < 0) return 19;
    float fixed;
    memcpy(&fixed,cpu.v[0],sizeof(fixed));
    if (fixed != -1.5f) return 20;
    /* The font loader uses REV16 for big-endian TrueType table fields. */
    const u32 endian_code[] = {0x5ac00401, 0xdac00402, 0xdac00803};
    cpu.x[0] = UINT64_C(0x0102030405060708);
    for (unsigned i = 0; i < 3; ++i) mem_write32(&g_bus,0x1074+4*i,endian_code[i]);
    for (unsigned i = 0; i < 3; ++i) if (cpu_step(&cpu) < 0) return 21;
    if (cpu.x[1] != 0x06050807 || cpu.x[2] != UINT64_C(0x0201040306050807) ||
        cpu.x[3] != UINT64_C(0x0403020108070605)) return 22;
    /* The text transform negates a vector row before copying its Y lane. */
    const u32 flip_code[] = {0x6ea0f891, 0x6e0c2624, 0x2ea0f884, 0x6ee0f861};
    const float source[] = {1.0f, 2.0f, -3.0f, 4.0f}, flipped_row[] = {1.0f, -2.0f, -3.0f, 4.0f};
    const float flipped_half[] = {-1.0f, 2.0f, 0.0f, 0.0f};
    const double source_double[] = {0.0, -3.0}, flipped_double[] = {-0.0, 3.0};
    memcpy(cpu.v[4], source, sizeof(source));
    memcpy(cpu.v[3], source_double, sizeof(source_double));
    for (unsigned i = 0; i < 4; ++i) mem_write32(&g_bus,0x1080+4*i,flip_code[i]);
    if (cpu_step(&cpu) < 0 || cpu_step(&cpu) < 0 ||
        memcmp(cpu.v[4],flipped_row,sizeof(flipped_row))) return 23;
    if (cpu_step(&cpu) < 0 || memcmp(cpu.v[4],flipped_half,sizeof(flipped_half))) return 24;
    if (cpu_step(&cpu) < 0 || memcmp(cpu.v[1],flipped_double,sizeof(flipped_double))) return 25;
    const u32 layout_code[] = {0x4e843845, 0x4e847842, 0x4e22cc85};
    const float layout_lhs[] = {1,2,3,4}, layout_rhs[] = {5,6,7,8};
    const float zipped_low[] = {1,5,2,6}, zipped_high[] = {3,7,4,8};
    const float layout_result[] = {16,47,30,70};
    memcpy(cpu.v[2],layout_lhs,sizeof(layout_lhs));
    memcpy(cpu.v[4],layout_rhs,sizeof(layout_rhs));
    for (unsigned i = 0; i < 3; ++i) mem_write32(&g_bus,0x1090+4*i,layout_code[i]);
    if (cpu_step(&cpu) < 0 || memcmp(cpu.v[5],zipped_low,sizeof(zipped_low))) return 26;
    if (cpu_step(&cpu) < 0 || memcmp(cpu.v[2],zipped_high,sizeof(zipped_high))) return 27;
    if (cpu_step(&cpu) < 0 || memcmp(cpu.v[5],layout_result,sizeof(layout_result))) return 28;
    /* A ticket counter may change while a different emulated core has a reservation. */
    const u32 ldxrh = 0x485f7c01, stxrh = 0x48037c02, clrex = 0xd5033f5f;
    cpu.x[0] = 0x2000;
    cpu.x[2] = 9;
    mem_write16(&g_bus,0x2000,7);
    cpu_step_instruction(&cpu,ldxrh);
    mem_write16(&g_bus,0x2000,8);
    cpu_step_instruction(&cpu,stxrh);
    if (cpu.x[1] != 7 || cpu.x[3] != 1 || mem_read16(&g_bus,0x2000) != 8) return 29;
    cpu_step_instruction(&cpu,ldxrh);
    cpu_step_instruction(&cpu,stxrh);
    if (cpu.x[3] != 0 || mem_read16(&g_bus,0x2000) != 9) return 30;
    cpu_step_instruction(&cpu,ldxrh);
    cpu_step_instruction(&cpu,clrex);
    cpu.x[2] = 10;
    cpu_step_instruction(&cpu,stxrh);
    if (cpu.x[3] != 1 || mem_read16(&g_bus,0x2000) != 9) return 31;
    return 0;
}
