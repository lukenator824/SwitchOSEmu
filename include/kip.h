#ifndef SWITCHOS_KIP_H
#define SWITCHOS_KIP_H

#include "types.h"

#define KIP1_MAGIC 0x3150494B  /* "KIP1" */

typedef struct {
    u32 out_offset;
    u32 out_size;
    u32 compressed_size;
    u32 attribute;
} KipSegment;

typedef struct {
    u32 magic;
    char name[12];
    u64 title_id;
    u32 process_category;
    u8  main_thread_priority;
    u8  default_core;
    u8  reserved;
    u8  flags;
    KipSegment segments[6];
    u32 capabilities[32];
} KipHeader;

typedef struct {
    KipHeader header;
    u8 *text;
    u32 text_size;
    u8 *rodata;
    u32 rodata_size;
    u8 *data;
    u32 data_size;
    u32 bss_size;
} KipImage;

int  kip_load(KipImage *kip, const u8 *data, u32 size);
void kip_free(KipImage *kip);

int  blz_decompress(const u8 *compressed, u32 compressed_size, u8 *decompressed, u32 decompressed_size);

#endif
