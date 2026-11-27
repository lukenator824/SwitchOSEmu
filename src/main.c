#include "types.h"
#include "arm64.h"
#include "memory.h"
#include "tegra_x1.h"
#include "display.h"
#include "boot.h"
#include "kernel.h"
#include "kip.h"
#include "bntx.h"
#include "program.h"
#include "loader_probe.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <SDL.h>

static void print_banner(void) {
    printf("╔══════════════════════════════════════════╗\n");
    printf("║       SwitchOS Emulator v0.2.0           ║\n");
    printf("║   Nintendo Switch Firmware Boot Emu      ║\n");
    printf("║   Tegra X1 (ARM Cortex-A57) / Horizon OS ║\n");
    printf("╚══════════════════════════════════════════╝\n\n");
}

static void print_usage(const char *argv0) {
    printf("Usage: %s [--headless] [--firmware DIR --keys FILE --hactool FILE] [extracted_pk2_dir]\n", argv0);
    printf("       %s --inspect-exefs DIR\n\n", argv0);
    printf("  --inspect-exefs DIR  Validate and decompress a program's main NSO and NPDM\n");
    printf("  --probe-loader     Test host-initiated SVCs in the guest Loader context\n");
    printf("  --probe-create DIR Test creating a process from an extracted ExeFS\n");
    printf("  --launch-exefs DIR Attempt to load and start an extracted program\n");
    printf("  --romfs FILE       Decrypted RomFS for the launched program\n");
    printf("  --system-version FILE  Extracted 256-byte SystemVersion archive file\n");
    printf("  --shared-font FILE Extracted standard BFTTF font file\n");
    printf("  --extended-font FILE Extracted Nintendo extended BFTTF font file\n");
    printf("  --firmware DIR     Directory containing firmware NCA archives\n");
    printf("  --keys FILE        Keyset used to inspect the archives\n");
    printf("  --hactool FILE     Path to the hactool executable\n\n");
    printf("  extracted_pk2_dir  Path to directory containing:\n");
    printf("                     - Kernel.bin (decrypted Horizon kernel)\n");
    printf("                     - INI1.bin (initial process bundle)\n");
    printf("                     - ../ini1/boot.kip1 (boot sysmodule)\n\n");
    printf("Example:\n");
    printf("  %s extracted/pk2\n\n", argv0);
    printf("Controls:\n");
    printf("  ESC / Close window  -  Quit\n\n");
}

static void save_bmp(const char *path, const u8 *pixels_rgba, int w, int h) {
    FILE *bmp = fopen(path, "wb");
    if (!bmp) return;
    int row_size = w * 3;
    int pad = (4 - (row_size % 4)) % 4;
    int img_size = (row_size + pad) * h;
    int file_size = 54 + img_size;
    u8 header[54] = {0};
    header[0] = 'B'; header[1] = 'M';
    header[2] = file_size; header[3] = file_size >> 8;
    header[4] = file_size >> 16; header[5] = file_size >> 24;
    header[10] = 54;
    header[14] = 40;
    header[18] = w; header[19] = w >> 8;
    header[22] = h; header[23] = h >> 8;
    header[26] = 1; header[28] = 24;
    header[34] = img_size; header[35] = img_size >> 8;
    header[36] = img_size >> 16; header[37] = img_size >> 24;
    fwrite(header, 1, 54, bmp);
    u8 padding[3] = {0};
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) {
            int idx = (y * w + x) * 4;
            u8 bgr[3] = {pixels_rgba[idx+2], pixels_rgba[idx+1], pixels_rgba[idx]};
            fwrite(bgr, 1, 3, bmp);
        }
        if (pad) fwrite(padding, 1, pad, bmp);
    }
    fclose(bmp);
    printf("[EMU] Saved %s\n", path);
}

/* Execute one instruction on `cpu`, applying the SMC/WFE/cache/spin intercepts.
   Returns true if the core hit WFE/WFI and should yield to the other cores. */
