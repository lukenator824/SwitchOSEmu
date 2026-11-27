#include "tegra_x1.h"
#include <stdio.h>
#include <string.h>

TegraX1 g_tegra;

#define GICD_BASE 0x50041000
#define GICC_BASE 0x50042000
#define GIC_SPURIOUS 1023
#define GIC_INTERRUPT_COUNT (32 + 6 * 32)

/* Banked GICv2 registers for local interrupts. The boot rendezvous uses SGIs. */
typedef struct {
    u8 priority[32];
    u8 sgi_sources[16];
    u32 pending_sgis;
    u32 enabled;
    u32 control;
    u32 priority_mask;
    u32 binary_point;
    u32 active;
    bool physical_timer;
} GicCpu;

static GicCpu gic_cpus[TEGRA_CORE_COUNT];
static u32 gic_core;
static u32 gic_distributor_control;
static u8 gic_spi_priority[GIC_INTERRUPT_COUNT - 32];
static u8 gic_spi_targets[GIC_INTERRUPT_COUNT - 32];
static u32 gic_spi_enabled[GIC_INTERRUPT_COUNT / 32 - 1];
static u8 sdmmc4_regs[TEGRA_SDMMC4_SIZE];

static u64 sdmmc4_read(u64 addr, int size) {
    u32 offset = (u32)(addr - TEGRA_SDMMC4_BASE);
    u64 value = 0;
    for (int i = 0; i < size && offset + i < TEGRA_SDMMC4_SIZE; i++)
        value |= (u64)sdmmc4_regs[offset + i] << (8 * i);
    return value;
}

static void sdmmc4_write(u64 addr, u64 value, int size) {
    u32 offset = (u32)(addr - TEGRA_SDMMC4_BASE);
    for (int i = 0; i < size && offset + i < TEGRA_SDMMC4_SIZE; i++)
        sdmmc4_regs[offset + i] = (u8)(value >> (8 * i));

    /* SDHCI reports the internal clock stable once the clock is enabled. */
    if (sdmmc4_regs[0x2c] & 1) sdmmc4_regs[0x2c] |= 2;
    else sdmmc4_regs[0x2c] &= ~2u;
}

static u8 *gicd_byte_reg(GicCpu *cpu, u32 off) {
    if (off >= 0x400 && off < 0x420) return &cpu->priority[off - 0x400];
    if (off >= 0x420 && off < 0x400 + GIC_INTERRUPT_COUNT)
        return &gic_spi_priority[off - 0x420];
    if (off >= 0x820 && off < 0x800 + GIC_INTERRUPT_COUNT)
        return &gic_spi_targets[off - 0x820];
    return NULL;
}

void tegra_select_core(u32 core_id) {
    gic_core = core_id;
}

void tegra_set_timer_irq(bool asserted) {
    gic_cpus[gic_core].physical_timer = asserted;
}

static u32 gic_pending(void) {
    GicCpu *cpu = &gic_cpus[gic_core];
    if (!(gic_distributor_control & cpu->control & 1) || cpu->active != GIC_SPURIOUS)
        return GIC_SPURIOUS;

    u32 best = GIC_SPURIOUS;
    u32 priority = cpu->priority_mask;
    for (u32 pending = cpu->pending_sgis; pending; pending &= pending-1) {
        u32 id = (u32)__builtin_ctz(pending);
        if (cpu->priority[id] < priority) {
            best = id;
            priority = cpu->priority[id];
        }
    }
    if (cpu->physical_timer && (cpu->enabled & (1u << 30)) &&
        cpu->priority[30] < priority)
        best = 30;
    return best;
}

bool tegra_irq_pending(void) {
    return gic_pending() != GIC_SPURIOUS;
}

static u64 gicd_read(u64 addr, int size) {
    GicCpu *cpu = &gic_cpus[gic_core];
    u32 off = (u32)(addr - GICD_BASE);
    if (gicd_byte_reg(cpu, off)) {
        u64 val = 0;
        for (int i = 0; i < size; i++) {
            u8 *reg = gicd_byte_reg(cpu, off + i);
            if (reg) val |= (u64)*reg << (8 * i);
        }
        return val;
    }
    if (off >= 0x800 && off + size <= 0x820) {
        u64 val = 0;
        for (int i = 0; i < size; i++)
            val |= 1ULL << (8 * i + gic_core);
        return val;
    }
    u32 enable_off = off & ~0x80u;
    if (enable_off >= 0x100 && enable_off < 0x100 + GIC_INTERRUPT_COUNT / 8) {
        u32 bank = (enable_off - 0x100) / 4;
        return bank ? gic_spi_enabled[bank - 1] : cpu->enabled;
    }
    if (off == 0x000) return gic_distributor_control;
    if (off == 0x004) return ((TEGRA_CORE_COUNT - 1) << 5) | (GIC_INTERRUPT_COUNT / 32 - 1);
    return 0;
}

