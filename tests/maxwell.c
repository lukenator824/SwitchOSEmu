#include "maxwell.h"
#include <string.h>

#define INCR(count, method) (0x20000000u | ((count) << 16) | ((method) / 4))
#define TRIANGLE_MEMORY_BYTES (4096 + 2*128*128*4)
#define NONINCR(count, method) (0x60000000u | ((count) << 16) | ((method) / 4))

static bool write_gpu(void *context, u64 address, u8 *data, size_t bytes, bool write) {
    u8 *memory = context;
    if (!write || address < 0x200000000ULL || address > 0x200000040ULL ||
        bytes > 0x200000040ULL - address) return false;
    memcpy(memory + (address - 0x200000000ULL), data, bytes);
    return true;
}

static bool triangle_memory(void *context, u64 address, u8 *data, size_t bytes, bool write) {
    u8 *memory = context;
    if (address > TRIANGLE_MEMORY_BYTES || bytes > TRIANGLE_MEMORY_BYTES-address) return false;
    if (write) memcpy(memory+address,data,bytes);
    else memcpy(data,memory+address,bytes);
    return true;
}

static int test_draw(void) {
    static MaxwellChannel c;
    u8 ram[TRIANGLE_MEMORY_BYTES] = {0};
    const u64 vertex[] = {
        0, 0xefd9ff800807ff00ULL, 0xeff1ff800707ff00ULL, 0xe30000000007000fULL
    };
    const u64 fragment[] = {
        0, 0x4c98078c00070000ULL, 0x1e03f00000070000ULL, 0x010000000007f001ULL,
        0, 0x010000000007f002ULL, 0x0103f8000007f003ULL, 0xe30000000007000fULL
    };
    const float vertices[][4] = {{-1,-1,0,1},{1,-1,0,1},{-1,1,0,1}};
    memcpy(ram+80,vertex,sizeof(vertex));
    memcpy(ram+256+80,fragment,sizeof(fragment));
    memcpy(ram+512,vertices,sizeof(vertices));
    const float constant = 1.0f;
    memcpy(ram+640, &constant, sizeof(constant));
    const u32 draw[] = {
        INCR(1,0), 0xb197,
        INCR(7,0x800), 0, 1024, 16, 4, 0xd5, 0x1000, 1,
        INCR(5,0xa00), 0x40000000, 0x40000000, 0, 0x40000000, 0x40000000,
        INCR(1,0x1160), (1u << 21) | (7u << 27),
        INCR(1,0x1618), 4,
        INCR(3,0x1c00), 4096 | 16, 0, 512,
        INCR(2,0x2040), 0, 0, /* Vertex B is implicit. */
        INCR(2,0x2140), 0x51, 256,
        INCR(3,0x2380), 4, 0, 640,
        INCR(1,0x2490), 0x31,
        INCR(1,0xd78), 3
    };
    if (!maxwell_execute(&c,draw,sizeof(draw)/sizeof(draw[0]),triangle_memory,ram) ||
        !maxwell_finish(&c,triangle_memory,ram)) return 7;
    const u8 covered_color[] = {128, 0, 0, 255};
    const u8 outside_color[4] = {0};
    if (memcmp(ram+1024,covered_color,4) || memcmp(ram+1024+15*4,outside_color,4)) return 8;

    /* Starter uses a separate stream and enables depth testing without a
       depth attachment during its transition into the time-zone screen. */
    const u64 other_stream_vertex[] = {
        0, 0xefd9ff800a07ff00ULL, 0xeff1ff800707ff00ULL, 0xe30000000007000fULL
    };
    memcpy(ram+80,other_stream_vertex,sizeof(other_stream_vertex));
    u32 *reg = c.registers[0];
    reg[0x1168/4] = reg[0x1160/4] | 1;
    memcpy(reg+0x1c10/4,reg+0x1c00/4,3*sizeof(u32));
    reg[0x12cc/4] = reg[0x12e8/4] = 1;
    reg[0x1918/4] = 1;
    reg[0x191c/4] = 0x900; /* The fixture is clockwise in screen coordinates. */
    reg[0x1920/4] = 0x405;
    memset(ram+1024,0,64);
    if (maxwell_draw_triangles(reg,3,false,0,c.constants[0],
                               triangle_memory,ram,&c.shader_fault,false) ||
        memcmp(ram+1024,covered_color,4)) return 42;
    reg[0x191c/4] = 0x901;
    memset(ram+1024,0,64);
    if (maxwell_draw_triangles(reg,3,false,0,c.constants[0],
                               triangle_memory,ram,&c.shader_fault,false) ||
        memcmp(ram+1024,outside_color,4)) return 43;
    reg[0x1918/4] = reg[0x12cc/4] = reg[0x12e8/4] = 0;
    memcpy(ram+80,vertex,sizeof(vertex));

    /* Alpha at the reference fails GREATER and passes GEQUAL. */
    reg[0x12ec/4] = 1;
    reg[0x1310/4] = 0x3f800000;
    reg[0x1314/4] = 0x204;
    if (maxwell_draw_triangles(reg,3,false,0,c.constants[0],
                               triangle_memory,ram,&c.shader_fault,false) ||
        memcmp(ram+1024,outside_color,4)) return 44;
    reg[0x1314/4] = 0x206;
    if (maxwell_draw_triangles(reg,3,false,0,c.constants[0],
                               triangle_memory,ram,&c.shader_fault,false) ||
        memcmp(ram+1024,covered_color,4)) return 45;
    reg[0x12ec/4] = 0;

    /* The geometry shader copies the three input vertices into one output strip. */
    const u64 geometry[] = {
        0, 0x010000000007f008ULL, 0xefd984000707ff00ULL, 0xeff1ff800707ff00ULL,
        0, 0xfbe000800ff70000ULL, 0x010000000017f008ULL, 0xefd984000707ff00ULL,
        0, 0xeff1ff800707ff00ULL, 0xfbe000800ff70000ULL, 0x010000000027f008ULL,
        0, 0xefd984000707ff00ULL, 0xeff1ff800707ff00ULL, 0xfbe000800ff70000ULL,
        0, 0xfbe001000ff70000ULL, 0xe30000000007000fULL
    };
    memcpy(ram+2048+80,geometry,sizeof(geometry));
    c.registers[0][0x2100/4] = 0x41;
    c.registers[0][0x2104/4] = 2048;
    memset(ram+1024,0,64);
    if (maxwell_draw_triangles(c.registers[0],3,false,0,c.constants[0],
                               triangle_memory,ram,&c.shader_fault,false) ||
        memcmp(ram+1024,covered_color,4) || memcmp(ram+1024+15*4,outside_color,4))
        return 26;
    c.registers[0][0x2100/4] = 0;

    /* A forward branch may skip an unconditional EXIT. */
    const u64 skip_exit[] = {0,0xe24000000107000fULL,0xe30000000007000fULL,0,
                              0,0x0103f8000007f000ULL,0x0103f8000007f003ULL,
                              0xe30000000007000fULL};
    memcpy(ram+256+80,skip_exit,sizeof(skip_exit));
    const u8 solid_red[] = {255,0,0,255};
    if (!maxwell_execute(&c,draw,sizeof(draw)/sizeof(draw[0]),triangle_memory,ram) ||
        memcmp(ram+1024,solid_red,sizeof(solid_red))) return 28;
    memcpy(ram+256+80,fragment,sizeof(fragment));

    /* The same triangle extends past the left clip plane. */
    const float crossing[][4] = {{-2,-1,0,1},{1,-1,0,1},{-2,1,0,1}};
    memcpy(ram+512,crossing,sizeof(crossing));
    memset(ram+1024,0,64);
    if (!maxwell_execute(&c,draw,sizeof(draw)/sizeof(draw[0]),triangle_memory,ram) ||
        !maxwell_finish(&c,triangle_memory,ram) ||
        memcmp(ram+1024,covered_color,4) || memcmp(ram+1024+15*4,outside_color,4)) return 25;
    memcpy(ram+512,vertices,sizeof(vertices));

    /* Decode the same shader output through the layout used by display buffers. */
    const u32 tiled[] = {INCR(7,0x800), 0, 1024, 4, 4, 0xd5, 0, 1, INCR(1,0xd78), 3};
    memset(ram+1024,0,512);
    if (!maxwell_execute(&c,tiled,sizeof(tiled)/sizeof(tiled[0]),triangle_memory,ram)) return 9;
    if (memcmp(ram+1024,covered_color,4) || memcmp(ram+1024+92,outside_color,4)) return 10;
    /* The first index is skipped, and the remaining indices are rebased. */
    const u8 indices[] = {255, 1, 2, 3};
    memcpy(ram+768, indices, sizeof(indices));
    const u32 indexed[] = {
        INCR(1,0x1434), UINT32_MAX,
        INCR(7,0x17c8), 0, 768, 0, 771, 0, 1, 3
    };
    memset(ram+1024, 0, 512);
    if (!maxwell_execute(&c,indexed,sizeof(indexed)/sizeof(indexed[0]),triangle_memory,ram)) return 11;
    if (memcmp(ram+1024,covered_color,4) || memcmp(ram+1024+92,outside_color,4)) return 12;

    /* Branch across a scheduling word, export X, and interpolate it at pixel centers. */
    const u64 varying_vertex[] = {
        0, 0xefd9ff800807ff00ULL, 0xeff1ff800707ff00ULL, 0xe24000000107000fULL,
        0, UINT64_MAX, 0xeff0ff800907ff00ULL, 0xe30000000007000fULL
    };
    const u64 varying_fragment[] = {
        0, 0xe003ff890ff7ff00ULL, 0x4c98078c00170001ULL, 0x4980008c00170000ULL,
        0, 0x010000000007f001ULL, 0x0103f8000007f003ULL, 0xe30000000007000fULL
    };
    const float half = 0.5f;
    memcpy(ram+80, varying_vertex, sizeof(varying_vertex));
    memcpy(ram+256+80, varying_fragment, sizeof(varying_fragment));
    memcpy(ram+644, &half, sizeof(half));
    memset(ram+1024, 0, 512);
    const u32 bind_and_draw[] = {
        INCR(3,0x2380), 8, 0, 640, INCR(1,0x2490), 0x31,
        INCR(1,0xd78), 3
    };
    if (!maxwell_execute(&c,bind_and_draw,sizeof(bind_and_draw)/sizeof(bind_and_draw[0]),triangle_memory,ram))
        return 15;
    const u8 gradient[] = {32, 0, 0, 255, 96, 0, 0, 255, 159, 0, 0, 255};
    if (memcmp(ram+1024, gradient, sizeof(gradient))) return 16;

    const u64 translucent_alpha = 0x4c98078c00170003ULL;
    memcpy(ram+256+80+6*sizeof(u64), &translucent_alpha, sizeof(translucent_alpha));
    const u8 blue[] = {0, 0, 255, 255};
    for (unsigned i = 1024; i < 1536; i += 4) memcpy(ram+i, blue, sizeof(blue));
    const u32 blend[] = {
        INCR(1,0x12e4), 1, INCR(1,0x1360), 1,
        INCR(7,0x1e00), 1, 0x8006, 0x4302, 0x4303, 0x8006, 0x4001, 0x4303,
        INCR(1,0xd78), 3
    };
    if (!maxwell_execute(&c,blend,sizeof(blend)/sizeof(blend[0]),triangle_memory,ram)) return 17;
    const u8 composited[] = {16, 0, 128, 255, 48, 0, 128, 255, 80, 0, 128, 255};
    if (memcmp(ram+1024, composited, sizeof(composited))) return 18;

    const u64 textured_fragment[] = {0, 0xd832008020570400ULL, 0xe30000000007000fULL};
    const u32 texture_header[8] = {0x74924927, 2048, 0x00600000, 0,
                                  0xe8800000, 0x80000000, 0, 0};
    const u32 texture_sampler[8] = {0x00026092, 0x000003a2};
    memcpy(ram+256+80, textured_fragment, sizeof(textured_fragment));
    memcpy(ram+1792, texture_header, sizeof(texture_header));
    memcpy(ram+1856, texture_sampler, sizeof(texture_sampler));
    ram[2048] = 96; /* BC4 endpoint zero, selected for all texels. */
    const u32 textured[] = {
        INCR(1,0x1360), 0,
        INCR(3,0x155c), 0, 1856, 0,
        INCR(3,0x1574), 0, 1792, 0,
        INCR(1,0x2608), 2,
        INCR(3,0x2380), 36, 0, 672, INCR(1,0x2490), 0x21,
        INCR(1,0xd78), 3
    };
    if (!maxwell_execute(&c,textured,sizeof(textured)/sizeof(textured[0]),triangle_memory,ram)) return 21;
    const u8 sampled[] = {96, 96, 96, 255};
    if (memcmp(ram+1024, sampled, sizeof(sampled))) return 22;

    /* A BC1 texture carries both RGB565 colors and transparent texels. */
    const u32 bc1_format = 0x58d24924;
    const u8 bc1_red[] = {0x00,0xf8,0,0,0,0,0,0};
    const u8 bc1_transparent[] = {0,0,0x00,0xf8,0xff,0xff,0xff,0xff};
    memcpy(ram+1792,&bc1_format,sizeof(bc1_format));
    memcpy(ram+2048,bc1_red,sizeof(bc1_red));
    if (!maxwell_execute(&c,textured,sizeof(textured)/sizeof(textured[0]),triangle_memory,ram) ||
        memcmp(ram+1024,solid_red,sizeof(solid_red))) return 46;
    memcpy(ram+2048,bc1_transparent,sizeof(bc1_transparent));
    if (!maxwell_execute(&c,textured,sizeof(textured)/sizeof(textured[0]),triangle_memory,ram) ||
        memcmp(ram+1024,outside_color,sizeof(outside_color))) return 47;

    /* ASTC LDR void-extent block sampled through the guest TIC swizzle. */
    const u32 astc_format = 0x58d24940;
    const u8 astc_block[16] = {0xfc,0xfd,0xff,0xff,0xff,0xff,0xff,0xff,
                                0xff,0xff,0x00,0x00,0x00,0x00,0xff,0xff};
    memcpy(ram+1792,&astc_format,sizeof(astc_format));
    memcpy(ram+2048,astc_block,sizeof(astc_block));
    const u8 red[] = {255,0,0,255};
    if (!maxwell_execute(&c,textured,sizeof(textured)/sizeof(textured[0]),triangle_memory,ram) ||
        memcmp(ram+1024,red,sizeof(red))) return 27;

    /* Compare both raster paths on a varying, blended, scissored tiled draw. */
    memcpy(ram+256+80,varying_fragment,sizeof(varying_fragment));
    memcpy(ram+256+80+6*sizeof(u64),&translucent_alpha,sizeof(translucent_alpha));
    enum { target_bytes = 128*128*4, serial_target = 4096, parallel_target = serial_target+target_bytes };
    for (unsigned i = 0; i < target_bytes; ++i)
        ram[serial_target+i] = ram[parallel_target+i] = (u8)(i*13+41);
    const u32 larger[] = {
        INCR(7,0x800), 0, serial_target, 128, 128, 0xd5, 0x20, 1,
        INCR(5,0xa00), 0x42800000, 0x42800000, 0, 0x42800000, 0x42800000,
        INCR(3,0x0e00), 1, (126u << 16)|1, (126u << 16)|1
    };
    if (!maxwell_execute(&c,larger,sizeof(larger)/sizeof(larger[0]),triangle_memory,ram) ||
        !maxwell_execute(&c,blend,sizeof(blend)/sizeof(blend[0]),triangle_memory,ram))
        return 23;
    c.parallel_raster = true;
    const u32 parallel_draw[] = {INCR(1,0x804), parallel_target, INCR(1,0xd78), 3};
    if (!maxwell_execute(&c,parallel_draw,sizeof(parallel_draw)/sizeof(parallel_draw[0]),triangle_memory,ram) ||
        memcmp(ram+serial_target,ram+parallel_target,target_bytes))
        return 24;

    /* The preflight sample discards at the left edge. Pixels on the positive
       side must still run the rest of the shader and read their constant. */
    const u64 discard_fragment[] = {
        0,0xe003ff890ff7ff03ULL,0x5bb383800ff70307ULL,0xe33000000000000fULL,
        0,0x4c98078c00170000ULL,0x0103f8000007f003ULL,0xe30000000007000fULL
    };
    memcpy(ram+256+80,discard_fragment,sizeof(discard_fragment));
    memset(ram+serial_target,0,target_bytes*2);
    c.parallel_raster = false;
    c.registers[0][0x1360/4] = 0;
    c.registers[0][0x804/4] = serial_target;
    if (!maxwell_execute(&c,bind_and_draw,sizeof(bind_and_draw)/sizeof(bind_and_draw[0]),triangle_memory,ram))
        return 29;
    c.parallel_raster = true;
    if (!maxwell_execute(&c,parallel_draw,sizeof(parallel_draw)/sizeof(parallel_draw[0]),triangle_memory,ram) ||
        memcmp(ram+serial_target,ram+parallel_target,target_bytes) ||
        !memchr(ram+serial_target,128,target_bytes)) return 30;
    return 0;
}

