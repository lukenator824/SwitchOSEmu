#include "kip.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* KIP BLZ streams decode backwards from a footer after an optional prefix. */
static u32 read_le32(const u8 *p) {
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

int blz_decompress(const u8 *compressed, u32 compressed_size, u8 *out, u32 out_size) {
    if (compressed_size < 12 || compressed_size > out_size) return -1;
    const u8 *footer = compressed + compressed_size - 12;
    u32 span = read_le32(footer), header = read_le32(footer + 4);
    u32 additional = read_le32(footer + 8);
    if (span > compressed_size || header < 12 || header > span ||
        additional != out_size - compressed_size) return -1;
    memcpy(out, compressed, compressed_size);
    u32 base = compressed_size - span, src = span - header, dst = span + additional;
    while (dst) {
        if (!src) return -1;
        u8 control = out[base + --src];
        for (int bit = 7; bit >= 0 && dst; --bit) {
            if (control & (1u << bit)) {
                if (src < 2) return -1;
                src -= 2;
                u16 ref = (u16)out[base + src] | (u16)out[base + src + 1] << 8;
                u32 length = (ref >> 12) + 3, distance = (ref & 0xfff) + 3;
                if (length > dst) length = dst;
                dst -= length;
                if (distance > span + additional - dst ||
                    length > span + additional - dst - distance) return -1;
                for (u32 j = 0; j < length; ++j)
                    out[base + dst + j] = out[base + dst + j + distance];
            } else {
                if (!src) return -1;
                out[base + --dst] = out[base + --src];
            }
        }
    }
    return 0;
}

int kip_load(KipImage *kip, const u8 *data, u32 size) {
    memset(kip, 0, sizeof(*kip));
    if (size < sizeof(KipHeader)) return -1;
    memcpy(&kip->header, data, sizeof(KipHeader));
    if (kip->header.magic != KIP1_MAGIC) return -1;

    const u8 *src = data + sizeof(KipHeader);
    u32 remaining = size - sizeof(KipHeader);
    u8 **segments[] = { &kip->text, &kip->rodata, &kip->data };
    u32 *sizes[] = { &kip->text_size, &kip->rodata_size, &kip->data_size };
    for (unsigned i = 0; i < 3; ++i) {
        const KipSegment *seg = &kip->header.segments[i];
        *sizes[i] = seg->out_size;
        if (seg->compressed_size > remaining ||
            (!seg->out_size && seg->compressed_size)) goto fail;
        if (seg->out_size) {
            *segments[i] = calloc(1, seg->out_size);
            if (!*segments[i]) goto fail;
            if (kip->header.flags & (1u << i)) {
                if (blz_decompress(src, seg->compressed_size, *segments[i], seg->out_size)) goto fail;
            } else {
                if (seg->compressed_size > seg->out_size) goto fail;
                memcpy(*segments[i], src, seg->compressed_size);
            }
        }
        src += seg->compressed_size;
        remaining -= seg->compressed_size;
    }
    kip->bss_size = kip->header.segments[3].out_size;
    printf("[KIP] Loaded %.12s: .text=%u .rodata=%u .data=%u .bss=%u\n",
           kip->header.name, kip->text_size, kip->rodata_size, kip->data_size, kip->bss_size);
    return 0;
fail:
    kip_free(kip);
    return -1;
}

void kip_free(KipImage *kip) {
    free(kip->text);
    free(kip->rodata);
    free(kip->data);
    memset(kip, 0, sizeof(*kip));
}
