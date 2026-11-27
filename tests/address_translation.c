#include "arm64.h"
#include "memory.h"

/* Run AT through the instruction decoder, including translated instruction fetch. */
static u64 translate(Arm64Cpu *cpu, u32 instruction, u64 va) {
    cpu->pc = 0x1000;
    cpu->x[0] = va;
    mem_write32(&g_bus, 0x1000, instruction);
    cpu_step(cpu);
    return cpu->par_el1;
}

int main(void) {
    Arm64Cpu cpu;
    mem_init(&g_bus);
    if (mem_map_ram(&g_bus, 0x1000, 0x4000, "translation test")) return 1;
    cpu_init(&cpu);
    cpu_reset(&cpu, 0x1000);
    cpu.mmu_enabled = true;
    cpu.ttbr0_el1 = 0x2000;
    cpu.tcr_el1 = 43; /* 21-bit VA, single level-3 table */
    cpu.mair_el1 = 0xff00;
    mem_write64(&g_bus, 0x2008, 0x1403);
    const u64 page = 0x3000 | (1 << 10) | (3 << 8) | (1 << 6) | (1 << 2) | 3;
    mem_write64(&g_bus, 0x2018, page);
    const u32 s1e0w = 0xd5087860;
    if (translate(&cpu, s1e0w, 0x3abc) != 0xff00000000003980ULL) return 2;
    mem_write64(&g_bus, 0x2018, page | (1 << 7));
    if (translate(&cpu, s1e0w, 0x3000) != 31) return 3;
    mem_write64(&g_bus, 0x2018, page & ~(1 << 6));
    if (translate(&cpu, s1e0w, 0x3000) != 31) return 4;
    if (translate(&cpu, s1e0w, 0x4000) != 15) return 5;
    return 0;
}
