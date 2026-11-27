#ifndef SWITCHOS_TEGRA_X1_H
#define SWITCHOS_TEGRA_X1_H

#include "types.h"
#include "memory.h"

enum { TEGRA_CORE_COUNT = 4 };

/* Tegra X1 memory map (key regions for boot) */
#define TEGRA_IRAM_BASE        0x40000000
#define TEGRA_IRAM_SIZE        KB(256)

#define TEGRA_HOST1X_BASE      0x50000000
#define TEGRA_HOST1X_SIZE      KB(256)

#define TEGRA_DISPLAY_BASE     0x54200000
#define TEGRA_DISPLAY_SIZE     KB(256)

#define TEGRA_DSI_BASE         0x54300000
#define TEGRA_DSI_SIZE         KB(256)

#define TEGRA_CLK_RST_BASE     0x60006000
#define TEGRA_CLK_RST_SIZE     KB(4)

#define TEGRA_GPIO_BASE        0x6000D000
#define TEGRA_GPIO_SIZE        KB(4)

#define TEGRA_SDMMC4_BASE      0x700B0600
#define TEGRA_SDMMC4_SIZE      0x200

#define TEGRA_PMC_BASE         0x7000E400
#define TEGRA_PMC_SIZE         KB(4)

#define TEGRA_MC_BASE          0x70019000
#define TEGRA_MC_SIZE          KB(4)

#define TEGRA_FUSE_BASE        0x7000F800
#define TEGRA_FUSE_SIZE        KB(4)

#define TEGRA_SDRAM_BASE       0x80000000
#define TEGRA_SDRAM_SIZE       ((u64)4096 * 1024 * 1024)  /* 4GB - matches DramId=4 (Samsung 4GB) */

/* Framebuffer in SDRAM */
#define TEGRA_FB_BASE          0x80000000
#define TEGRA_FB_SIZE          (1280 * 720 * 4)

#define SWITCH_SCREEN_W        1280
#define SWITCH_SCREEN_H        720

#define DC_CMD_STATE_CONTROL    0x041
#define DC_CMD_DISPLAY_COMMAND  0x032
#define DC_WIN_AD_WIN_OPTIONS   0x0B80
#define DC_WINBUF_AD_START_ADDR 0x0BC0

typedef struct {
    u32 clk_rst_regs[1024];
    u32 pmc_regs[1024];
    u32 mc_regs[1024];
    u32 fuse_regs[1024];
    u32 host1x_regs[1024];
    u32 dc_regs[1024];
    u32 gpio_regs[1024];
    bool display_enabled;
    u64  fb_addr;
} TegraX1;

void tegra_init(TegraX1 *soc, MemBus *bus);
void tegra_select_core(u32 core_id);
bool tegra_irq_pending(void);
void tegra_set_timer_irq(bool asserted);

extern TegraX1 g_tegra;

#endif
