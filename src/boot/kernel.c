#include "kernel.h"
#include "tegra_x1.h"
#include "display.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

int horizon_init(HorizonState *state) {
    memset(state, 0, sizeof(*state));
    return 0;
}

int horizon_load_kernel(HorizonState *state, const char *kernel_path) {
    FILE *f = fopen(kernel_path, "rb");
    if (!f) {
        printf("[HORIZON] Failed to open kernel: %s\n", kernel_path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    state->kernel_bin = malloc(size);
    if (!state->kernel_bin) { fclose(f); return -1; }

    fread(state->kernel_bin, 1, size, f);
    fclose(f);
    state->kernel_size = (u32)size;
    state->kernel_loaded = true;

    printf("[HORIZON] Kernel loaded: %u bytes\n", state->kernel_size);

    /* Parse kernel header - first 4 bytes are branch instruction */
    u32 branch_insn;
    memcpy(&branch_insn, state->kernel_bin, 4);
    if ((branch_insn & 0xFC000000) == 0x14000000) {
        u32 offset = (branch_insn & 0x03FFFFFF) << 2;
        printf("[HORIZON] Kernel entry branch offset: 0x%X\n", offset);
    }

    return 0;
}

int horizon_load_ini1(HorizonState *state, const char *ini1_path) {
    FILE *f = fopen(ini1_path, "rb");
    if (!f) {
        printf("[HORIZON] Failed to open INI1: %s\n", ini1_path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    state->ini1_bin = malloc(size);
    if (!state->ini1_bin) { fclose(f); return -1; }

    fread(state->ini1_bin, 1, size, f);
    fclose(f);
    state->ini1_size = (u32)size;

    printf("[HORIZON] INI1 loaded: %u bytes\n", state->ini1_size);
    return 0;
}

int horizon_load_package2(HorizonState *state, const char *pk2_dir) {
    char path[1024];

    snprintf(path, sizeof(path), "%s/Kernel.bin", pk2_dir);
    if (horizon_load_kernel(state, path) != 0) return -1;

    snprintf(path, sizeof(path), "%s/INI1.bin", pk2_dir);
    horizon_load_ini1(state, path);

    /* Load boot logo BNTX */
    snprintf(path, sizeof(path), "%s/../boot_logo/LogoMoonUSen.bntx", pk2_dir);
    FILE *logo_f = fopen(path, "rb");
    if (logo_f) {
        fseek(logo_f, 0, SEEK_END);
        long lsz = ftell(logo_f);
        fseek(logo_f, 0, SEEK_SET);
        state->boot_logo_bntx = malloc(lsz);
        if (state->boot_logo_bntx) {
            fread(state->boot_logo_bntx, 1, lsz, logo_f);
            state->boot_logo_size = (u32)lsz;
            printf("[HORIZON] Boot logo loaded: %u bytes (BNTX)\n", state->boot_logo_size);
        }
        fclose(logo_f);
    } else {
        printf("[HORIZON] Boot logo not found at %s\n", path);
    }

    /* Load boot.kip1 from extracted INI1 */
    snprintf(path, sizeof(path), "%s/../ini1/boot.kip1", pk2_dir);
    FILE *f = fopen(path, "rb");
    if (!f) {
        /* Try alternate path */
        snprintf(path, sizeof(path), "%s/boot.kip1", pk2_dir);
        f = fopen(path, "rb");
    }
    if (f) {
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        u8 *data = malloc(size);
        if (data) {
            fread(data, 1, size, f);
            if (kip_load(&state->boot_kip, data, (u32)size) == 0) {
                state->boot_kip_loaded = true;
            }
            free(data);
        }
        fclose(f);
    }

    return 0;
}

void horizon_handle_svc(HorizonState *state, Arm64Cpu *cpu, u32 svc_id) {
    state->svc_count++;

    switch (svc_id) {
    case 0x01: /* SetHeapSize */
        cpu->x[0] = 0;  /* Result: success */
        cpu->x[1] = 0x40000000; /* heap address */
        break;
    case 0x02: /* SetMemoryPermission */
        cpu->x[0] = 0;
        break;
    case 0x03: /* SetMemoryAttribute */
        cpu->x[0] = 0;
        break;
    case 0x04: /* MapMemory */
        cpu->x[0] = 0;
        break;
    case 0x06: /* QueryMemory */
        cpu->x[0] = 0;
        cpu->x[1] = 0; /* page info */
        break;
    case 0x07: /* ExitProcess */
        printf("[SVC] ExitProcess called\n");
        cpu->halted = true;
        break;
    case 0x08: /* CreateThread */
        cpu->x[0] = 0;
        cpu->x[1] = 0x1000; /* thread handle */
        break;
    case 0x09: /* StartThread */
        cpu->x[0] = 0;
        break;
    case 0x0B: /* SleepThread */
        break;
    case 0x13: /* MapSharedMemory */
        cpu->x[0] = 0;
        break;
    case 0x15: /* CreateTransferMemory */
        cpu->x[0] = 0;
        cpu->x[1] = 0x2000; /* handle */
        break;
    case 0x16: /* CloseHandle */
        cpu->x[0] = 0;
        break;
    case 0x18: /* WaitSynchronization */
        cpu->x[0] = 0;
        cpu->x[1] = 0; /* index */
        break;
    case 0x1A: /* ArbitrateLock */
    case 0x1B: /* ArbitrateUnlock */
        cpu->x[0] = 0;
        break;
    case 0x1F: /* ConnectToNamedPort */
        cpu->x[0] = 0;
        cpu->x[1] = 0x3000; /* session handle */
        break;
    case 0x21: /* SendSyncRequest */
        cpu->x[0] = 0;
        break;
    case 0x26: /* GetInfo */
        cpu->x[0] = 0;
        cpu->x[1] = 0;
        break;
    case 0x27: /* FlushEntireDataCache */
        break;
    case 0x29: /* GetResourceLimitLimitValue */
        cpu->x[0] = 0;
        cpu->x[1] = 0x10000;
        break;
    case 0x2A: /* GetResourceLimitCurrentValue */
        cpu->x[0] = 0;
        cpu->x[1] = 0;
        break;
    case 0x40: /* CreateSession */
        cpu->x[0] = 0;
        cpu->x[1] = 0x4000;
        cpu->x[2] = 0x4001;
        break;
    case 0x41: /* AcceptSession */
        cpu->x[0] = 0;
        cpu->x[1] = 0x5000;
        break;
    case 0x43: /* ReplyAndReceive */
        cpu->x[0] = 0;
        cpu->x[1] = 0;
        break;
    case 0x55: /* QueryIoMapping */
        /* Return the physical address as-is for MMIO */
        cpu->x[0] = 0;
        cpu->x[1] = cpu->x[1]; /* address stays same in our flat memory model */
        break;
    default:
        if (state->svc_count <= 50) {
            printf("[SVC] Unhandled SVC #0x%02X at PC=0x%llx\n",
                   svc_id, (unsigned long long)cpu->pc);
        }
        cpu->x[0] = 0;
        break;
    }
}

/*
 * Search for the boot logo in boot.kip1's .rodata section.
 *
 * The Nintendo Switch boot logo is stored as a raw RGBA or
 * RGBX bitmap (1280x720 or smaller centered). We search for
 * recognizable patterns:
 * - Large blocks of 0x00 (black background)
 * - Followed by non-zero pixel data (the logo)
 * - The data is typically aligned to a large boundary
 */
const u8 *horizon_find_boot_logo(HorizonState *state, u32 *out_size) {
    if (!state->boot_kip_loaded) return NULL;

    u8 *search_data = state->boot_kip.rodata;
    u32 search_size = state->boot_kip.rodata_size;

    if (!search_data || search_size == 0) {
        /* Try .data section */
        search_data = state->boot_kip.data;
        search_size = state->boot_kip.data_size;
    }

    if (!search_data || search_size == 0) return NULL;

    printf("[HORIZON] Searching for boot logo in boot.kip1 (%u bytes)...\n", search_size);

    /* The boot logo in Horizon is stored as a JPEG or raw framebuffer data.
     * Look for JPEG header (FF D8 FF) first */
    for (u32 i = 0; i + 3 < search_size; i++) {
        if (search_data[i] == 0xFF && search_data[i+1] == 0xD8 && search_data[i+2] == 0xFF) {
            /* Found JPEG header - find the end (FF D9) */
            for (u32 j = i + 3; j + 1 < search_size; j++) {
                if (search_data[j] == 0xFF && search_data[j+1] == 0xD9) {
                    u32 jpeg_size = j - i + 2;
                    printf("[HORIZON] Found JPEG boot logo at offset 0x%X (%u bytes)\n", i, jpeg_size);
                    *out_size = jpeg_size;
                    return &search_data[i];
                }
            }
        }
    }

    /* Look for raw RGBA data - large aligned block roughly framebuffer-sized.
     * A 308x350 logo at 4bpp = ~430K, or a 1280x720 framebuffer = ~3.6MB */
    u32 expected_sizes[] = {
        1280 * 720 * 4,    /* Full framebuffer RGBA */
        1280 * 720 * 3,    /* Full framebuffer RGB */
        308 * 350 * 4,     /* Logo-sized RGBA */
        256 * 256 * 4,     /* Smaller logo */
        0
    };

    for (int s = 0; expected_sizes[s] != 0; s++) {
        u32 target = expected_sizes[s];
        if (target > search_size) continue;

        /* Look for aligned blocks of this size */
        for (u32 i = 0; i + target <= search_size; i += 0x1000) {
            /* Check if this looks like pixel data: not all zeros, has some structure */
            int nonzero = 0;
            int zero_runs = 0;
            for (u32 j = 0; j < 4096 && j < target; j += 4) {
                u32 pixel;
                memcpy(&pixel, &search_data[i + j], 4);
                if (pixel != 0) nonzero++;
                else zero_runs++;
            }
            if (nonzero > 100 && zero_runs > 100) {
                printf("[HORIZON] Potential raw logo at offset 0x%X (size %u, %dx pattern)\n",
                       i, target, nonzero);
                *out_size = target;
                return &search_data[i];
            }
        }
    }

    printf("[HORIZON] Boot logo not found in .rodata, searching all sections...\n");

    /* Search .text section too (sometimes resources are in unexpected places) */
    if (state->boot_kip.text && state->boot_kip.text_size > 0) {
        search_data = state->boot_kip.text;
        search_size = state->boot_kip.text_size;
        for (u32 i = 0; i + 3 < search_size; i++) {
            if (search_data[i] == 0xFF && search_data[i+1] == 0xD8 && search_data[i+2] == 0xFF) {
                for (u32 j = i + 3; j + 1 < search_size; j++) {
                    if (search_data[j] == 0xFF && search_data[j+1] == 0xD9) {
                        u32 jpeg_size = j - i + 2;
                        printf("[HORIZON] Found JPEG in .text at offset 0x%X (%u bytes)\n", i, jpeg_size);
                        *out_size = jpeg_size;
                        return &search_data[i];
                    }
                }
            }
        }
    }

    return NULL;
}
