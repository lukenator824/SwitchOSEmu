#include "memory.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

MemBus g_bus;

void mem_init(MemBus *bus) {
    memset(bus, 0, sizeof(*bus));
}

static MemRegion *find_region(MemBus *bus, u64 addr) {
    for (int i = 0; i < bus->region_count; i++) {
        MemRegion *r = &bus->regions[i];
        if (addr >= r->base && addr < r->base + r->size)
            return r;
    }
    return NULL;
}

int mem_map_ram(MemBus *bus, u64 base, u64 size, const char *name) {
    if (bus->region_count >= MEM_REGION_MAX) return -1;
    MemRegion *r = &bus->regions[bus->region_count++];
    r->base = base;
    r->size = size;
    r->data = calloc(1, size);
    if (!r->data) return -1;
    r->readonly = false;
    r->is_mmio = false;
    r->name = name;
    if (size > bus->sdram_end - bus->sdram_base) {
        bus->sdram_ptr = r->data;
        bus->sdram_base = base;
        bus->sdram_end = base + size;
    }
    printf("[MEM] Mapped RAM: %s @ 0x%09llx (0x%llx bytes)\n",
           name, (unsigned long long)base, (unsigned long long)size);
    return 0;
}

int mem_map_rom(MemBus *bus, u64 base, u64 size, const u8 *data, const char *name) {
    if (bus->region_count >= MEM_REGION_MAX) return -1;
    MemRegion *r = &bus->regions[bus->region_count++];
    r->base = base;
    r->size = size;
    r->data = malloc(size);
    if (!r->data) return -1;
    if (data)
        memcpy(r->data, data, size);
    else
        memset(r->data, 0, size);
    r->readonly = true;
    r->is_mmio = false;
    r->name = name;
    printf("[MEM] Mapped ROM: %s @ 0x%09llx (0x%llx bytes)\n",
           name, (unsigned long long)base, (unsigned long long)size);
    return 0;
}

int mem_map_mmio(MemBus *bus, u64 base, u64 size,
                 mmio_read_fn read_fn, mmio_write_fn write_fn, const char *name) {
    if (bus->region_count >= MEM_REGION_MAX) return -1;
    MemRegion *r = &bus->regions[bus->region_count++];
    r->base = base;
    r->size = size;
    r->data = NULL;
    r->is_mmio = true;
    r->mmio_read = read_fn;
    r->mmio_write = write_fn;
    r->name = name;
    printf("[MEM] Mapped MMIO: %s @ 0x%09llx (0x%llx bytes)\n",
           name, (unsigned long long)base, (unsigned long long)size);
    return 0;
}

u8 mem_read8(MemBus *bus, u64 addr) {
    MemRegion *r = find_region(bus, addr);
    if (!r) return 0;
    if (r->is_mmio) return (u8)r->mmio_read(addr, 1);
    return r->data[addr - r->base];
}

u16 mem_read16(MemBus *bus, u64 addr) {
    MemRegion *r = find_region(bus, addr);
    if (!r) return 0;
    if (r->is_mmio) return (u16)r->mmio_read(addr, 2);
    u64 off = addr - r->base;
    u16 val;
    memcpy(&val, &r->data[off], 2);
    return val;
}

u32 mem_read32(MemBus *bus, u64 addr) {
    MemRegion *r = find_region(bus, addr);
    if (!r) return 0;
    if (r->is_mmio) return (u32)r->mmio_read(addr, 4);
    u64 off = addr - r->base;
    u32 val;
    memcpy(&val, &r->data[off], 4);
    return val;
}

u64 mem_read64(MemBus *bus, u64 addr) {
    MemRegion *r = find_region(bus, addr);
    if (!r) return 0;
    if (r->is_mmio) return r->mmio_read(addr, 8);
    u64 off = addr - r->base;
    u64 val;
    memcpy(&val, &r->data[off], 8);
    return val;
}

void mem_write8(MemBus *bus, u64 addr, u8 val) {
    MemRegion *r = find_region(bus, addr);
    if (!r) return;
    if (r->is_mmio) { r->mmio_write(addr, val, 1); return; }
    if (r->readonly) return;
    r->data[addr - r->base] = val;
}

void mem_write16(MemBus *bus, u64 addr, u16 val) {
    MemRegion *r = find_region(bus, addr);
    if (!r) return;
    if (r->is_mmio) { r->mmio_write(addr, val, 2); return; }
    if (r->readonly) return;
    u64 off = addr - r->base;
    memcpy(&r->data[off], &val, 2);
}

void mem_write32(MemBus *bus, u64 addr, u32 val) {
    MemRegion *r = find_region(bus, addr);
    if (!r) return;
    if (r->is_mmio) { r->mmio_write(addr, val, 4); return; }
    if (r->readonly) return;
    u64 off = addr - r->base;
    memcpy(&r->data[off], &val, 4);
}

void mem_write64(MemBus *bus, u64 addr, u64 val) {
    MemRegion *r = find_region(bus, addr);
    if (!r) return;
    if (r->is_mmio) { r->mmio_write(addr, val, 8); return; }
    if (r->readonly) return;
    u64 off = addr - r->base;
    memcpy(&r->data[off], &val, 8);
}

u8 *mem_get_ptr(MemBus *bus, u64 addr) {
    MemRegion *r = find_region(bus, addr);
    if (!r || r->is_mmio) return NULL;
    return &r->data[addr - r->base];
}

int mem_load_file(MemBus *bus, u64 addr, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("[MEM] Failed to open: %s\n", path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    MemRegion *r = find_region(bus, addr);
    if (!r || r->is_mmio) {
        fclose(f);
        return -1;
    }

    u64 off = addr - r->base;
    if (off + (u64)size > r->size) {
        printf("[MEM] File too large for region\n");
        fclose(f);
        return -1;
    }

    size_t read = fread(&r->data[off], 1, (size_t)size, f);
    fclose(f);
    printf("[MEM] Loaded %zu bytes from %s to 0x%09llx\n",
           read, path, (unsigned long long)addr);
    return 0;
}