static bool step_one(Arm64Cpu *cpu, Arm64Cpu cores[TEGRA_CORE_COUNT], HorizonState *horizon, LoaderProbe *probe) {
    if (!(cpu->pstate & 0x80) && tegra_irq_pending()) {
        cpu_take_irq(cpu);
    }
    if (loader_probe_step(probe, cpu)) return false;
    u64 phys_pc = mmu_translate(cpu, cpu->pc);
    u32 insn = mem_read32_fast(&g_bus, phys_pc);

    /* Count guest system calls. The CPU dispatches them to Horizon's vector. */
    if ((insn & 0xFFE0001F) == 0xD4000001) {
        if (horizon->svc_count++ == 0) {
            printf("[KERNEL] First guest SVC: core %u, EL%u, PC=0x%llx\n",
                   cpu->core_id, (cpu->pstate >> 2) & 3, (unsigned long long)cpu->pc);
        }
    }

    /* Intercept SMC (Secure Monitor Call) */
    if ((insn & 0xFFE0001F) == 0xD4000003) {
        u64 func_id = cpu->x[0];
        u64 arg1 = cpu->x[1], arg2 = cpu->x[2], arg3 = cpu->x[3];
        cpu->x[0] = 0; cpu->x[1] = 0; cpu->x[2] = 0; cpu->x[3] = 0;

        if (func_id == 0xC4000003) { /* PSCI CPU_ON (64-bit) */
            if (arg1 >= TEGRA_CORE_COUNT || (arg2 & 3) != 0) {
                cpu->x[0] = (u64)-2; /* INVALID_PARAMETERS */
            } else if (cores[arg1].active) {
                cpu->x[0] = (u64)-4; /* ALREADY_ON */
            } else {
                Arm64Cpu *target = &cores[arg1];
                cpu_reset(target, arg2);
                target->core_id = (u32)arg1;
                target->x[0] = arg3;
                target->active = true;
                printf("[PSCI] Started core %u at 0x%llx\n", target->core_id,
                       (unsigned long long)arg2);
            }
        } else if (func_id == 0xC3000002 || func_id == 0xC3000004) {
            switch (arg1) {
            case 1: cpu->x[1] = 0; break;
            case 2: cpu->x[1] = 4; break;
            case 3: cpu->x[1] = 44; break; /* Security engine user interrupt */
            case 5: cpu->x[1] = 0; break;
            case 6: cpu->x[1] = 1; break;
            case 7: cpu->x[1] = 0; break;
            case 10: cpu->x[1] = 1; break;
            case 11: cpu->x[1] = 0; break;
            case 12: cpu->x[1] = 0x0002; break;
            case 13: cpu->x[1] = 0; break;
            case 14: cpu->x[1] = 0; break;
            case 18: cpu->x[1] = 0; break;
            case 19: cpu->x[1] = 0; break;
            default:
                printf("[SMC] GetConfig unknown item %llu\n", (unsigned long long)arg1);
                break;
            }
        } else if (func_id == 0xC3000005) {
            static u64 rng_state = 0x123456789abcdef0ULL;
            u64 out[7];
            for (int w = 0; w < 7; w++) {
                rng_state ^= rng_state << 13;
                rng_state ^= rng_state >> 7;
                rng_state ^= rng_state << 17;
                out[w] = rng_state;
            }
            cpu->x[1] = out[0]; cpu->x[2] = out[1];
            cpu->x[3] = out[2]; cpu->x[4] = out[3];
            cpu->x[5] = out[4]; cpu->x[6] = out[5];
            cpu->x[7] = out[6];
        } else if (func_id == 0xC3000008) {
            u64 reg_addr = arg1;
            MemRegion *r = NULL;
            for (int ri = 0; ri < g_bus.region_count; ri++) {
                if (reg_addr >= g_bus.regions[ri].base &&
                    reg_addr < g_bus.regions[ri].base + g_bus.regions[ri].size) {
                    r = &g_bus.regions[ri];
                    break;
                }
            }
            u32 cur = r ? mem_read32(&g_bus, reg_addr) : 0;
            if (arg2 != 0 && r) {
                u32 nv = (cur & ~(u32)arg2) | ((u32)arg3 & (u32)arg2);
                mem_write32(&g_bus, reg_addr, nv);
            }
            cpu->x[1] = cur;
        } else {
            static int smc_unk_prints = 0;
            if (smc_unk_prints < 100) {
                smc_unk_prints++;
                printf("[SMC] core%u func=0x%llx (X1=0x%llx X2=0x%llx X3=0x%llx)\n",
                       cpu->core_id, (unsigned long long)func_id,
                       (unsigned long long)arg1, (unsigned long long)arg2,
                       (unsigned long long)arg3);
            }
        }
        cpu->pc += 4;
        cpu->cycle_count++;
        return false;
    }

    /* WFE/WFI - yield to the other cores (they may post the event we await) */
    if (insn == 0xD503205F || insn == 0xD503207F) {
        cpu->pc += 4;
        cpu->cycle_count++;
        return true;
    }

    /* Stop on a branch-to-self so the guest assertion remains visible. */
    if (insn == 0x14000000) {
        static int panic_prints = 0;
        if (panic_prints < 3) {
            panic_prints++;
            printf("[PANIC] core%u B . at PC=0x%llx X0=0x%llx X1=0x%llx X8=0x%llx X19=0x%llx X20=0x%llx\n",
                   cpu->core_id, (unsigned long long)cpu->pc,
                   (unsigned long long)cpu->x[0], (unsigned long long)cpu->x[1],
                   (unsigned long long)cpu->x[8], (unsigned long long)cpu->x[19],
                   (unsigned long long)cpu->x[20]);
            for (u64 a = cpu->pc - 0x30; a <= cpu->pc + 0x8; a += 4)
                printf("[PANIC]   0x%llx: 0x%08x%s\n", (unsigned long long)a,
                       mem_read32(&g_bus, mmu_translate(cpu, a)), a==cpu->pc?" <==":"");
        }
        cpu->halted = true;
        return false;
    }

    /* Detect tight cache maintenance loops and skip them */
    if ((insn & 0xFFF80000) == 0xD5080000) {
        u32 next1 = mem_read32(&g_bus, mmu_translate(cpu, cpu->pc + 4));
        u32 next2 = mem_read32(&g_bus, mmu_translate(cpu, cpu->pc + 8));
        if ((next1 & 0xFFE0001F) == 0x6B00001F &&
            (next2 & 0xFF000010) == 0x54000000) {
            s32 boffset = ((s32)(next2 & 0x00FFFFE0) << 8) >> 11;
            if (boffset < 0) {
                u64 scan_pc = cpu->pc;
                for (int s = 0; s < 32; s++) {
                    scan_pc += 4;
                    u32 si = mem_read32(&g_bus, mmu_translate(cpu, scan_pc));
                    if (si == 0xD65F03C0) {
                        cpu->pc = scan_pc;
                        cpu->cycle_count += 1000;
                        return false;
                    }
                }
            }
        }
    }

    cpu_step_instruction(cpu, insn);
    return false;
}

