#include "bntx.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static void decode_bc4_block(const u8 *block, u8 *out) {
    u8 a0 = block[0], a1 = block[1];
    u8 alphas[8];
    alphas[0] = a0;
    alphas[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i <= 6; i++)
            alphas[i+1] = (u8)(((7-i)*a0 + i*a1 + 3) / 7);
    } else {
        for (int i = 1; i <= 4; i++)
            alphas[i+1] = (u8)(((5-i)*a0 + i*a1 + 2) / 5);
        alphas[6] = 0;
        alphas[7] = 255;
    }
    u64 bits = 0;
    for (int i = 0; i < 6; i++)
        bits |= (u64)block[2+i] << (8*i);
    for (int i = 0; i < 16; i++)
        out[i] = alphas[(bits >> (3*i)) & 7];
}

static u32 gob_offset(u32 x, u32 y) {
    return ((x / 32) * 256) + ((y / 2) * 64) + (((x % 32) / 16) * 32) + ((y % 2) * 16) + (x % 16);
}

int bntx_decode_bc4(const u8 *bntx_data, u32 bntx_size,
                    u8 *rgba_out, u32 fb_w, u32 fb_h) {
    if (bntx_size < 0x1008 || memcmp(bntx_data, "BNTX", 4) != 0)
        return -1;

    const u8 *brti = NULL;
    for (u32 i = 0; i < bntx_size - 4; i++) {
        if (memcmp(&bntx_data[i], "BRTI", 4) == 0) {
            brti = &bntx_data[i];
            break;
        }
    }
    if (!brti) return -1;

    u32 tex_w, tex_h;
    memcpy(&tex_w, brti + 0x24, 4);
    memcpy(&tex_h, brti + 0x28, 4);
    printf("[BNTX] Texture: %ux%u\n", tex_w, tex_h);

    const u8 *tex_data = bntx_data + 0x1000;
    u32 tex_data_size = bntx_size - 0x1000;

    u32 bw = (tex_w + 3) / 4;
    u32 bh = (tex_h + 3) / 4;

    u32 gob_bw = 8;
    u32 gob_bh = 8;
    u32 gob_cols = (bw + gob_bw - 1) / gob_bw;
    u32 gob_rows = (bh + gob_bh - 1) / gob_bh;

    u32 block_height = 1;
    while (block_height < gob_rows && block_height < 16)
        block_height *= 2;

    printf("[BNTX] Layout: %u GOB cols x %u GOB rows, block_height=%u\n",
           gob_cols, gob_rows, block_height);

    u8 *gray = calloc(tex_w * tex_h, 1);
    if (!gray) return -1;

    for (u32 by = 0; by < bh; by++) {
        for (u32 bx = 0; bx < bw; bx++) {
            u32 gc = bx / gob_bw;
            u32 gr = by / gob_bh;
            u32 lbx = bx % gob_bw;
            u32 lby = by % gob_bh;

            u32 block_row = gr / block_height;
            u32 gob_in_block = gr % block_height;
            u32 gob_base = (block_row * gob_cols * block_height +
                            gc * block_height + gob_in_block) * 512;
            u32 inner = gob_offset(lbx * 8, lby);
            u32 total = gob_base + inner;

            if (total + 8 > tex_data_size) continue;

            u8 pixels[16];
            decode_bc4_block(&tex_data[total], pixels);

            for (int py = 0; py < 4; py++) {
                for (int px = 0; px < 4; px++) {
                    u32 x = bx*4 + px, y = by*4 + py;
                    if (x < tex_w && y < tex_h)
                        gray[y * tex_w + x] = pixels[py*4 + px];
                }
            }
        }
    }

    memset(rgba_out, 0, fb_w * fb_h * 4);

    u32 scale = 2;
    u32 logo_w = tex_w * scale;
    u32 logo_h = tex_h * scale;
    u32 ox = (fb_w - logo_w) / 2;
    u32 oy = (fb_h - logo_h) / 2;

    for (u32 sy = 0; sy < logo_h; sy++) {
        for (u32 sx = 0; sx < logo_w; sx++) {
            u32 src_x = sx / scale;
            u32 src_y = sy / scale;
            u8 val = gray[src_y * tex_w + src_x];
            u32 dx = ox + sx, dy = oy + sy;
            if (dx < fb_w && dy < fb_h) {
                u32 idx = (dy * fb_w + dx) * 4;
                rgba_out[idx]   = val;
                rgba_out[idx+1] = val;
                rgba_out[idx+2] = val;
                rgba_out[idx+3] = 255;
            }
        }
    }

    free(gray);
    printf("[BNTX] Decoded and rendered %ux%u logo (scaled %ux) centered on %ux%u\n",
           tex_w, tex_h, scale, fb_w, fb_h);
    return 0;
}
