#include "boot.h"
#include "display.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

void boot_init(BootState *state) {
    memset(state, 0, sizeof(*state));
    state->stage = BOOT_STAGE_BROM;
}

int boot_load_firmware(BootState *state, const char *path) {
    if (!path) return -1;
    strncpy(state->firmware_path, path, sizeof(state->firmware_path) - 1);
    if (mem_load_file(&g_bus, TEGRA_IRAM_BASE, path) == 0) {
        state->firmware_loaded = true;
        printf("[BOOT] Firmware loaded from: %s\n", path);
        return 0;
    }
    return -1;
}

static void fb_clear(MemBus *bus, u32 color) {
    u8 *fb = mem_get_ptr(bus, TEGRA_FB_BASE);
    if (!fb) return;
    u32 *pixels = (u32 *)fb;
    for (int i = 0; i < SWITCH_SCREEN_W * SWITCH_SCREEN_H; i++)
        pixels[i] = color;
}

static void fb_set_pixel(MemBus *bus, int x, int y, u32 color) {
    if (x < 0 || x >= SWITCH_SCREEN_W || y < 0 || y >= SWITCH_SCREEN_H) return;
    u8 *fb = mem_get_ptr(bus, TEGRA_FB_BASE);
    if (!fb) return;
    u32 *pixels = (u32 *)fb;
    pixels[y * SWITCH_SCREEN_W + x] = color;
}

static void fb_fill_rect(MemBus *bus, int x, int y, int w, int h, u32 color) {
    for (int dy = 0; dy < h; dy++)
        for (int dx = 0; dx < w; dx++)
            fb_set_pixel(bus, x + dx, y + dy, color);
}

static void fb_fill_circle(MemBus *bus, int cx, int cy, int r, u32 color) {
    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++)
            if (dx * dx + dy * dy <= r * r)
                fb_set_pixel(bus, cx + dx, cy + dy, color);
}

static void fb_fill_rounded_rect(MemBus *bus, int x, int y, int w, int h, int r, u32 color) {
    fb_fill_rect(bus, x + r, y, w - 2 * r, h, color);
    fb_fill_rect(bus, x, y + r, r, h - 2 * r, color);
    fb_fill_rect(bus, x + w - r, y + r, r, h - 2 * r, color);
    fb_fill_circle(bus, x + r, y + r, r, color);
    fb_fill_circle(bus, x + w - r - 1, y + r, r, color);
    fb_fill_circle(bus, x + r, y + h - r - 1, r, color);
    fb_fill_circle(bus, x + w - r - 1, y + h - r - 1, r, color);
}

/*
 * Draws the Nintendo Switch logo:
 * Two Joy-Con-shaped halves forming the Switch icon.
 * Left Joy-Con (dark) and Right Joy-Con (dark) with
 * a circular button on each side.
 */
static void draw_switch_logo(MemBus *bus, int cx, int cy, float alpha) {
    if (alpha <= 0.0f) return;

    u8 a = (u8)(alpha * 255);
    u32 logo_color = (a << 24) | 0x2D2D2D;    /* dark gray, ABGR */
    u32 btn_color  = (a << 24) | 0x1A1A1A;    /* darker circle */
    u32 screen_color = (a << 24) | 0x000000;   /* black screen area */

    int jc_w = 42;
    int jc_h = 100;
    int screen_w = 68;
    int screen_h = 80;
    int corner_r = 14;
    int btn_r = 8;

    int total_w = jc_w + screen_w + jc_w;
    int lx = cx - total_w / 2;
    int ty = cy - jc_h / 2;

    /* Left Joy-Con */
    fb_fill_rounded_rect(bus, lx, ty, jc_w + corner_r, jc_h, corner_r, logo_color);

    /* Right Joy-Con */
    int rx = lx + jc_w + screen_w - corner_r;
    fb_fill_rounded_rect(bus, rx, ty, jc_w + corner_r, jc_h, corner_r, logo_color);

    /* Screen area (black) */
    int sx = lx + jc_w;
    int sy = ty + (jc_h - screen_h) / 2;
    fb_fill_rect(bus, sx, sy, screen_w, screen_h, screen_color);

    /* Left stick/button */
    fb_fill_circle(bus, lx + jc_w / 2, cy - 12, btn_r, btn_color);

    /* Right stick/button */
    fb_fill_circle(bus, lx + jc_w + screen_w + jc_w / 2, cy + 12, btn_r, btn_color);
}

/*
 * Simple 5x7 font for rendering "Nintendo Switch" text.
 * Each character is a 5-wide, 7-tall bitmap.
 */
