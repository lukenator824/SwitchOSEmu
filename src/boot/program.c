#include "program.h"
#include <limits.h>
#include <lz4.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static u32 read32(const u8 *p) {
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

static u64 read64(const u8 *p) {
    return (u64)read32(p) | (u64)read32(p + 4) << 32;
}

static bool in_range(size_t offset, size_t length, size_t total) {
    return offset <= total && length <= total - offset;
}

static u8 *read_file(const char *directory, const char *name, size_t *size) {
    size_t length = strlen(directory) + strlen(name) + 2;
    char *path = malloc(length);
    if (!path) return NULL;
    snprintf(path, length, "%s/%s", directory, name);
    FILE *file = fopen(path, "rb");
    free(path);
    if (!file) return NULL;
    if (fseek(file, 0, SEEK_END) != 0) { fclose(file); return NULL; }
    long end = ftell(file);
    if (end <= 0 || fseek(file, 0, SEEK_SET) != 0) { fclose(file); return NULL; }
    u8 *data = malloc((size_t)end);
    if (!data) { fclose(file); return NULL; }
    if (fread(data, 1, (size_t)end, file) != (size_t)end) {
        free(data);
        fclose(file);
        return NULL;
    }
    fclose(file);
    *size = (size_t)end;
    return data;
}

void program_free(ProgramImage *image) {
    for (size_t i = 0; i < 3; i++) free(image->segments[i].data);
    free(image->bss);
    free(image->capabilities);
    free(image->service_access);
    free(image->service_access_limit);
    memset(image, 0, sizeof(*image));
}

static int parse_npdm(ProgramImage *image, const u8 *data, size_t size) {
    if (size < 0x80 || memcmp(data, "META", 4) != 0) return -1;
    u32 aci_offset = read32(data + 0x70);
    u32 aci_size = read32(data + 0x74);
    u32 acid_offset = read32(data + 0x78);
    u32 acid_size = read32(data + 0x7c);
    if (!in_range(aci_offset, aci_size, size) || aci_size < 0x40 ||
        !in_range(acid_offset, acid_size, size) || acid_size < 0x240 ||
        memcmp(data + aci_offset, "ACI0", 4) != 0 ||
        memcmp(data + acid_offset + 0x200, "ACID", 4) != 0) return -1;
    const u8 *aci = data + aci_offset;
    u32 kac_offset = read32(aci + 0x30);
    u32 kac_size = read32(aci + 0x34);
    if ((kac_size & 3) || !in_range(kac_offset, kac_size, aci_size)) return -1;

    const u8 *acid = data + acid_offset;
    u32 sac_offset = read32(aci + 0x28), sac_size = read32(aci + 0x2c);
    u32 limit_offset = read32(acid + 0x228), limit_size = read32(acid + 0x22c);
    if (!in_range(sac_offset, sac_size, aci_size) ||
        !in_range(limit_offset, limit_size, acid_size)) return -1;
    if (sac_size) {
        image->service_access = malloc(sac_size);
        if (!image->service_access) return -1;
        memcpy(image->service_access, aci + sac_offset, sac_size);
        image->service_access_size = sac_size;
    }
    if (limit_size) {
        image->service_access_limit = malloc(limit_size);
        if (!image->service_access_limit) return -1;
        memcpy(image->service_access_limit, acid + limit_offset, limit_size);
        image->service_access_limit_size = limit_size;
    }

    image->title_id = read64(aci + 0x10);
    memcpy(image->name, data + 0x20, 16);
    image->name[16] = '\0';
    image->mmu_flags = data[0x0c];
    image->system_resource_size = read32(data + 0x14);
    image->version = read32(data + 0x18);
    image->acid_flags = read32(data + acid_offset + 0x20c);
    image->priority = data[0x0e];
    image->core = data[0x0f];
    image->stack_size = read32(data + 0x1c);
    image->capability_count = kac_size / 4;
    if (image->capability_count) {
        image->capabilities = calloc(image->capability_count, sizeof(u32));
        if (!image->capabilities) return -1;
        for (size_t i = 0; i < image->capability_count; i++)
            image->capabilities[i] = read32(aci + kac_offset + 4 * i);
    }
    return 0;
}

static int parse_nso(ProgramImage *image, const u8 *data, size_t size) {
    if (size < 0x100 || memcmp(data, "NSO0", 4) != 0) return -1;
    u32 flags = read32(data + 0x0c);
    for (size_t i = 0; i < 3; i++) {
        const u8 *header = data + 0x10 + i * 0x10;
        u32 file_offset = read32(header);
        u32 memory_offset = read32(header + 4);
        u32 decompressed_size = read32(header + 8);
        u32 stored_size = flags & (1u << i) ? read32(data + 0x60 + i * 4) : decompressed_size;
        if (!decompressed_size || decompressed_size > INT_MAX || stored_size > INT_MAX ||
            !in_range(file_offset, stored_size, size) ||
            (u64)memory_offset + decompressed_size > UINT32_MAX) return -1;
        for (size_t j = 0; j < i; j++) {
            const ProgramSegment *other = &image->segments[j];
            if ((u64)memory_offset < (u64)other->offset + other->size &&
                (u64)other->offset < (u64)memory_offset + decompressed_size) return -1;
        }
        ProgramSegment *segment = &image->segments[i];
        segment->offset = memory_offset;
        segment->size = decompressed_size;
        segment->data = malloc(decompressed_size);
        if (!segment->data) return -1;
        if (flags & (1u << i)) {
            if (LZ4_decompress_safe((const char *)data + file_offset, (char *)segment->data,
                                    (int)stored_size, (int)decompressed_size) != (int)decompressed_size)
                return -1;
        } else {
            memcpy(segment->data, data + file_offset, decompressed_size);
        }
    }
    image->bss_size = read32(data + 0x3c);
    if ((u64)image->segments[2].offset + image->segments[2].size + image->bss_size > UINT32_MAX)
        return -1;
    if (image->bss_size) {
        image->bss = calloc(1, image->bss_size);
        if (!image->bss) return -1;
    }
    return 0;
}

int program_load_exefs(ProgramImage *image, const char *directory) {
    ProgramImage loaded = {0};
    size_t npdm_size, nso_size;
    u8 *npdm = read_file(directory, "main.npdm", &npdm_size);
    u8 *nso = read_file(directory, "main", &nso_size);
    int result = npdm && nso && parse_npdm(&loaded, npdm, npdm_size) == 0 &&
                 parse_nso(&loaded, nso, nso_size) == 0 ? 0 : -1;
    free(npdm);
    free(nso);
    if (result != 0) {
        program_free(&loaded);
        return -1;
    }
    program_free(image);
    *image = loaded;
    return 0;
}