static bool render_kernel_boot(Arm64Cpu *cpu, HorizonState *horizon, LoaderProbe *probe, bool headless) {
    if (!horizon->kernel_loaded) return true;

    printf("\n[KERNEL] Loading Horizon kernel at physical 0x%llx...\n",
           (unsigned long long)KERNEL_LOAD_PADDR);

    /* Load kernel into SDRAM */
    u32 copy_size = horizon->kernel_size;
    if (copy_size > TEGRA_SDRAM_SIZE - 0x60000) {
        copy_size = TEGRA_SDRAM_SIZE - 0x60000;
    }

    u8 *sdram = mem_get_ptr(&g_bus, KERNEL_LOAD_PADDR);
    if (sdram) {
        memcpy(sdram, horizon->kernel_bin, copy_size);
        printf("[KERNEL] Copied %u bytes kernel to SDRAM\n", copy_size);
    }

    /* Load INI1 right after kernel, as the secure monitor would */
    if (horizon->ini1_bin && horizon->ini1_size > 0) {
        u64 ini1_paddr = KERNEL_LOAD_PADDR + copy_size;
        u8 *ini1_dest = mem_get_ptr(&g_bus, ini1_paddr);
        if (ini1_dest && ini1_paddr + horizon->ini1_size <= TEGRA_SDRAM_BASE + TEGRA_SDRAM_SIZE) {
            memcpy(ini1_dest, horizon->ini1_bin, horizon->ini1_size);
            printf("[KERNEL] Copied %u bytes INI1 to SDRAM at 0x%llx\n",
                   horizon->ini1_size, (unsigned long long)ini1_paddr);
        }
    }

    /* The primary boots at the cold entry. PSCI supplies the warm entry and
       context for each secondary core. */
    Arm64Cpu cores[TEGRA_CORE_COUNT];
    for (u32 c = 0; c < TEGRA_CORE_COUNT; c++) {
        cpu_init(&cores[c]);
        cpu_reset(&cores[c], KERNEL_LOAD_PADDR);
        cores[c].core_id = c;
        cores[c].active = (c == 0);   /* only core 0 runs until core 0 starts the rest */
        /* distinct early stacks so the cores don't clobber each other before
           the kernel assigns per-core stacks */
        cores[c].sp = KERNEL_STACK_TOP - (u64)c * 0x20000;
        cores[c].x[0] = 0;
        cores[c].x[1] = KERNEL_LOAD_PADDR + copy_size;
    }
    (void)cpu;  /* the single cpu from main is superseded by the core array */

    printf("[KERNEL] 4 cores reset: PC=0x%llx; round-robin execution (max 5B cycles)...\n\n",
           (unsigned long long)cores[0].pc);

    const u64 MAX_CYCLES = 5000000000ULL;
    const int QUANTUM = 2000;   /* instructions per core before switching */
    u64 total = 0;
    u64 next_progress = 50000000ULL;
    u32 next_events = headless ? 0 : SDL_GetTicks() + 16;

    while (total < MAX_CYCLES) {
        if (!headless && (s32)(SDL_GetTicks() - next_events) >= 0) {
            next_events = SDL_GetTicks() + 16;
            if (!display_poll_events()) return false;
        }
        bool any_active = false;
        for (u32 c = 0; c < TEGRA_CORE_COUNT; c++) {
            Arm64Cpu *cc = &cores[c];
            if (cc->halted || !cc->active) continue;
            any_active = true;
            tegra_select_core(c);
            for (int q = 0; q < QUANTUM; q++) {
                cc->system_counter = total;
                tegra_set_timer_irq(cpu_physical_timer_pending(cc));
                static u64 rb[48]; static int ri=0; static int dumped=0;
                if (cc->core_id==0) rb[(ri++)&47]=cc->pc;
                u64 pre = cc->pc;
                bool yield = step_one(cc, cores, horizon, probe);
                if (cc->core_id==0 && cc->pc < 0x1000 && pre >= 0x1000 && !dumped) {
                    dumped=1;
                    printf("[DERAIL] to 0x%llx from 0x%llx X0=0x%llx X1=0x%llx X8=0x%llx X9=0x%llx X16=0x%llx X17=0x%llx\n",
                           (unsigned long long)cc->pc,(unsigned long long)pre,
                           (unsigned long long)cc->x[0],(unsigned long long)cc->x[1],
                           (unsigned long long)cc->x[8],(unsigned long long)cc->x[9],
                           (unsigned long long)cc->x[16],(unsigned long long)cc->x[17]);
                    for(u64 a=pre-0x1c;a<=pre+0x8;a+=4)
                        printf("[DERAIL]   0x%llx: 0x%08x\n",(unsigned long long)a,
                               mem_read32(&g_bus,mmu_translate(cc,a)));
                }
                total++;
                if (yield || cc->halted) break;
            }
        }
        if (total >= next_progress) {
            next_progress += 50000000ULL;
            printf("[KERNEL] %lluM cyc | c0 PC=0x%llx c1 PC=0x%llx c2 PC=0x%llx c3 PC=0x%llx\n",
                   (unsigned long long)(total / 1000000),
                   (unsigned long long)cores[0].pc, (unsigned long long)cores[1].pc,
                   (unsigned long long)cores[2].pc, (unsigned long long)cores[3].pc);
        }
        if (!any_active) {
            printf("[KERNEL] all cores halted at %llu cycles\n", (unsigned long long)total);
            break;
        }
    }

    printf("[KERNEL] Executed %llu cycles, %llu SVCs dispatched to Horizon\n",
           (unsigned long long)total,
           (unsigned long long)horizon->svc_count);
    return true;
}