static const u8 font_5x7[][7] = {
    ['N'] = {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11},
    ['i'] = {0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E},
    ['n'] = {0x00, 0x00, 0x16, 0x19, 0x11, 0x11, 0x11},
    ['t'] = {0x04, 0x04, 0x0E, 0x04, 0x04, 0x04, 0x03},
    ['e'] = {0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E},
    ['d'] = {0x01, 0x01, 0x0D, 0x13, 0x11, 0x11, 0x0F},
    ['o'] = {0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E},
    ['S'] = {0x0E, 0x11, 0x10, 0x0E, 0x01, 0x11, 0x0E},
    ['w'] = {0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A},
    ['c'] = {0x00, 0x00, 0x0E, 0x11, 0x10, 0x11, 0x0E},
    ['h'] = {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x11},
    [' '] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    ['T'] = {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    ['M'] = {0x11, 0x1B, 0x15, 0x11, 0x11, 0x11, 0x11},
};

static void draw_char(MemBus *bus, int x, int y, char ch, u32 color, int scale) {
    u8 idx = (u8)ch;
    if (idx >= 128) return;
    const u8 *glyph = font_5x7[idx];
    for (int row = 0; row < 7; row++) {
        for (int col = 0; col < 5; col++) {
            if (glyph[row] & (0x10 >> col)) {
                fb_fill_rect(bus, x + col * scale, y + row * scale, scale, scale, color);
            }
        }
    }
}

static void draw_text(MemBus *bus, const char *text, int x, int y, u32 color, int scale) {
    int cx = x;
    for (const char *p = text; *p; p++) {
        draw_char(bus, cx, y, *p, color, scale);
        cx += 6 * scale;
    }
}

static int text_width(const char *text, int scale) {
    int len = 0;
    while (*text++) len++;
    return len * 6 * scale;
}

void boot_render_logo(MemBus *bus) {
    fb_clear(bus, 0xFF000000);  /* black, full alpha (ABGR) */
    draw_switch_logo(bus, SWITCH_SCREEN_W / 2, SWITCH_SCREEN_H / 2 - 30, 1.0f);

    u32 white = 0xFFFFFFFF;
    const char *line1 = "Nintendo Switch";
    int tw = text_width(line1, 3);
    draw_text(bus, line1, (SWITCH_SCREEN_W - tw) / 2, SWITCH_SCREEN_H / 2 + 50, white, 3);

    const char *line2 = "TM";
    draw_text(bus, line2, (SWITCH_SCREEN_W + tw) / 2 + 4, SWITCH_SCREEN_H / 2 + 44, white, 1);
}

int boot_step(BootState *state, Arm64Cpu *cpu, MemBus *bus, TegraX1 *soc) {
    state->ticks++;

    switch (state->stage) {
    case BOOT_STAGE_BROM:
        printf("[BOOT] === BROM Stage ===\n");
        printf("[BOOT] Tegra X1 Boot ROM initializing...\n");
        printf("[BOOT] Reading FUSE_PRODUCTION_MODE: 0x%llx\n",
               (unsigned long long)mem_read32(bus, TEGRA_FUSE_BASE + 0x100));
        printf("[BOOT] SKU: 0x%llx (Erista retail)\n",
               (unsigned long long)mem_read32(bus, TEGRA_FUSE_BASE + 0x108));

        if (state->firmware_loaded) {
            printf("[BOOT] Package1 found in IRAM, preparing CPU...\n");
            cpu_reset(cpu, TEGRA_IRAM_BASE);
        } else {
            printf("[BOOT] No firmware loaded - using built-in demo boot\n");
        }
        state->stage = BOOT_STAGE_PACKAGE1;
        break;

    case BOOT_STAGE_PACKAGE1:
        printf("[BOOT] === Package1 Stage ===\n");
        printf("[BOOT] Initializing SDRAM...\n");
        printf("[BOOT] Configuring clock & reset controller...\n");
        mem_write32(bus, TEGRA_CLK_RST_BASE + 0x00, 0x80000000);
        printf("[BOOT] Initializing display controller...\n");

        if (state->firmware_loaded) {
            cpu_run(cpu, 10000);
            printf("[BOOT] Executed %llu cycles\n", (unsigned long long)cpu->cycle_count);
        }

        state->stage = BOOT_STAGE_LOGO;
        break;

    case BOOT_STAGE_LOGO:
        printf("[BOOT] === Logo Display Stage ===\n");
        printf("[BOOT] Setting up framebuffer at 0x%08X\n", TEGRA_FB_BASE);

        boot_render_logo(bus);

        soc->display_enabled = true;
        soc->fb_addr = TEGRA_FB_BASE;

        mem_write32(bus, TEGRA_DISPLAY_BASE + DC_WINBUF_AD_START_ADDR * 4, TEGRA_FB_BASE);
        mem_write32(bus, TEGRA_DISPLAY_BASE + DC_CMD_STATE_CONTROL * 4, 1);

        printf("[BOOT] Nintendo Switch logo displayed!\n");
        state->stage = BOOT_STAGE_HORIZON;
        break;

    case BOOT_STAGE_HORIZON:
        printf("[BOOT] === Horizon OS Stage ===\n");
        printf("[BOOT] Horizon microkernel would load here...\n");
        printf("[BOOT] (Not yet implemented - staying on boot logo)\n");
        state->stage = BOOT_STAGE_DONE;
        break;

    case BOOT_STAGE_DONE:
        return 1;
    }

    return 0;
}
