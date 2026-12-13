#ifndef SWITCHOS_ROMFS_READER_H
#define SWITCHOS_ROMFS_READER_H

#include "types.h"
#include <stdio.h>

typedef struct { const u8 *data; size_t size; } RomfsFile;
typedef struct {
    u8 *image;
    RomfsFile directories, files, data;
} RomfsReader;

bool romfs_reader_open(RomfsReader *reader, FILE *romfs, size_t size);
void romfs_reader_close(RomfsReader *reader);
RomfsFile romfs_reader_find(const RomfsReader *reader, const char *path);
bool setup_romfs_read(FILE *romfs, size_t size, const char *path, u8 **out, size_t *out_size);

#endif