int main(void) {
    static MaxwellChannel c;
    u8 memory[64] = {0};
    /* Macro 0 selects method 0x238c and writes its first argument there. */
    const u32 stream[] = {
        INCR(1, 0), 0xb197,
        INCR(2, 0x11c), 0, 0,
        INCR(1, 0x114), 0,
        NONINCR(3, 0x118), ((0x238c / 4) << 14) | 0x21, 0x8c1, 0x11,
        INCR(3, 0x2380), 64, 2, 0,
        INCR(1, 0x3800), 4,
        NONINCR(2, 0x2390), 0x12345678, 0xabcdef01,
        INCR(1, 0x2c8), 0x100001,
        INCR(4, 0x1b00), 2, 12, 0xbeef, 0x1000f010
    };
    size_t count = sizeof(stream) / sizeof(stream[0]);
    if (!maxwell_execute(&c, stream, 11, write_gpu, memory) ||
        !maxwell_execute(&c, stream+11, count-11, write_gpu, memory) ||
        !maxwell_finish(&c, write_gpu, memory)) return 1;
    const u8 expected[] = {0, 0, 0, 0, 0x78, 0x56, 0x34, 0x12, 1, 0xef, 0xcd, 0xab, 0xef, 0xbe, 0, 0};
    if (memcmp(memory, expected, sizeof(expected)) || c.syncpoint != 1) return 2;
    const u32 clear[] = {
        INCR(7, 0x800), 2, 32, 8, 2, 0xd5, 0x1000, 1,
        INCR(4, 0x0d80), 0x3f800000, 0x3f000000, 0, 0x3f800000,
        INCR(1, 0x19d0), 0x3c
    };
    if (!maxwell_execute(&c, clear, sizeof(clear)/sizeof(clear[0]), write_gpu, memory) ||
        !maxwell_finish(&c, write_gpu, memory)) return 3;
    const u8 rgba[] = {255, 128, 0, 255};
    for (unsigned i = 32; i < 48; i += 4)
        if (memcmp(memory+i, rgba, sizeof(rgba))) return 4;
    for (unsigned i = 48; i < 64; ++i) if (memory[i]) return 5;
    c.timestamp = 0x123456789abcdef0ULL;
    const u32 timestamp[] = {INCR(4,0x1b00), 2, 48, 0xbeef, 0x0000f002};
    if (!maxwell_execute(&c,timestamp,sizeof(timestamp)/sizeof(timestamp[0]),write_gpu,memory)) return 19;
    const u8 report[] = {0,0,0,0, 0,0,0,0, 0xf0,0xde,0xbc,0x9a, 0x78,0x56,0x34,0x12};
    if (memcmp(memory+48,report,sizeof(report))) return 20;
    const u32 clipped_clear[] = {
        INCR(3,0x0e00), 1, (3u << 16) | 1, 1u << 16,
        INCR(1,0x10f8), 0x101,
        INCR(1,0x19d0), 0x3c
    };
    memset(memory+32, 0, 16);
    if (!maxwell_execute(&c,clipped_clear,sizeof(clipped_clear)/sizeof(clipped_clear[0]),write_gpu,memory))
        return 13;
    const u8 clipped_expected[] = {0,0,0,0, 255,128,0,255, 0,0,0,0, 0,0,0,0};
    if (memcmp(memory+32, clipped_expected, sizeof(clipped_expected))) return 14;
    const u32 draw[] = {INCR(1, 0x0d78), 3};
    if (maxwell_execute(&c, draw, 2, write_gpu, memory) || c.error_method != 0x0d78 ||
        c.syncpoint != 1) return 6;
    return test_draw();
}
