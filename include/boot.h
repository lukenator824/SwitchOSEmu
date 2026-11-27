#ifndef SWITCHOS_BOOT_H
#define SWITCHOS_BOOT_H

#include "types.h"
#include "arm64.h"
#include "memory.h"
#include "tegra_x1.h"

typedef enum {
    BOOT_STAGE_BROM,
    BOOT_STAGE_PACKAGE1,
    BOOT_STAGE_LOGO,
    BOOT_STAGE_HORIZON,
    BOOT_STAGE_DONE
} BootStage;

typedef struct {
    BootStage stage;
    u64 ticks;
    bool firmware_loaded;
    char firmware_path[512];
} BootState;

void boot_init(BootState *state);
int  boot_load_firmware(BootState *state, const char *path);
int  boot_step(BootState *state, Arm64Cpu *cpu, MemBus *bus, TegraX1 *soc);
void boot_render_logo(MemBus *bus);

#endif
