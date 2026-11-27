#ifndef SWITCHOS_PROGRAM_H
#define SWITCHOS_PROGRAM_H

#include "types.h"
#include <stddef.h>

typedef struct {
    u32 offset;
    u32 size;
    u8 *data;
} ProgramSegment;

typedef struct {
    u64 title_id;
    char name[17];
    u8 priority;
    u8 core;
    u8 mmu_flags;
    u32 version;
    u32 system_resource_size;
    u32 acid_flags;
    u32 stack_size;
    u32 *capabilities;
    size_t capability_count;
    u8 *service_access;
    size_t service_access_size;
    u8 *service_access_limit;
    size_t service_access_limit_size;
    ProgramSegment segments[3];
    u32 bss_size;
    u8 *bss;
} ProgramImage;

int program_load_exefs(ProgramImage *image, const char *directory);
void program_free(ProgramImage *image);

#endif
