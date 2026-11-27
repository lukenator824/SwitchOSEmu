#ifndef SWITCHOS_CONTENT_H
#define SWITCHOS_CONTENT_H

#include "types.h"
#include <stddef.h>

typedef struct {
    char *path;
    u64 title_id;
    char type[16];
    unsigned key_area;
} ContentEntry;

typedef struct {
    ContentEntry *entries;
    size_t count;
} ContentIndex;

int content_index_load(ContentIndex *index, const char *directory, const char *key_path,
                       const char *hactool_path);
const ContentEntry *content_find(const ContentIndex *index, u64 title_id, const char *type);
void content_index_free(ContentIndex *index);

#endif