static void gicd_write(u64 addr, u64 val, int size) {
    GicCpu *cpu = &gic_cpus[gic_core];
    u32 off = (u32)(addr - GICD_BASE);
    if (gicd_byte_reg(cpu, off)) {
        for (int i = 0; i < size; i++) {
            u8 *reg = gicd_byte_reg(cpu, off + i);
            if (reg) *reg = (u8)(val >> (8 * i));
        }
        return;
    }
    u32 enable_off = off & ~0x80u;
    if (enable_off >= 0x100 && enable_off < 0x100 + GIC_INTERRUPT_COUNT / 8) {
        u32 bank = (enable_off - 0x100) / 4;
        u32 *enabled = bank ? &gic_spi_enabled[bank - 1] : &cpu->enabled;
        if (off & 0x80) *enabled &= ~(u32)val;
        else *enabled |= (u32)val;
        cpu->enabled |= 0xFFFFu; /* SGIs are always enabled. */
        return;
    }
    switch (off) {
    case 0x000: gic_distributor_control = val & 1; break;
    case 0x280:
        cpu->pending_sgis &= ~(u32)val;
        for (u32 id = 0; id < 16; id++)
            if (val & (1u << id)) cpu->sgi_sources[id] = 0;
        break;
    case 0xF00: {
        u32 filter = (val >> 24) & 3;
        u32 targets = (val >> 16) & 0xFF;
        u32 self = 1u << gic_core;
        if (filter == 1) targets = ~self;
        if (filter == 2) targets = self;
        if (filter == 3) return;
        for (u32 target = 0; target < TEGRA_CORE_COUNT; target++)
            if (targets & (1u << target)) {
                gic_cpus[target].sgi_sources[val & 0xF] |= (u8)self;
                gic_cpus[target].pending_sgis |= 1u << (val & 0xf);
            }
        break;
    }
    }
}

static u64 gicc_read(u64 addr, int size) {
    (void)size;
    GicCpu *cpu = &gic_cpus[gic_core];
    switch (addr - GICC_BASE) {
    case 0x00: return cpu->control;
    case 0x04: return cpu->priority_mask;
    case 0x08: return cpu->binary_point;
    case 0x0C: {
        u32 id = gic_pending();
        if (id == GIC_SPURIOUS) return id;
        if (id < 16) {
            u32 source = (u32)__builtin_ctz(cpu->sgi_sources[id]);
            cpu->sgi_sources[id] &= ~(1u << source);
            if (!cpu->sgi_sources[id]) cpu->pending_sgis &= ~(1u << id);
            cpu->active = id | (source << 10);
        } else {
            cpu->active = id;
        }
        return cpu->active;
    }
    case 0x18: return gic_pending();
    default: return 0;
    }
}

static void gicc_write(u64 addr, u64 val, int size) {
    (void)size;
    GicCpu *cpu = &gic_cpus[gic_core];
    switch (addr - GICC_BASE) {
    case 0x00: cpu->control = val & 1; break;
    case 0x04: cpu->priority_mask = val & 0xFF; break;
    case 0x08: cpu->binary_point = val & 7; break;
    case 0x10:
        if ((val & 0x1FFF) == cpu->active) cpu->active = GIC_SPURIOUS;
        break;
    }
}

static u64 clk_rst_read(u64 addr, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_CLK_RST_BASE);
    if (off / 4 < 1024)
        return g_tegra.clk_rst_regs[off / 4];
    return 0;
}

static void clk_rst_write(u64 addr, u64 val, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_CLK_RST_BASE);
    if (off / 4 < 1024)
        g_tegra.clk_rst_regs[off / 4] = (u32)val;
}

static u64 pmc_read(u64 addr, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_PMC_BASE);
    if (off / 4 < 1024)
        return g_tegra.pmc_regs[off / 4];
    return 0;
}

static void pmc_write(u64 addr, u64 val, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_PMC_BASE);
    if (off / 4 < 1024)
        g_tegra.pmc_regs[off / 4] = (u32)val;
}

static u64 mc_read(u64 addr, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_MC_BASE);
    if (off / 4 < 1024)
        return g_tegra.mc_regs[off / 4];
    return 0;
}

static void mc_write(u64 addr, u64 val, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_MC_BASE);
    if (off / 4 < 1024)
        g_tegra.mc_regs[off / 4] = (u32)val;
}

static u64 fuse_read(u64 addr, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_FUSE_BASE);
    switch (off) {
    case 0x100: return 0x01;  /* FUSE_PRODUCTION_MODE */
    case 0x108: return 0x07;  /* FUSE_SKU_INFO - Erista retail */
    case 0x110: return 0x04;  /* FUSE_FA */
    case 0x1A0: return 0x83;  /* FUSE_SOC_SPEEDO_1 */
    }
    if (off / 4 < 1024)
        return g_tegra.fuse_regs[off / 4];
    return 0;
}

static void fuse_write(u64 addr, u64 val, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_FUSE_BASE);
    if (off / 4 < 1024)
        g_tegra.fuse_regs[off / 4] = (u32)val;
}

static u64 host1x_read(u64 addr, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_HOST1X_BASE);
    if (off / 4 < 1024)
        return g_tegra.host1x_regs[off / 4];
    return 0;
}

static void host1x_write(u64 addr, u64 val, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_HOST1X_BASE);
    if (off / 4 < 1024)
        g_tegra.host1x_regs[off / 4] = (u32)val;
}

