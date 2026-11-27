#ifndef SWITCHOS_MEMORY_H
#define SWITCHOS_MEMORY_H

#include "types.h"
#include <stdio.h>

#define MEM_REGION_MAX 32

typedef u64 (*mmio_read_fn)(u64 addr, int size);
typedef void (*mmio_write_fn)(u64 addr, u64 val, int size);

typedef struct {
    u64 base;
    u64 size;
    u8 *data;
    bool readonly;
    bool is_mmio;
    mmio_read_fn  mmio_read;
    mmio_write_fn mmio_write;
    const char *name;
} MemRegion;

typedef struct {
    MemRegion regions[MEM_REGION_MAX];
    int region_count;
    /* Fast path for SDRAM (most accesses) */
    u8 *sdram_ptr;
    u64 sdram_base;
    u64 sdram_end;
} MemBus;

void mem_init(MemBus *bus);
int  mem_map_ram(MemBus *bus, u64 base, u64 size, const char *name);
int  mem_map_rom(MemBus *bus, u64 base, u64 size, const u8 *data, const char *name);
int  mem_map_mmio(MemBus *bus, u64 base, u64 size,
                  mmio_read_fn read_fn, mmio_write_fn write_fn, const char *name);

u8   mem_read8(MemBus *bus, u64 addr);
u16  mem_read16(MemBus *bus, u64 addr);
u32  mem_read32(MemBus *bus, u64 addr);
u64  mem_read64(MemBus *bus, u64 addr);
void mem_write8(MemBus *bus, u64 addr, u8 val);
void mem_write16(MemBus *bus, u64 addr, u16 val);
void mem_write32(MemBus *bus, u64 addr, u32 val);
void mem_write64(MemBus *bus, u64 addr, u64 val);

u8  *mem_get_ptr(MemBus *bus, u64 addr);
int  mem_load_file(MemBus *bus, u64 addr, const char *path);

extern MemBus g_bus;

/* Inline fast path for SDRAM-heavy workloads */
static inline u32 mem_read32_fast(MemBus *bus, u64 addr) {
    if (__builtin_expect(addr >= bus->sdram_base && addr < bus->sdram_end, 1)) {
        u32 val;
        __builtin_memcpy(&val, &bus->sdram_ptr[addr - bus->sdram_base], 4);
        return val;
    }
    return mem_read32(bus, addr);
}

static inline u64 mem_read64_fast(MemBus *bus, u64 addr) {
    if (__builtin_expect(addr >= bus->sdram_base && addr < bus->sdram_end, 1)) {
        u64 val;
        __builtin_memcpy(&val, &bus->sdram_ptr[addr - bus->sdram_base], 8);
        return val;
    }
    return mem_read64(bus, addr);
}

static inline void mem_write64_fast(MemBus *bus, u64 addr, u64 val) {
    if (__builtin_expect(addr >= bus->sdram_base && addr < bus->sdram_end, 1)) {
        __builtin_memcpy(&bus->sdram_ptr[addr - bus->sdram_base], &val, 8);
        return;
    }
    mem_write64(bus, addr, val);
}

static inline void mem_write32_fast(MemBus *bus, u64 addr, u32 val) {
    if (__builtin_expect(addr >= bus->sdram_base && addr < bus->sdram_end, 1)) {
        __builtin_memcpy(&bus->sdram_ptr[addr - bus->sdram_base], &val, 4);
        return;
    }
    mem_write32(bus, addr, val);
}

#endif