int main(int argc, char *argv[]) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    print_banner();
    
    const char *pk2_dir = NULL;
    const char *firmware_dir = NULL;
    const char *key_path = NULL;
    const char *hactool_path = NULL;
    const char *inspect_exefs = NULL;
    const char *probe_create = NULL;
    const char *romfs_path = NULL;
    const char *system_version_path = NULL;
    const char *shared_font_path = NULL;
    const char *extended_font_path = NULL;
    bool launch_exefs = false;
    bool headless = false;
    bool probe_loader = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        if (strcmp(argv[i], "--probe-loader") == 0) { probe_loader = true; continue; }
        if (strcmp(argv[i], "--headless") == 0) {
            headless = true;
            continue;
        }
        if (strcmp(argv[i], "--firmware") == 0 || strcmp(argv[i], "--keys") == 0 ||
            strcmp(argv[i], "--inspect-exefs") == 0 ||
            strcmp(argv[i], "--probe-create") == 0 ||
            strcmp(argv[i], "--launch-exefs") == 0 ||
            strcmp(argv[i], "--romfs") == 0 ||
            strcmp(argv[i], "--system-version") == 0 ||
            strcmp(argv[i], "--shared-font") == 0 ||
            strcmp(argv[i], "--extended-font") == 0 ||
            strcmp(argv[i], "--hactool") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Missing value for %s\n", argv[i]);
                return 1;
            }
            const char *option = argv[i++];
            if (strcmp(option, "--firmware") == 0) firmware_dir = argv[i];
            else if (strcmp(option, "--keys") == 0) key_path = argv[i];
            else if (strcmp(option, "--inspect-exefs") == 0) inspect_exefs = argv[i];
            else if (strcmp(option, "--romfs") == 0) romfs_path = argv[i];
            else if (strcmp(option, "--system-version") == 0) system_version_path = argv[i];
            else if (strcmp(option, "--shared-font") == 0) shared_font_path = argv[i];
            else if (strcmp(option, "--extended-font") == 0) extended_font_path = argv[i];
            else if (strcmp(option, "--probe-create") == 0 || strcmp(option, "--launch-exefs") == 0) { probe_create = argv[i]; probe_loader = true; launch_exefs = strcmp(option, "--launch-exefs") == 0; }
            else hactool_path = argv[i];
            continue;
        }
        if (argv[i][0] == '-' || pk2_dir) {
            fprintf(stderr, "Unexpected argument: %s\n", argv[i]);
            return 1;
        }
        pk2_dir = argv[i];
    }

    if (inspect_exefs) {
        if (firmware_dir || key_path || hactool_path || pk2_dir || headless || probe_loader || romfs_path || system_version_path || shared_font_path || extended_font_path) {
            fprintf(stderr, "--inspect-exefs cannot be combined with boot options\n");
            return 1;
        }
        ProgramImage program = {0};
        if (program_load_exefs(&program, inspect_exefs) != 0) {
            fprintf(stderr, "[PROGRAM] Invalid or unreadable ExeFS in %s\n", inspect_exefs);
            return 1;
        }
        printf("[PROGRAM] %s title=%016llx priority=%u core=%u stack=0x%x capabilities=%zu\n",
               program.name, (unsigned long long)program.title_id, program.priority,
               program.core, program.stack_size, program.capability_count);
        for (int i = 0; i < 3; i++)
            printf("[PROGRAM] segment %d offset=0x%x size=0x%x\n",
                   i, program.segments[i].offset, program.segments[i].size);
        printf("[PROGRAM] bss size=0x%x\n", program.bss_size);
        printf("[PROGRAM] service access=%zu bytes limit=%zu bytes\n",
               program.service_access_size, program.service_access_limit_size);
        program_free(&program);
        return 0;
    }

    if (romfs_path && !launch_exefs) { fprintf(stderr, "--romfs requires --launch-exefs\n"); return 1; }
    if (system_version_path && !launch_exefs) { fprintf(stderr, "--system-version requires --launch-exefs\n"); return 1; }
    if (shared_font_path && !launch_exefs) { fprintf(stderr, "--shared-font requires --launch-exefs\n"); return 1; }
    if (extended_font_path && (!launch_exefs || !shared_font_path)) { fprintf(stderr, "--extended-font requires --launch-exefs and --shared-font\n"); return 1; }
    if ((firmware_dir || key_path || hactool_path) &&
        !(firmware_dir && key_path && hactool_path)) {
        fprintf(stderr, "--firmware, --keys, and --hactool must be supplied together\n");
        return 1;
    }
    if (!pk2_dir) {
        pk2_dir = "extracted/pk2";
        printf("[INIT] No path specified, using default: %s\n", pk2_dir);
    }

    /* Initialize subsystems */
    printf("[INIT] Initializing memory bus...\n");
    mem_init(&g_bus);

    printf("[INIT] Initializing Tegra X1 SoC...\n");
    tegra_init(&g_tegra, &g_bus);

    printf("[INIT] Initializing ARM64 CPU...\n");
    Arm64Cpu cpu;
    cpu_init(&cpu);

    if (!headless) {
        printf("[INIT] Initializing display (%dx%d)...\n",
               SWITCH_SCREEN_W, SWITCH_SCREEN_H);
        if (display_init(SWITCH_SCREEN_W, SWITCH_SCREEN_H, "SwitchOS Emulator - Horizon Boot") != 0) {
            printf("[INIT] FATAL: Display initialization failed\n");
            return 1;
        }
    } else {
        printf("[INIT] Headless mode - skipping display\n");
    }

    /* Load real firmware */
    printf("\n[INIT] Loading Switch firmware...\n");
    HorizonState horizon;
    horizon_init(&horizon);

    if (horizon_load_package2(&horizon, pk2_dir) != 0) {
        printf("[INIT] FATAL: Failed to load Package2 from %s\n", pk2_dir);
        printf("[INIT] Make sure you've extracted the firmware with:\n");
        printf("         hactool -k clean_prod.keys -t pk21 --package2dir=extracted/pk2 extracted/pkg819/nx/package2\n");
        printf("         hactool -k clean_prod.keys -t ini1 --outdir=extracted/ini1 extracted/pk2/INI1.bin\n");
        display_shutdown();
        return 1;
    }

    if (firmware_dir) {
        if (content_index_load(&horizon.content, firmware_dir, key_path, hactool_path) == 0) {
            printf("[CONTENT] Indexed %zu firmware archives\n", horizon.content.count);
            const ContentEntry *qlaunch = content_find(&horizon.content, 0x0100000000001000ULL, "Program");
            if (qlaunch) printf("[CONTENT] Found qlaunch: %s\n", qlaunch->path);
        } else {
            fprintf(stderr, "[CONTENT] Firmware indexing failed\n");
        }
    }

    LoaderProbe probe = {0};
    if (probe_loader && loader_probe_init(&probe, pk2_dir, probe_create, romfs_path, system_version_path, shared_font_path, extended_font_path, launch_exefs) != 0) {
        fprintf(stderr, "[LOADER] Could not load the extracted Loader KIP for the probe\n");
        return 1;
    }
    /* Let fsp-srv open other firmware archives by DataId (cmd 202). */
    if (probe_loader && firmware_dir && horizon.content.count)
        loader_probe_set_content(&probe, &horizon.content, key_path, hactool_path);
    /* Attempt kernel execution */
    bool window_open = render_kernel_boot(&cpu, &horizon, &probe, headless);
    loader_probe_free(&probe);

    if (!window_open) {
        display_shutdown();
        content_index_free(&horizon.content);
        return 0;
    }

    /* A launched program has no composed frame yet. Do not replace its output
       with the unrelated boot-logo fallback after the execution limit. */
    if (launch_exefs) {
        if (!headless) display_shutdown();
        content_index_free(&horizon.content);
        return 0;
    }

    u8 *fb = mem_get_ptr(&g_bus, TEGRA_FB_BASE);
    if (!fb) {
        printf("[EMU] FATAL: No framebuffer\n");
        if (!headless) display_shutdown();
        return 1;
    }

    memset(fb, 0, SWITCH_SCREEN_W * SWITCH_SCREEN_H * 4);

    /* Try to load and decode the real boot logo from firmware BNTX */
    bool logo_ok = false;
    if (horizon.boot_logo_bntx && horizon.boot_logo_size > 0) {
        printf("[EMU] Decoding BNTX boot logo (%u bytes)...\n", horizon.boot_logo_size);
        if (bntx_decode_bc4(horizon.boot_logo_bntx, horizon.boot_logo_size,
                            fb, SWITCH_SCREEN_W, SWITCH_SCREEN_H) == 0) {
            logo_ok = true;
            printf("[EMU] Real Nintendo Switch boot logo rendered!\n");
        }
    }
    if (!logo_ok) {
        printf("[EMU] BNTX logo not available, using fallback\n");
        boot_render_logo(&g_bus);
    }

    save_bmp("boot_logo.bmp", fb, SWITCH_SCREEN_W, SWITCH_SCREEN_H);

    if (!headless) {
        /* Main display loop */
        printf("\n[EMU] Entering display loop (press ESC to quit)...\n");
        bool running = true;
        while (running) {
            running = display_poll_events();
            display_update(fb, SWITCH_SCREEN_W, SWITCH_SCREEN_H);
            SDL_Delay(16);
        }
        display_shutdown();
    }
    printf("[EMU] Shutdown complete.\n");
    content_index_free(&horizon.content);
    return 0;
}