static u64 dc_read(u64 addr, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_DISPLAY_BASE) / 4;
    if (off < 1024)
        return g_tegra.dc_regs[off];
    return 0;
}

static void dc_write(u64 addr, u64 val, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_DISPLAY_BASE) / 4;
    if (off < 1024)
        g_tegra.dc_regs[off] = (u32)val;

    if (off == DC_CMD_STATE_CONTROL && (val & 1)) {
        g_tegra.display_enabled = true;
        if (DC_WINBUF_AD_START_ADDR < 1024) {
            u32 fb = g_tegra.dc_regs[DC_WINBUF_AD_START_ADDR];
            if (fb)
                g_tegra.fb_addr = fb;
            printf("[DC] Display activated, FB @ 0x%08x\n", fb);
        } else {
            printf("[DC] Display activated\n");
        }
    }
}

static u64 gpio_read(u64 addr, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_GPIO_BASE);
    if (off / 4 < 1024)
        return g_tegra.gpio_regs[off / 4];
    return 0;
}

static void gpio_write(u64 addr, u64 val, int size) {
    (void)size;
    u32 off = (u32)(addr - TEGRA_GPIO_BASE);
    if (off / 4 < 1024)
        g_tegra.gpio_regs[off / 4] = (u32)val;
}

void tegra_init(TegraX1 *soc, MemBus *bus) {
    memset(soc, 0, sizeof(*soc));
    soc->fb_addr = TEGRA_FB_BASE;
    memset(gic_cpus, 0, sizeof(gic_cpus));
    memset(gic_spi_priority, 0, sizeof(gic_spi_priority));
    memset(gic_spi_targets, 0, sizeof(gic_spi_targets));
    memset(gic_spi_enabled, 0, sizeof(gic_spi_enabled));
    memset(sdmmc4_regs, 0, sizeof(sdmmc4_regs));
    gic_core = 0;
    gic_distributor_control = 0;
    for (u32 core = 0; core < TEGRA_CORE_COUNT; core++) {
        gic_cpus[core].enabled = 0xFFFF;
        gic_cpus[core].active = GIC_SPURIOUS;
    }

    /* Initialize MC (Memory Controller) registers for 4GB DRAM (matches DramId=4) */
    /* MC_EMEM_CFG (0x50): total external memory size in MiB */
    soc->mc_regs[0x50 / 4] = (u32)(TEGRA_SDRAM_SIZE / MB(1));
    /* MC_EMEM_ADR_CFG (0x54): number of DRAM devices */
    soc->mc_regs[0x54 / 4] = 0x01;      /* 2 devices (rank interleaved) */
    /* MC_EMEM_ADR_CFG_DEV0 (0x58): device 0 config */
    soc->mc_regs[0x58 / 4] = 0x00000000;
    /* MC_EMEM_ADR_CFG_DEV1 (0x5C): device 1 config */
    soc->mc_regs[0x5C / 4] = 0x00000000;
    /* MC_SECURITY_CFG0 (0x70): security config */
    soc->mc_regs[0x70 / 4] = 0x00100000; /* DRAM accessible */
    /* MC_SECURITY_CFG1 (0x74): security limit */
    soc->mc_regs[0x74 / 4] = 0x00100000;

    mem_map_ram(bus, TEGRA_IRAM_BASE, TEGRA_IRAM_SIZE, "IRAM");
    mem_map_ram(bus, TEGRA_SDRAM_BASE, TEGRA_SDRAM_SIZE, "SDRAM");

    mem_map_mmio(bus, TEGRA_CLK_RST_BASE, TEGRA_CLK_RST_SIZE,
                 clk_rst_read, clk_rst_write, "CLK_RST");
    mem_map_mmio(bus, TEGRA_PMC_BASE, TEGRA_PMC_SIZE,
                 pmc_read, pmc_write, "PMC");
    mem_map_mmio(bus, TEGRA_MC_BASE, TEGRA_MC_SIZE,
                 mc_read, mc_write, "MC");
    mem_map_mmio(bus, TEGRA_FUSE_BASE, TEGRA_FUSE_SIZE,
                 fuse_read, fuse_write, "FUSE");
    mem_map_mmio(bus, TEGRA_HOST1X_BASE, TEGRA_HOST1X_SIZE,
                 host1x_read, host1x_write, "HOST1X");
    mem_map_mmio(bus, GICD_BASE, KB(4), gicd_read, gicd_write, "GICD");
    mem_map_mmio(bus, GICC_BASE, KB(4), gicc_read, gicc_write, "GICC");
    mem_map_mmio(bus, TEGRA_DISPLAY_BASE, TEGRA_DISPLAY_SIZE,
                 dc_read, dc_write, "DISPLAY");
    mem_map_mmio(bus, TEGRA_GPIO_BASE, TEGRA_GPIO_SIZE,
                 gpio_read, gpio_write, "GPIO");
    mem_map_mmio(bus, TEGRA_SDMMC4_BASE, TEGRA_SDMMC4_SIZE,
                 sdmmc4_read, sdmmc4_write, "SDMMC4");
}
