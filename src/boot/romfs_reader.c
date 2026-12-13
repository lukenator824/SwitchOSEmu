#include "romfs_reader.h"
#include <stdlib.h>
#include <string.h>

static RomfsFile slice(RomfsFile from, u64 off, u64 len) {
    if (off > from.size || len > from.size - off) return (RomfsFile){0};
    return (RomfsFile){from.data + off, (size_t)len};
}

static u64 little(const u8 *p, unsigned n) {
    u64 v = 0;
    while (n) v = v * 256 + p[--n];
    return v;
}

/* Look up each path component in the RomFS directory/file sibling lists. */
RomfsFile romfs_reader_find(const RomfsReader *db, const char *path) {
    u32 dir = 0;
    while (*path) {
        RomfsFile parent = slice(db->directories,dir,24);
        if (!parent.data) break;
        const char *slash = strchr(path,'/');
        size_t len = slash ? (size_t)(slash-path) : strlen(path);
        RomfsFile entries = slash ? db->directories : db->files;
        size_t header = slash ? 24 : 32;
        u32 entry = (u32)little(parent.data + (slash ? 8 : 12),4);
        bool found = false;
        for (size_t visited=0; entry!=UINT32_MAX && visited<=entries.size/header; ++visited) {
            RomfsFile e = slice(entries,entry,header);
            if (!e.data) break;
            RomfsFile name = slice(entries,(u64)entry+header,little(e.data+header-4,4));
            if (name.size == len && name.data && !memcmp(path,name.data,len)) {
                if (!slash) return slice(db->data,little(e.data+8,8),little(e.data+16,8));
                dir = entry;
                path = slash+1;
                found = true;
                break;
            }
            entry = (u32)little(e.data+4,4);
        }
        if (!found) break;
    }
    return (RomfsFile){0};
}

bool romfs_reader_open(RomfsReader *r, FILE *file, size_t size) {
    if (!file || size<80 || size>64*1024*1024) return false;
    *r=(RomfsReader){0};
    r->image=malloc(size);
    if (!r->image || fseek(file,0,SEEK_SET) || fread(r->image,1,size,file)!=size || little(r->image,8)!=80) {
        romfs_reader_close(r);
        return false;
    }
    RomfsFile image={r->image,size};
    r->directories=slice(image,little(r->image+24,8),little(r->image+32,8));
    r->files=slice(image,little(r->image+56,8),little(r->image+64,8));
    u64 off=little(r->image+72,8);
    r->data=slice(image,off,size-off);
    if (r->directories.size<24 || !r->files.data || !r->data.data) {
        romfs_reader_close(r);
        return false;
    }
    return true;
}

void romfs_reader_close(RomfsReader *r) {
    free(r->image);
    *r=(RomfsReader){0};
}

bool setup_romfs_read(FILE *file,size_t size,const char *path,u8 **out,size_t *out_size) {
    *out=NULL; *out_size=0;
    RomfsReader r;
    if (!romfs_reader_open(&r,file,size)) return false;
    RomfsFile member=romfs_reader_find(&r,path);
    if (member.data) {
        *out=malloc(member.size ? member.size : 1);
        if (*out) { memcpy(*out,member.data,member.size); *out_size=member.size; }
    }
    romfs_reader_close(&r);
    return *out!=NULL;
}
