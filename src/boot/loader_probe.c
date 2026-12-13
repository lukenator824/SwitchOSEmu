#include "metal_gpu.h"
#include "loader_probe.h"
#include "setup_applets.h"
#include "setup_eula.h"
#include "memory.h"
#include "gpu_mapping.h"
#include "shared_font.h"
#include "setup_timezone.h"
#include "setup_state.h"
#include "display.h"
#include "surface.h"
#include "tegra_x1.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <limits.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <dirent.h>
#include <pthread.h>

static struct {
    u64 start, gpu, convert, present;
    unsigned frames;
} frame_profile;

enum {
    HOME_HEAP_SETUP_OFFSET = 0x5b7d68,
    HOME_HEAP_CAPACITY = 64 * 1024 * 1024,
    APPLET_MESSAGE_HOME_PRESSED = 20
};

static bool trace_ipc_calls(void) {
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("SWITCHOS_TRACE_IPC") != NULL;
    return enabled;
}

static u64 frame_profile_time(void) {
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("SWITCHOS_PROFILE_FPS") != NULL;
    if (!enabled) return 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (u64)now.tv_sec * 1000000000 + now.tv_nsec;
}

static void frame_profile_finish(u64 begin, u64 before_present) {
    if (!begin) return;
    u64 end = frame_profile_time();
    frame_profile.convert += before_present - begin;
    frame_profile.present += end - before_present;
    if (++frame_profile.frames == 30 && frame_profile.start && end > frame_profile.start) {
        double elapsed = (end - frame_profile.start) / 1e9;
        fprintf(stderr, "[FPS] %.1f fps | GPU %.2f ms, convert %.2f ms, present %.2f ms per frame\n",
                frame_profile.frames / elapsed, frame_profile.gpu / 3e7,
                frame_profile.convert / 3e7, frame_profile.present / 3e7);
        frame_profile.frames = 0;
        frame_profile.gpu = frame_profile.convert = frame_profile.present = 0;
        frame_profile.start = end;
    } else if (!frame_profile.start) {
        frame_profile.frames = 0;
        frame_profile.gpu = frame_profile.convert = frame_profile.present = 0;
        frame_profile.start = end;
    }
}

int loader_probe_init(LoaderProbe *probe, const char *pk2_dir, const char *exefs, const char *romfs, const char *system_version, const char *font_path, const char *extended_font_path, bool launch) {
    memset(probe, 0, sizeof(*probe));
    probe->region_code = 1; /* Americas */
    probe->language_code = 0x53552d6e65ULL; /* en-US */
    probe->sleep_settings[1] = 3;
    memcpy(probe->device_nickname,"Switch",sizeof("Switch"));
    probe->speaker_volume_bits = 0x3f800000u;
    probe->brightness = probe->applied_brightness = 0x3f000000u;
    probe->backlight_on = true;
    size_t len = strlen(pk2_dir) + sizeof("/../ini1/Loader.kip1");
    char *path = malloc(len);
    if (!path) return -1;
    snprintf(path, len, "%s/../ini1/Loader.kip1", pk2_dir);
    FILE *f = fopen(path, "rb");
    free(path);
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) || ftell(f) < 0) { fclose(f); return -1; }
    long length = ftell(f);
    if ((unsigned long)length > UINT32_MAX || fseek(f, 0, SEEK_SET)) { fclose(f); return -1; }
    u8 *data = malloc((size_t)length);
    if (!data) { fclose(f); return -1; }
    int status = fread(data, 1, (size_t)length, f) == (size_t)length &&
                 kip_load(&probe->loader, data, (u32)length) == 0 &&
                 probe->loader.text_size >= 64 ? 0 : -1;
    fclose(f);
    free(data);
    if (status) { kip_free(&probe->loader); return -1; }
    if (exefs) {
        if (program_load_exefs(&probe->program, exefs) ||
            probe->program.capability_count > (sizeof(probe->scratch_saved) - 48) / 4 ||
            (probe->program.mmu_flags & 7) != 7 ||
            (probe->program.system_resource_size & 0xfff)) {
            fprintf(stderr, "[LOADER] Unsupported or invalid ExeFS for process probe\n");
            kip_free(&probe->loader);
            program_free(&probe->program);
            return -1;
        }
        if (romfs) {
            probe->romfs = fopen(romfs, "rb");
            if (!probe->romfs || fseek(probe->romfs, 0, SEEK_END) || ftell(probe->romfs) <= 0) {
                if (probe->romfs) fclose(probe->romfs);
                kip_free(&probe->loader); program_free(&probe->program); return -1;
            }
            probe->romfs_size = (u64)ftell(probe->romfs);
            rewind(probe->romfs);
        }
        probe->create_process = true;
        probe->launch_process = launch;
    }
    if (system_version) {
        FILE *version=fopen(system_version,"rb");
        bool ok=version && fread(probe->system_version,1,sizeof(probe->system_version),version)==sizeof(probe->system_version) && fgetc(version)==EOF && !ferror(version);
        if (version) fclose(version);
        if (!ok) {
            fprintf(stderr,"[LOADER] Invalid system version file: %s\n",system_version);
            if (probe->romfs) fclose(probe->romfs);
            kip_free(&probe->loader); program_free(&probe->program); return -1;
        }
        /* Keep the numeric version intact for compatibility checks; label only
           the 24-byte display string returned by the settings service. */
        char display_version[24];
        int display_len=snprintf(display_version,sizeof(display_version),"%u.%u.%u (HLE Emulation)",
                                 probe->system_version[0],probe->system_version[1],probe->system_version[2]);
        if (display_len < 0 || (size_t)display_len >= sizeof(display_version)) {
            fprintf(stderr,"[LOADER] Firmware version label does not fit the guest display field\n");
            if (probe->romfs) fclose(probe->romfs);
            kip_free(&probe->loader); program_free(&probe->program); return -1;
        }
        memset(probe->system_version+0x68,0,24);
        memcpy(probe->system_version+0x68,display_version,(size_t)display_len);
        probe->has_system_version=true;
        printf("[HLE] Firmware version display: %s\n", display_version);
    }
    if (font_path) {
        FILE *font=fopen(font_path,"rb");
        long size=font && !fseek(font,0,SEEK_END) ? ftell(font) : -1;
        u8 *raw=NULL;
        if (size>0 && size<=0x10ff000 && !fseek(font,0,SEEK_SET)) raw=malloc((size_t)size);
        bool ok=raw && fread(raw,1,(size_t)size,font)==(size_t)size && shared_font_decode(raw,(size_t)size,&probe->font_data,&probe->font_size);
        free(raw); if (font) fclose(font);
        if (!ok) {
            fprintf(stderr,"[LOADER] Invalid or unreadable shared font: %s\n",font_path);
            if (probe->romfs) fclose(probe->romfs);
            kip_free(&probe->loader); program_free(&probe->program); return -1;
        }
        printf("[HLE] Loaded standard shared font (%zu bytes)\n",probe->font_size);
    }
    if (extended_font_path) {
        FILE *font=fopen(extended_font_path,"rb");
        long size=font && !fseek(font,0,SEEK_END) ? ftell(font) : -1;
        u8 *raw=NULL;
        if (size>0 && size<=0x10ff000 && !fseek(font,0,SEEK_SET)) raw=malloc((size_t)size);
        bool ok=raw && fread(raw,1,(size_t)size,font)==(size_t)size && shared_font_decode(raw,(size_t)size,&probe->font_extended_data,&probe->font_extended_size);
        free(raw); if (font) fclose(font);
        probe->font_extended_offset=(u32)((0x1000+probe->font_size+0xfff)&~(size_t)0xfff);
        if (!ok || !probe->font_data || probe->font_extended_offset > 0x1100000 || probe->font_extended_size > 0x1100000-probe->font_extended_offset) {
            fprintf(stderr,"[LOADER] Invalid or oversized extended shared font: %s\n",extended_font_path);
            free(probe->font_data); free(probe->font_extended_data);
            if (probe->romfs) fclose(probe->romfs);
            kip_free(&probe->loader); program_free(&probe->program); return -1;
        }
        printf("[HLE] Loaded extended shared font (%zu bytes)\n",probe->font_extended_size);
    }
    if (font_path && probe->font_data && probe->font_extended_data) {
        /* Auto-discover the CJK shared fonts beside the standard font so Simplified
           Chinese and Korean glyphs render; pack them after the extended font inside
           the 0x1100000 font region, each tagged with its nn::pl SharedFontType. */
        static const struct { const char *name; u8 type; } cjk[] = {
            {"nintendo_udsg-r_org_zh-cn_003.bfttf", 1}, /* ChineseSimplified */
            {"nintendo_udsg-r_ext_zh-cn_003.bfttf", 2}, /* ExtChineseSimplified */
            {"nintendo_udjxh-db_zh-tw_003.bfttf",   3}, /* ChineseTraditional */
            {"nintendo_udsg-r_ko_003.bfttf",        4}, /* Korean */
        };
        const char *slash = strrchr(font_path, '/');
        size_t dirlen = slash ? (size_t)(slash - font_path) + 1 : 0;
        u32 next = (u32)((probe->font_extended_offset + probe->font_extended_size + 0xfff) & ~(size_t)0xfff);
        for (unsigned i = 0; i < 4 && probe->extra_font_count < 4; ++i) {
            char path[1024];
            if (dirlen + strlen(cjk[i].name) + 1 > sizeof(path)) continue;
            memcpy(path, font_path, dirlen);
            strcpy(path + dirlen, cjk[i].name);
            FILE *f = fopen(path, "rb");
            if (!f) continue;
            long size = !fseek(f, 0, SEEK_END) ? ftell(f) : -1;
            u8 *raw = NULL, *decoded = NULL;
            size_t decoded_size = 0;
            if (size > 0 && size <= 0x10ff000 && !fseek(f, 0, SEEK_SET)) raw = malloc((size_t)size);
            bool ok = raw && fread(raw, 1, (size_t)size, f) == (size_t)size &&
                      shared_font_decode(raw, (size_t)size, &decoded, &decoded_size);
            free(raw); fclose(f);
            if (!ok) { free(decoded); continue; }
            if (next > 0x1100000 || decoded_size > 0x1100000 - next) {
                fprintf(stderr, "[LOADER] Shared font region full; skipping %s\n", cjk[i].name);
                free(decoded); continue;
            }
            probe->extra_fonts[probe->extra_font_count].data = decoded;
            probe->extra_fonts[probe->extra_font_count].size = decoded_size;
            probe->extra_fonts[probe->extra_font_count].offset = next;
            probe->extra_fonts[probe->extra_font_count].type = cjk[i].type;
            probe->extra_font_count++;
            printf("[HLE] Loaded shared font type %u (%zu bytes) at offset 0x%x\n", cjk[i].type, decoded_size, next);
            next = (u32)((next + decoded_size + 0xfff) & ~(size_t)0xfff);
        }
    }
    probe->state = LOADER_PROBE_WAIT;
    return 0;
}

static bool at_loader_entry(LoaderProbe *probe, Arm64Cpu *cpu) {
    if ((cpu->pstate & 0xf) != 0) return false;
    /* Compare a full 64-byte entry fingerprint, not a generic SVC wrapper. */
    for (u32 i = 0; i < 64; ++i) {
        u64 pa = mmu_translate(cpu, cpu->pc + i);
        if (!mem_get_ptr(&g_bus, pa) || mem_read8(&g_bus, pa) != probe->loader.text[i])
            return false;
    }
    return true;
}

static void put32(u8 *p, u32 v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = (u8)(v >> (8 * i));
}
static void put64(u8 *p, u64 v) {
    for (unsigned i = 0; i < 8; ++i) p[i] = (u8)(v >> (8 * i));
}

void loader_probe_set_content(LoaderProbe *probe, const ContentIndex *content,
                              const char *keys, const char *hactool) {
    probe->content = content;
    probe->content_keys = keys;
    probe->content_hactool = hactool;
    if (!probe->next_object_id) probe->next_object_id = 3; /* 1 = proxy, 2 = own RomFS */
}

/* Dump the raw RomFS section of the archive owning `data_id` to an unlinked temp
   file and return it open for reading. The file vanishes when the FILE is closed. */
static FILE *open_data_storage_romfs(LoaderProbe *probe, u64 data_id, u64 *out_size) {
    if (!probe->content || !probe->content_keys || !probe->content_hactool) return NULL;
    const ContentEntry *entry = content_find(probe->content, data_id, "Data");
    if (!entry) entry = content_find(probe->content, data_id, "Program");
    if (!entry || !entry->path) {
        printf("[HLE] OpenDataStorageByDataId: no archive indexed for 0x%016llx\n",
               (unsigned long long)data_id);
        return NULL;
    }
    char out[] = "/tmp/switchos-data-XXXXXX";
    int fd = mkstemp(out);
    if (fd < 0) return NULL;
    close(fd);
    char romfs_arg[64];
    snprintf(romfs_arg, sizeof(romfs_arg), "--romfs=%s", out);
    pid_t child = fork();
    if (child < 0) { unlink(out); return NULL; }
    if (child == 0) {
        int null_fd = open("/dev/null", O_WRONLY);
        if (null_fd >= 0) { dup2(null_fd, STDOUT_FILENO); dup2(null_fd, STDERR_FILENO); close(null_fd); }
        execlp(probe->content_hactool, probe->content_hactool, "--disablekeywarns", "--suppresskeys",
               "-k", probe->content_keys, "-t", "nca", romfs_arg, entry->path, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) { unlink(out); return NULL; }
    }
    FILE *fp = (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? fopen(out, "rb") : NULL;
    unlink(out);
    if (!fp) {
        printf("[HLE] OpenDataStorageByDataId: RomFS extraction failed for %s\n", entry->path);
        return NULL;
    }
    long size = (fseek(fp, 0, SEEK_END) == 0) ? ftell(fp) : -1;
    if (size <= 0) { fclose(fp); return NULL; }
    rewind(fp);
    *out_size = (u64)size;
    return fp;
}

/* Return the domain object serving `data_id`, opening it on first use (0 = failure). */
static u32 data_storage_object(LoaderProbe *probe, u64 data_id) {
    for (u32 i = 0; i < probe->data_storage_count; ++i)
        if (probe->data_storage[i].data_id == data_id)
            return probe->data_storage[i].object_id;
    u32 cap = sizeof(probe->data_storage) / sizeof(probe->data_storage[0]);
    if (probe->data_storage_count >= cap) return 0;
    u64 size = 0;
    FILE *fp = open_data_storage_romfs(probe, data_id, &size);
    if (!fp) return 0;
    if (!probe->next_object_id) probe->next_object_id = 3;
    u32 object_id = probe->next_object_id++;
    probe->data_storage[probe->data_storage_count].data_id = data_id;
    probe->data_storage[probe->data_storage_count].fp = fp;
    probe->data_storage[probe->data_storage_count].size = size;
    probe->data_storage[probe->data_storage_count].object_id = object_id;
    probe->data_storage_count++;
    printf("[HLE] OpenDataStorageByDataId 0x%016llx -> object %u (%llu bytes)\n",
           (unsigned long long)data_id, object_id, (unsigned long long)size);
    return object_id;
}

/* This probe temporarily borrows bytes below Loader's initial stack pointer.
   Restore them before letting the guest thread execute its first instruction. */
static bool prepare_create(LoaderProbe *probe, Arm64Cpu *cpu) {
    if (cpu->sp < sizeof(probe->scratch_saved)) return false;
    probe->scratch = (cpu->sp - sizeof(probe->scratch_saved)) & ~15ULL;
    u8 data[sizeof(probe->scratch_saved)] = {0};
    ProgramImage *p = &probe->program;
    memcpy(data, p->name, 11);
    put32(data + 0x0c, p->version);
    put64(data + 0x10, p->title_id);
    put64(data + 0x18, 0x8000000ULL); /* 39-bit address-space map base */
    u64 code_end = (u64)p->segments[2].offset + p->segments[2].size + p->bss_size;
    for (int i = 0; i < 2; ++i) {
        u64 end = (u64)p->segments[i].offset + p->segments[i].size;
        if (end > code_end) code_end = end;
    }
    if (!code_end || code_end > ((u64)UINT32_MAX << 12)) return false;
    probe->code_size = (code_end + 0xfff) & ~0xfffULL;
    /* The standalone 22.5.0 HOME Menu exhausts its static arena when it
       initializes the resident scene. Reserve writable process pages for
       a larger arena and identify the firmware's initializer by its code. */
    static const u8 home_heap_setup[] = {
        0x09,0xf1,0x47,0xf9, 0x0a,0x00,0x88,0x52, 0x2a,0x5f,0xa0,0x72,
        0xa9,0xab,0x3c,0xa9, 0x29,0x01,0x0a,0x8b
    };
    const u32 signature_offset = HOME_HEAP_SETUP_OFFSET - 12;
    if (p->title_id == HOME_MENU_TITLE_ID && !p->segments[0].offset &&
        p->segments[0].size >= signature_offset + sizeof(home_heap_setup) &&
        !memcmp(p->segments[0].data + signature_offset,home_heap_setup,sizeof(home_heap_setup))) {
        probe->home_heap_base = 0x8000000 + probe->code_size;
        probe->code_size += HOME_HEAP_CAPACITY;
    }
    put32(data + 0x20, (u32)(probe->code_size >> 12));
    /* Address-space/64-bit flags follow NPDM; pool comes from ACID. */
    put32(data + 0x24, (p->mmu_flags & 7) | ((p->acid_flags & 12) << 5));
    put32(data + 0x28, probe->resource_handle);
    put32(data + 0x2c, p->system_resource_size >> 12);
    for (size_t i = 0; i < p->capability_count; ++i)
        put32(data + 48 + 4*i, p->capabilities[i]);
    for (size_t i = 0; i < sizeof(data); ++i) {
        u64 pa = mmu_translate(cpu, probe->scratch + i);
        if (!mem_get_ptr(&g_bus, pa)) return false;
        probe->scratch_saved[i] = mem_read8(&g_bus, pa);
    }
    for (size_t i = 0; i < sizeof(data); ++i)
        mem_write8(&g_bus, mmu_translate(cpu, probe->scratch + i), data[i]);
    cpu->x[0] = 0;
    cpu->x[1] = probe->scratch;
    cpu->x[2] = probe->scratch + 48;
    cpu->x[3] = p->capability_count;
    return true;
}

static void restore_scratch(LoaderProbe *probe, Arm64Cpu *cpu) {
    for (size_t i = 0; i < sizeof(probe->scratch_saved); ++i)
        mem_write8(&g_bus, mmu_translate(cpu, probe->scratch + i), probe->scratch_saved[i]);
}

static bool guest_copy(Arm64Cpu *cpu, u64 addr, u8 *data, size_t size, bool write) {
    while (size) {
        u64 pa = mmu_translate(cpu,addr);
        size_t count = 0x1000 - (addr & 0xfff);
        if (count > size) count = size;
        if (g_bus.sdram_ptr && pa >= g_bus.sdram_base && pa < g_bus.sdram_end &&
            count <= g_bus.sdram_end-pa) {
            u8 *ram = g_bus.sdram_ptr+(pa-g_bus.sdram_base);
            if (write) memcpy(ram,data,count);
            else memcpy(data,ram,count);
        } else {
            count = 1;
            if (!mem_get_ptr(&g_bus,pa)) return false;
            if (write) mem_write8(&g_bus,pa,*data);
            else *data = mem_read8(&g_bus,pa);
        }
        addr += count;
        data += count;
        size -= count;
    }
    return true;
}

/* TouchScreenLifo follows the 0x400-byte DebugPad region in HID memory. */
static bool update_touch_input(LoaderProbe *probe, Arm64Cpu *cpu) {
    const u64 base = probe->hid_shared_addr + 0x400;
    u64 sample = ++probe->touch_sample, tail = sample % 17;
    u8 header[32] = {0}, entry[0x298] = {0};
    u32 x, y, attributes;
    put64(entry,sample*2);
    put64(entry+8,sample);
    if (display_touch_input(probe->touch_width,probe->touch_height,&x,&y,&attributes)) {
        put32(entry+16,1);
        u8 *finger = entry+24;
        put64(finger,attributes == 1 ? 0 : cpu->system_counter-probe->touch_last_tick);
        put32(finger+8,attributes);
        put32(finger+16,x);
        put32(finger+20,y);
        put32(finger+24,8);
        put32(finger+28,8);
        probe->touch_last_tick = cpu->system_counter;
    }
    put64(header+8,17);
    put64(header+16,tail);
    put64(header+24,sample < 16 ? sample : 16);
    return guest_copy(cpu,base+sizeof(header)+tail*sizeof(entry),entry,sizeof(entry),true) &&
           guest_copy(cpu,base,header,sizeof(header),true);
}

/* Publish the handheld and SystemExt Npad rings in the mapped HID ABI. */
static struct {
    unsigned confirm_count;
    bool held;
    unsigned phase;
    u64 transition_sample;
} settings_trace;

static bool update_handheld_input(LoaderProbe *probe, Arm64Cpu *cpu) {
    const u64 npad = probe->hid_shared_addr+0x9a00+8*0x5000;
    const unsigned lifos[] = {0x378, 0x1408};
    bool attached;
    u64 buttons = display_controller_input(&attached);
    u64 sample = ++probe->hid_sample;
    if (getenv("SWITCHOS_TRACE_SETTINGS")) {
        bool confirm = (buttons & 1) != 0;
        if (confirm && !settings_trace.held) {
            settings_trace.confirm_count++;
            printf("[SETTINGS TEST] A press %u (HID sample %llu)\n", settings_trace.confirm_count, sample);
            if (settings_trace.confirm_count == 1) settings_trace.phase = 1;
            if (settings_trace.confirm_count == 2) {
                settings_trace.phase = 2;
                settings_trace.transition_sample = sample;
            }
        }
        settings_trace.held = confirm;
        if (settings_trace.phase == 2 && sample >= settings_trace.transition_sample+110) settings_trace.phase = 3;
        if (settings_trace.phase == 3 && sample >= settings_trace.transition_sample+230) settings_trace.phase = 4;
    }
    u64 tail = sample % 17;
    u8 metadata[0x28] = {0}, identity[32] = {0}, header[32] = {0}, state[0x30] = {0};
    u8 handheld_metadata[5] = {0};
    put32(metadata,attached ? 2 : 0);
    put32(metadata+8,2); /* No full-key controller. */
    put32(metadata+0x14,attached ? 0 : 2);
    if (attached) {
        put32(metadata+0x18,0x828282); put32(metadata+0x1c,0x0f0f0f);
        put32(metadata+0x20,0x828282); put32(metadata+0x24,0x0f0f0f);
        put32(identity,0x0c); /* Both handheld Joy-Con device bits. */
        put64(identity+8,(1ULL << 11) | (1ULL << 13) | (1ULL << 14) | (1ULL << 15));
        put32(identity+20,4); put32(identity+24,4); put32(identity+28,4);
        /* Starter's SDK reads a u32 handheld property and its validity byte.
           The virtual pair has no optional decoration. */
        handheld_metadata[4] = 1;
    }
    /* The first word is a sequence lock. Odd values mark a write in
       progress, while the next word is the consecutive sample number. */
    put64(state,sample*2);
    put64(state+8,sample);
    put64(state+16,attached ? buttons : 0);
    put32(state+40,attached ? 0x3f : 0);
    put64(header+8,17);
    put64(header+16,tail);
    put64(header+24,sample < 16 ? sample : 16);
    for (unsigned i = 0; i < sizeof(lifos)/sizeof(lifos[0]); ++i)
        if (!guest_copy(cpu,npad+lifos[i]+sizeof(header)+tail*sizeof(state),state,sizeof(state),true) ||
            !guest_copy(cpu,npad+lifos[i],header,sizeof(header),true))
            return false;
    return guest_copy(cpu,npad+0x4188,identity,sizeof(identity),true) &&
           guest_copy(cpu,npad,metadata,sizeof(metadata),true) &&
           guest_copy(cpu,probe->hid_shared_addr+0x3e208,handheld_metadata,sizeof(handheld_metadata),true);
}

static bool begin_registration(LoaderProbe *p, Arm64Cpu *cpu) {
    size_t a = p->program.service_access_limit_size, b = p->program.service_access_size;
    if (a + b > sizeof(p->reg_saved) - 64 || cpu->sp < sizeof(p->reg_saved)) return false;
    p->reg_stack = (cpu->sp - sizeof(p->reg_saved)) & ~15ULL;
    if (!guest_copy(cpu, p->reg_stack, p->reg_saved, sizeof(p->reg_saved), false) ||
        !guest_copy(cpu, cpu->tpidrro_el0, p->tls_saved, sizeof(p->tls_saved), false)) return false;
    p->reg_buffers_saved = true;
    u8 data[2048] = {0};
    memcpy(data, "sm:", 4);
    memcpy(data + 64, p->program.service_access_limit, a);
    memcpy(data + 64 + a, p->program.service_access, b);
    if (!guest_copy(cpu, p->reg_stack, data, sizeof(data), true)) return false;
    cpu->x[0] = 0; cpu->x[1] = p->reg_stack;
    return true;
}

static bool write_tls(Arm64Cpu *cpu, u8 *data) {
    return guest_copy(cpu, cpu->tpidrro_el0, data, 256, true);
}
static u32 tls32(Arm64Cpu *cpu, u32 offset) {
    return mem_read32(&g_bus, mmu_translate(cpu, cpu->tpidrro_el0 + offset));
}
/* Return TIPC raw-data offset, after its optional PID and handle descriptor. */
static u32 tipc_data_offset(Arm64Cpu *cpu) {
    u32 header = tls32(cpu, 4), offset = 8;
    if (header & 0x80000000u) {
        u32 special = tls32(cpu, offset); offset += 4;
        if (special & 1) offset += 8;
        offset += 4 * (((special >> 1) & 15) + ((special >> 5) & 15));
    }
    return offset;
}
static void put_buffer(u8 *p, u64 addr, size_t size) {
    put32(p, (u32)size); put32(p + 4, (u32)addr);
    put32(p + 8, (u32)(((addr >> 36) & 0x3fffff) << 2) |
                   (u32)(((u64)size >> 32) & 15) << 24 |
                   (u32)((addr >> 32) & 15) << 28);
}
typedef struct { u64 address; u32 size; } NvStaticBuffer;

static bool nv_static_buffers(Arm64Cpu *cpu, NvStaticBuffer *in, NvStaticBuffer out[2], unsigned *out_count) {
    u32 h0 = tls32(cpu, 0), h1 = tls32(cpu, 4), off = 8;
    if (h1 & 0x80000000u) {
        u32 sp = tls32(cpu, off); off += 4 + (sp & 1 ? 8 : 0) + 4 * (((sp >> 1) & 15) + ((sp >> 5) & 15));
    }
    u32 ns = (h0 >> 16) & 15, na = (h0 >> 20) & 15, nb = (h0 >> 24) & 15, nw = (h0 >> 28) & 15;
    if (!ns || off + 8 > 256) return false;
    u32 desc = tls32(cpu, off), low = tls32(cpu, off+4);
    in->address = low | (u64)((desc >> 12) & 15) << 32 | (u64)((desc >> 6) & 63) << 36;
    in->size = desc >> 16;
    off += ns*8 + (na+nb+nw)*12 + (h1 & 1023)*4;
    u32 mode = (h1 >> 10) & 15; *out_count = mode > 2 ? mode-2 : 0;
    if (*out_count > 2 || off + *out_count*8 > 256) return false;
    for (u32 i = 0; i < *out_count; ++i, off += 8) {
        low = tls32(cpu, off); desc = tls32(cpu, off+4);
        out[i].address = low | (u64)(desc & 0xffff) << 32; out[i].size = desc >> 16;
    }
    return true;
}
static bool ipc_first_output(Arm64Cpu *cpu, NvStaticBuffer *out) {
    u32 h0 = tls32(cpu,0), h1 = tls32(cpu,4), off=8;
    if (h1 & 0x80000000u) { u32 sp=tls32(cpu,off); off += 4 + (sp&1 ? 8 : 0) + 4*(((sp>>1)&15)+((sp>>5)&15)); }
    u32 ns=(h0>>16)&15, na=(h0>>20)&15, nb=(h0>>24)&15, nw=(h0>>28)&15;
    u32 recv=off+ns*8+na*12;
    if (nb && recv+12 <= 256) {
        u32 size=tls32(cpu,recv), low=tls32(cpu,recv+4), attr=tls32(cpu,recv+8);
        if (size) { out->size=size; out->address=low | (u64)((attr>>28)&15)<<32 | (u64)((attr>>2)&0x3fffff)<<36; return true; }
    }
    u32 mode=(h1>>10)&15;
    off += ns*8+(na+nb+nw)*12+(h1&1023)*4;
    if (mode <= 2 || off+8 > 256) return false;
    u32 low=tls32(cpu,off), attr=tls32(cpu,off+4);
    out->address=low | (u64)(attr&0xffff)<<32; out->size=attr>>16;
    return out->size != 0;
}
static bool ipc_mapped_output(Arm64Cpu *cpu, u32 index, NvStaticBuffer *out) {
    u32 h0=tls32(cpu,0), h1=tls32(cpu,4), off=8;
    if (h1 & 0x80000000u) { u32 sp=tls32(cpu,off); off += 4 + (sp&1 ? 8 : 0) + 4*(((sp>>1)&15)+((sp>>5)&15)); }
    u32 ns=(h0>>16)&15, na=(h0>>20)&15, nb=(h0>>24)&15;
    if (index>=nb) return false;
    off+=ns*8+(na+index)*12;
    if (off+12>256) return false;
    u32 size=tls32(cpu,off), low=tls32(cpu,off+4), attr=tls32(cpu,off+8);
    out->size=size; out->address=low | (u64)((attr>>28)&15)<<32 | (u64)((attr>>2)&0x3fffff)<<36;
    return size!=0;
}
static bool ipc_first_input(Arm64Cpu *cpu, NvStaticBuffer *in) {
    u32 h0=tls32(cpu,0), h1=tls32(cpu,4), off=8;
    if (h1 & 0x80000000u) { u32 sp=tls32(cpu,off); off += 4 + (sp&1 ? 8 : 0) + 4*(((sp>>1)&15)+((sp>>5)&15)); }
    u32 ns=(h0>>16)&15, na=(h0>>20)&15, mapped=off+ns*8;
    if (na && mapped+12 <= 256) {
        u32 size=tls32(cpu,mapped), low=tls32(cpu,mapped+4), attr=tls32(cpu,mapped+8);
        if (size) { in->size=size; in->address=low | (u64)((attr>>28)&15)<<32 | (u64)((attr>>2)&0x3fffff)<<36; return true; }
    }
    if (!ns || off+8 > 256) return false;
    u32 desc=tls32(cpu,off), low=tls32(cpu,off+4);
    in->address=low | (u64)((desc>>12)&15)<<32 | (u64)((desc>>6)&63)<<36;
    in->size=desc>>16;
    return in->size != 0;
}
static bool time_zone_command(LoaderProbe *probe, Arm64Cpu *cpu, u32 command, u32 sfci,
                              u8 *payload, u32 *words) {
    if (!probe->time_zones_loaded) {
        u64 size = 0;
        FILE *romfs = open_data_storage_romfs(probe,0x010000000000080eULL,&size);
        if (romfs) {
            probe->time_zones = setup_zones_open(romfs,size);
            fclose(romfs);
        }
        probe->time_zones_loaded = true;
    }
    const char *selected = probe->time_location[0] ? probe->time_location : "UTC";
    SetupZoneRule rule;
    NvStaticBuffer buffer = {0};
    u64 raw = tls32(cpu,sfci+16) | (u64)tls32(cpu,sfci+20) << 32;
    switch (command) {
    case 0:
        memcpy(payload,selected,strlen(selected)+1);
        *words=9;
        return true;
    case 1:
    case 4: {
        char name[36];
        for (u32 i=0; i<sizeof(name); i+=4) put32((u8 *)name+i,tls32(cpu,sfci+16+i));
        if (!memchr(name,0,sizeof(name)) || !setup_zone_rule(probe->time_zones,name,&rule)) return false;
        if (command==4) return ipc_mapped_output(cpu,0,&buffer) && buffer.size>=sizeof(rule) &&
                               guest_copy(cpu,buffer.address,(u8 *)&rule,sizeof(rule),true);
        memcpy(probe->time_location,name,sizeof(name));
        return true;
    }
    case 2:
        put32(payload,(u32)setup_zones_count(probe->time_zones));
        *words=1;
        return true;
    case 3: {
        s32 index=(s32)raw;
        size_t total=setup_zones_count(probe->time_zones);
        if (index<0 || (size_t)index>total) return false;
        ipc_mapped_output(cpu,0,&buffer);
        u32 count=buffer.size/36;
        if (count>total-(size_t)index) count=(u32)(total-(size_t)index);
        for (u32 i=0;i<count;i++) {
            char entry[36]={0};
            const char *name=setup_zone_name(probe->time_zones,(size_t)index+i);
            memcpy(entry,name,strlen(name));
            if (!guest_copy(cpu,buffer.address+i*36,(u8 *)entry,sizeof(entry),true)) return false;
        }
        put32(payload,count);
        *words=1;
        return true;
    }
    case 100:
    case 101:
    case 201:
    case 202: {
        if (command==100 || command==201) {
            if (!ipc_first_input(cpu,&buffer) || buffer.size<sizeof(rule) ||
                !guest_copy(cpu,buffer.address,(u8 *)&rule,sizeof(rule),false)) return false;
        } else if (!setup_zone_rule(probe->time_zones,selected,&rule)) return false;
        SetupCalendar cal = {0};
        if (command==100 || command==101) {
            if (!setup_zone_calendar(&rule,(s64)raw,&cal)) return false;
            memcpy(payload,&cal,sizeof(cal));
            *words=sizeof(cal)/4;
        } else {
            memcpy(&cal,&raw,sizeof(raw));
            s64 times[2];
            u32 count=setup_zone_posix(&rule,&cal,times);
            buffer=(NvStaticBuffer){0};
            ipc_first_output(cpu,&buffer);
            if (count>buffer.size/8) count=buffer.size/8;
            if (count && !guest_copy(cpu,buffer.address,(u8 *)times,count*8,true)) return false;
            put32(payload,count);
            *words=1;
        }
        return true;
    }
    default:
        return false;
    }
}

static bool vi_open_layer(Arm64Cpu *cpu) {
    NvStaticBuffer out;
    if (!ipc_first_output(cpu, &out) || out.size < 0x3c) return false;
    u8 parcel[0x3c]={0};
    put32(parcel,0x28); put32(parcel+4,0x10); put32(parcel+8,4); put32(parcel+12,0x38);
    put32(parcel+0x10,2); put32(parcel+0x18,1); memcpy(parcel+0x28,"dispdrv",8);
    return guest_copy(cpu,out.address,parcel,sizeof(parcel),true);
}

static bool nv_gpu_characteristics(Arm64Cpu *cpu) {
    NvStaticBuffer in, out[2]; unsigned count;
    if (!nv_static_buffers(cpu, &in, out, &count) || in.size < 0xb0 || count != 2 || out[0].size < 0xb0 || out[1].size < 0xa0) return false;
    u8 payload[0xb0] = {0};
    if (!guest_copy(cpu, in.address, payload, 16, false)) return false;
    put64(payload, 0xa0); if (!payload[8] && !payload[9] && !payload[10] && !payload[11]) put64(payload+8, 1);
    u8 *g = payload+16;
    put32(g+0x00,0x120); put32(g+0x04,0xb); put32(g+0x08,0xa1); put32(g+0x0c,1);
    put64(g+0x10,0x40000); put32(g+0x20,2); put32(g+0x24,0x20);
    put32(g+0x28,0x20000); put32(g+0x2c,0x20000); put32(g+0x30,0x1b); put32(g+0x34,0x30000);
    put32(g+0x38,1); put32(g+0x3c,0x503); put32(g+0x40,0x503); put32(g+0x44,0x80); put32(g+0x48,0x28);
    put64(g+0x50,0x55); put32(g+0x58,0x902d); put32(g+0x5c,0xb197); put32(g+0x60,0xb1c0);
    put32(g+0x64,0xb06f); put32(g+0x68,0xa140); put32(g+0x6c,0xb0b5); put32(g+0x70,1);
    put32(g+0x78,2); put32(g+0x7c,1); put32(g+0x84,1); put32(g+0x88,0x21d70); put64(g+0x90,0x6230326d67ULL);
    return guest_copy(cpu, out[0].address, payload, sizeof(payload), true) && guest_copy(cpu, out[1].address, g, 0xa0, true);
}

static bool nv_gpu_query(Arm64Cpu *cpu, u32 request) {
    NvStaticBuffer in, out[2]; unsigned count; u8 data[40] = {0};
    if (!nv_static_buffers(cpu, &in, out, &count) || !count) return false;
    if (request == 0xc0084713) {
        printf("[HLE] VSMS buffers input=%u outputs=%u sizes=%u,%u\n", in.size, count, out[0].size, count > 1 ? out[1].size : 0);
        if (in.size < 8 || out[0].size < 8 || count < 2 || out[1].size < 4 ||
            !guest_copy(cpu, in.address, data, 8, false)) return false;
        u8 topology[4] = {0,0,0,1};
        return guest_copy(cpu, out[0].address, data, 8, true) && guest_copy(cpu, out[1].address, topology, sizeof(topology), true);
    }
    if (request == 0xc0184706) {
        if (in.size < 24 || out[0].size < 24 || count < 2 || out[1].size < 4 ||
            !guest_copy(cpu, in.address, data, 24, false)) return false;
        put32(data+4, 4); u8 mask[4]; put32(mask, 3);
        return guest_copy(cpu, out[0].address, data, 24, true) && guest_copy(cpu, out[1].address, mask, 4, true);
    }
    if (request == 0x80084714) {
        if (out[0].size < 8) return false;
        put64(data, 7); return guest_copy(cpu, out[0].address, data, 8, true);
    }
    if (request == 0x80044701) {
        if (out[0].size < 4) return false;
        put32(data, 1); return guest_copy(cpu, out[0].address, data, 4, true);
    }
    if (request == 0x80284702) {
        if (out[0].size < 40) return false;
        const u32 values[] = {0x20,0x20,0x400,0x800,0x20,0x20,0xc0,0x20,0x40,0x10};
        for (unsigned i=0;i<10;++i) put32(data+4*i, values[i]);
        return guest_copy(cpu, out[0].address, data, 40, true);
    }
    return false;
}

static u32 get32(const u8 *p) { return (u32)p[0] | (u32)p[1]<<8 | (u32)p[2]<<16 | (u32)p[3]<<24; }
static u64 get64(const u8 *p) { return get32(p) | (u64)get32(p+4)<<32; }

static void update_silent_voices(LoaderProbe *probe, Arm64Cpu *cpu, NvStaticBuffer in,
                                 u64 offset, u32 size, u8 *output, unsigned count) {
    enum { LEGACY_STRIDE = 0x170, CURRENT_STRIDE = 0x188, WAVE_STRIDE = 0x38 };
    if (!count || offset > in.size || size > in.size-offset) return;
    unsigned stride = size / count;
    if ((stride != LEGACY_STRIDE && stride != CURRENT_STRIDE) || size != count*stride) return;
    unsigned extra = stride - LEGACY_STRIDE;
    u64 now = cpu->system_counter;
    for (unsigned i = 0; i < count; ++i) {
        u8 voice[CURRENT_STRIDE];
        if (!guest_copy(cpu,in.address+offset+i*stride,voice,stride,false)) return;
        unsigned id = get32(voice);
        if (!voice[9] || id >= sizeof(probe->audio_voices)/sizeof(probe->audio_voices[0])) continue;
        SilentAudioVoice *state = &probe->audio_voices[id];
        unsigned head = get32(voice+0x40+extra) & 3;
        unsigned queued = get32(voice+0x3c+extra);
        if (voice[8] || voice[10] == 1)
            *state = (SilentAudioVoice){.head = head};
        unsigned advanced = (head-state->head) & 3;
        if (advanced > state->pending) state->position = 0;
        state->pending -= advanced <= state->pending ? advanced : state->pending;
        state->head = head;
        bool playing = probe->audio_started && voice[10] == 0;
        u32 rate = get32(voice+12);
        if (playing && state->playing && rate && rate <= 192000 && queued <= 4) {
            u64 elapsed = now-state->tick;
            if (elapsed > 19200000) elapsed = 19200000;
            u64 ticks = elapsed*rate + state->fractional_ticks;
            u64 samples = ticks/19200000;
            state->fractional_ticks = ticks%19200000;
            while (state->pending < queued && samples) {
                const u8 *wave = voice+0x60+extra+((head+state->pending)&3)*WAVE_STRIDE;
                u32 start = get32(wave+16), end = get32(wave+20);
                if (!get64(wave) || start >= end || state->position >= end-start) break;
                u32 left = end-start-state->position;
                if (samples < left) {
                    state->position += (u32)samples;
                    state->samples += samples;
                    break;
                }
                state->position = 0;
                state->samples += left;
                samples -= left;
                if (wave[24]) {
                    state->samples += samples;
                    state->position = (u32)(samples % (end-start));
                    break;
                }
                ++state->pending;
                ++state->consumed;
                if (getenv("SWITCHOS_TRACE_AUDIO_VOICES"))
                    fprintf(stderr,"[AUDIO] voice %u completed %u wave buffers (%llu samples)\n",
                            id,state->consumed,(unsigned long long)state->samples);
            }
        }
        state->playing = playing;
        state->tick = now;
        if (id < count) {
            put64(output+id*16,state->samples);
            put32(output+id*16+8,state->consumed);
        }
    }
}

/* Connect establishes producer state only; it does not provide buffers or a GPU. */
static bool gpu_present_sync(LoaderProbe *p, Arm64Cpu *cpu);

static bool binder_transaction(LoaderProbe *p, Arm64Cpu *cpu, u32 id, u32 code) {
    NvStaticBuffer in, out;
    bool have_input = ipc_first_input(cpu, &in);
    bool have_output = ipc_first_output(cpu, &out);
    if (have_input && have_output)
        printf("[HLE] Binder buffers: input=0x%llx/%u output=0x%llx/%u\n", (unsigned long long)in.address, in.size, (unsigned long long)out.address, out.size);
    if (!have_input || !have_output)
        printf("[HLE] Binder buffers unavailable: header=%08x/%08x input=%d output=%d\n", tls32(cpu,0), tls32(cpu,4), have_input, have_output);
    if (id != 1 || !have_input || !have_output || in.size < 28 || in.size > 4096 || out.size < 24)
        return false;
    u8 data[4096];
    if (!guest_copy(cpu, in.address, data, in.size, false)) return false;
    u32 size = get32(data), off = get32(data+4);
    if (trace_ipc_calls())
        printf("[HLE] Binder parcel input size=%u payload=%u offset=%u output=%u\n", in.size, size, off, out.size);
    if (off > in.size || size > in.size-off || size < 20) return false;
    const u8 *payload = data+off;
    u32 name_len = get32(payload+4);
    if (trace_ipc_calls()) printf("[HLE] Binder parcel token flags=%x name_length=%u\n", get32(payload), name_len);
    const char *name = "android.gui.IGraphicBufferProducer";
    if (name_len != strlen(name) || name_len > (size-8)/2) return false;
    for (u32 i=0; i<name_len; i++)
        if (payload[8+2*i] != (u8)name[i] || payload[9+2*i] != 0) return false;
    u32 params = (8 + (name_len+1)*2 + 3) & ~3u;
    if (params > size) return false;
    if (code == 3) {
        if (!p->buffer_queue_connected || size-params < 20 || out.size < 28) return false;
        u32 width = get32(payload+params+4), height = get32(payload+params+8);
        u32 format = get32(payload+params+12);
        u32 slot = 0;
        while (slot < 16) {
            if (p->buffer_slots[slot].present && !p->buffer_slots[slot].dequeued &&
                (!width || width == p->buffer_slots[slot].width) &&
                (!height || height == p->buffer_slots[slot].height) &&
                (!format || format == p->buffer_slots[slot].format)) break;
            slot++;
        }
        u8 reply[28] = {0};
        put32(reply, 12);
        put32(reply+4, 16);
        put32(reply+12, sizeof(reply));
        put32(reply+16, slot < 16 ? slot : UINT32_MAX);
        put32(reply+24, slot < 16 ? 0 : (u32)-11);
        if (!guest_copy(cpu, out.address, reply, sizeof(reply), true)) return false;
        if (slot < 16) p->buffer_slots[slot].dequeued = true;
        return true;
    }
    if (code == 1) {
        if (!p->buffer_queue_connected || size-params < 4) return false;
        u32 slot = get32(payload+params);
        if (slot >= 16 || !p->buffer_slots[slot].dequeued) return false;
        u32 len = p->buffer_slots[slot].size;
        u32 aligned = (len + 3) & ~3u;
        u8 reply[32 + sizeof(p->buffer_slots[slot].graphic_buffer)] = {0};
        if (32 + aligned > out.size) return false;
        put32(reply, 16+aligned);
        put32(reply+4, 16);
        put32(reply+12, 32+aligned);
        put32(reply+16, 1);
        put32(reply+20, len);
        memcpy(reply+28, p->buffer_slots[slot].graphic_buffer, len);
        return guest_copy(cpu, out.address, reply, 32+aligned, true);
    }
    if (code == 7 || code == 8) {
        if (!p->buffer_queue_connected || size-params < 12) return false;
        const u8 *args = payload+params;
        u32 slot = get32(args), length = get32(args+4);
        if (slot >= 16 || !p->buffer_slots[slot].dequeued || get32(args+8) != 0 ||
            length > size-params-12) return false;
        const u8 *input = args+12;
        bool cancel = code == 8;
        if (length != (cancel ? 36u : 84u)) return false;
        const u8 *fence = input + (cancel ? 0 : 48);
        u32 fence_count = get32(fence);
        if (fence_count > 4) return false;
        for (u32 i = 0; i < fence_count; ++i) {
            u32 id = get32(fence+4+8*i);
            u32 target = get32(fence+8+8*i);
            if (id != 1 || !p->gpu_execution || (s32)(p->gpu_execution->syncpoint-target) < 0)
                return false;
        }
        u8 reply[36] = {0};
        put32(reply, cancel ? 0 : 20);
        put32(reply+4, 16);
        put32(reply+12, cancel ? 16 : 36);
        if (cancel) {
            if (!guest_copy(cpu, out.address, reply, 16, true)) return false;
        } else {
            const u8 *buffer = p->buffer_slots[slot].graphic_buffer;
            u32 nv = p->buffer_slots[slot].nvmap_id - 1;
            u32 w = p->buffer_slots[slot].width, h = p->buffer_slots[slot].height;
            if (out.size < sizeof(reply) || p->buffer_slots[slot].size < 156 ||
                p->buffer_slots[slot].format != 1 || w != SWITCH_SCREEN_W || h != SWITCH_SCREEN_H ||
                nv >= p->nvmap_count || !p->nvmap[nv].allocated || get32(buffer+84) != 1) return false;
            const u8 *plane = buffer+92;
            u32 layout = get32(plane+16), pitch = get32(plane+20), offset = get32(plane+28);
            u32 block_height = get32(plane+36);
            u64 bytes = get64(plane+56);
            if (get32(plane) != w || get32(plane+4) != h || (layout != 1 && layout != 3) ||
                offset > p->nvmap[nv].size || !bytes || bytes > p->nvmap[nv].size-offset ||
                bytes > 64*1024*1024 || p->nvmap[nv].address > UINT64_MAX-offset) return false;
            u64 profile_begin = frame_profile_time();
            u8 *source = malloc(bytes);
            size_t pixels = (size_t)w*h*4;
            u8 *rgba = malloc(pixels);
            /* Rendered pixels are written back from Metal lazily; present needs them now. */
            bool ready = source && rgba && gpu_present_sync(p, cpu) &&
                guest_copy(cpu, p->nvmap[nv].address+offset, source, bytes, false) &&
                surface_decode_rgba8(source, bytes, w, h, pitch, layout == 3, block_height, rgba, pixels);
            free(source);
            put32(reply+16, w);
            put32(reply+20, h);
            if (ready) ready = guest_copy(cpu, out.address, reply, sizeof(reply), true);
            if (ready) {
                if (getenv("SWITCHOS_TRACE_SHADER_OUTPUT")) {
                    u32 first = get32(rgba), different = 0;
                    for (size_t i = 4; i < pixels; i += 4)
                        if (get32(rgba+i) != first) ++different;
                    fprintf(stderr,"[GPU-FRAME] nvmap=%u offset=%x layout=%u pitch=%u block=%u pixel=%08x different=%u\n",
                            nv+1,offset,layout,pitch,block_height,first,different);
                }
                u64 before_present = frame_profile_time();
                display_update(rgba, w, h);
                /* Leave runnable time for guest workers between frame submissions. */
                p->binder_next_frame_tick = cpu->system_counter + 19200000 / 60;
                frame_profile_finish(profile_begin, before_present);
                printf("[HLE] Consumed guest frame from slot %u (%ux%u)\n", slot, w, h);
            }
            free(rgba);
            if (!ready) return false;
        }
        p->buffer_slots[slot].dequeued = false;
        return true;
    }
    if (code == 14) {
        if (!p->buffer_queue_connected || size-params < 8) return false;
        const u8 *arg = payload+params;
        u32 slot = get32(arg), present = get32(arg+4);
        if (slot >= 16 || present > 1 || p->buffer_slots[slot].dequeued) return false;
        if (present) {
            if (size-params < 16) return false;
            u32 len=get32(arg+8), fds=get32(arg+12);
            if (fds || len < 92 || len > sizeof(p->buffer_slots[slot].graphic_buffer) || len > size-params-16) return false;
            const u8 *buffer=arg+16;
            u32 ints=get32(buffer+36), nv_id=get32(buffer+44);
            if (get32(buffer) != 0x47424652 || get32(buffer+32) || ints > (len-40)/4 ||
                get32(buffer+52) != 0xdaffcaff || !nv_id || nv_id>p->nvmap_count ||
                !p->nvmap[nv_id-1].allocated) return false;
            if (len >= 156)
                printf("[HLE] Plane %ux%u layout=%u pitch=%u offset=%u size=%llu\n",
                       get32(buffer+92), get32(buffer+96), get32(buffer+108), get32(buffer+112),
                       get32(buffer+120), (unsigned long long)get64(buffer+148));
            memcpy(p->buffer_slots[slot].graphic_buffer, buffer, len);
            p->buffer_slots[slot].size=len; p->buffer_slots[slot].nvmap_id=nv_id;
            p->buffer_slots[slot].width=get32(buffer+4); p->buffer_slots[slot].height=get32(buffer+8);
            p->buffer_slots[slot].format=get32(buffer+16); p->buffer_slots[slot].present=true;
            printf("[HLE] Buffer slot %u registered: nvmap=%u %ux%u format=%u (not yet presented)\n",
                   slot, nv_id, p->buffer_slots[slot].width, p->buffer_slots[slot].height, p->buffer_slots[slot].format);
        } else {
            memset(&p->buffer_slots[slot], 0, sizeof(p->buffer_slots[slot]));
        }
        u8 reply[20]={0}; put32(reply,4); put32(reply+4,16); put32(reply+12,20);
        return guest_copy(cpu, out.address, reply, sizeof(reply), true);
    }
    if (code == 9) {
        if (size-params < 4 || !p->buffer_queue_connected) return false;
        u32 query = get32(payload+params), value = 0, status = 0;
        if (query == 0) value = 1280;
        else if (query == 1) value = 720;
        else if (query == 2) value = 1; /* NATIVE_WINDOW_FORMAT: RGBA_8888 */
        else status = (u32)-22; /* Unsupported query: Android BAD_VALUE. */
        u8 reply[24] = {0};
        put32(reply, 8); put32(reply+4, 16); put32(reply+12, 24);
        put32(reply+16, value); put32(reply+20, status);
        printf("[HLE] Buffer producer query %u status=%d\n", query, (s32)status);
        return guest_copy(cpu, out.address, reply, sizeof(reply), true);
    }
    if (code != 10 || size-params < 12 || out.size < 36) return false;
    u32 listener = get32(payload+params), api = get32(payload+params+4);
    if (listener || api < 1 || api > 4 || p->buffer_queue_connected) return false;
    u8 reply[36] = {0};
    put32(reply, 20); put32(reply+4, 16); put32(reply+12, 36);
    put32(reply+16, 1280); put32(reply+20, 720);
    if (!guest_copy(cpu, out.address, reply, sizeof(reply), true)) return false;
    p->buffer_queue_connected = true; p->buffer_queue_api = api;
    printf("[HLE] Buffer producer connected api=%u (no buffers or renderer yet)\n", api);
    return true;
}
/* Tracks nvmap objects only; GPU mappings and command execution are separate. */
static bool nvmap_ioctl(LoaderProbe *p, Arm64Cpu *cpu, u32 request) {
    NvStaticBuffer in, out[2]; unsigned count; u8 data[32] = {0};
    size_t size = request == 0xc0080101 || request == 0xc0080103 || request == 0xc008010e ? 8 : request == 0xc0200104 ? 32 : request == 0xc00c0109 ? 12 : request == 0xc0180105 ? 24 : 0;
    if (!size || !nv_static_buffers(cpu, &in, out, &count) || !count || in.size < size || out[0].size < size ||
        !guest_copy(cpu, in.address, data, size, false)) return false;
    if (request == 0xc0080101) {
        u32 bytes = get32(data);
        if (!bytes || p->nvmap_count >= sizeof(p->nvmap)/sizeof(p->nvmap[0])) return false;
        u32 id = ++p->nvmap_count; p->nvmap[id-1].size = bytes; p->nvmap[id-1].refs = 1;
        put32(data+4, id);
        printf("[HLE] nvmap create id=%u size=0x%x\n", id, bytes);
    } else if (request == 0xc008010e || request == 0xc0080103) {
        u32 id = get32(data + (request == 0xc008010e ? 4 : 0));
        if (!id || id > p->nvmap_count || !p->nvmap[id-1].size || !p->nvmap[id-1].refs) return false;
        if (request == 0xc008010e) put32(data, id);
        else {
            if (p->nvmap[id-1].refs == UINT32_MAX) return false;
            p->nvmap[id-1].refs++; put32(data+4, id);
        }
        printf("[HLE] nvmap %s id=%u refs=%u\n", request == 0xc008010e ? "get-id" : "from-id", id, p->nvmap[id-1].refs);
    } else if (request == 0xc0200104) {
        u32 id = get32(data), alignment = get32(data+12); u64 addr = get64(data+24);
        if (!id || id > p->nvmap_count || !addr || !mem_get_ptr(&g_bus, mmu_translate(cpu, addr))) return false;
        p->nvmap[id-1].address = addr; p->nvmap[id-1].alignment = alignment; p->nvmap[id-1].kind = data[16];
        p->nvmap[id-1].allocated = true;
        printf("[HLE] nvmap track id=%u address=0x%llx\n", id, (unsigned long long)addr);
    } else {
        u32 id = get32(data);
        if (!id || id > p->nvmap_count || !p->nvmap[id-1].size) return false;
        if (request == 0xc00c0109) {
            u32 param = get32(data+4), value;
            switch (param) {
            case 1: value=p->nvmap[id-1].size; break;
            case 2: value=p->nvmap[id-1].alignment; break;
            case 4: value=0x40000000; break;
            case 5: value=p->nvmap[id-1].kind; break;
            case 6: value=0; break;
            default: return false;
            }
            put32(data+8,value);
        } else {
            if (!p->nvmap[id-1].refs) return false;
            if (--p->nvmap[id-1].refs == 0) {
                put64(data+8,p->nvmap[id-1].address); put32(data+16,p->nvmap[id-1].size);
                p->nvmap[id-1].size=0; p->nvmap[id-1].allocated=false;
            } else { put64(data+8,0); put32(data+16,0); }
            put32(data+20,0);
        }
    }
    return guest_copy(cpu, out[0].address, data, size, true);
}

/* Reservation metadata only; no GPU page-table mappings are created here. */
static bool gpu_as_ioctl(LoaderProbe *p, Arm64Cpu *cpu, u32 request) {
    NvStaticBuffer in, out[2]; unsigned count; u8 data[64] = {0};
    if (!nv_static_buffers(cpu, &in, out, &count) || !count) return false;
    if (request == 0x40284109) {
        if (in.size < 40 || !guest_copy(cpu, in.address, data, 40, false)) return false;
        p->gpu_as_initialized = true; p->gpu_va_next = 0x100000000ULL;
        printf("[HLE] Initialized GPU address-space metadata\n"); return true;
    }
    if (!p->gpu_as_initialized) return false;
    if (request == 0x40044101) {
        if (in.size < 4 || !guest_copy(cpu,in.address,data,4,false) || get32(data)!=4 || p->gpu_channel_bound) return false;
        p->gpu_channel_bound=true;
        printf("[HLE] Bound GPU channel to address-space metadata (GPU execution unavailable)\n");
        return true;
    }
    if (request == 0xc0404108) {
        if (in.size < 64 || out[0].size < 64 || !guest_copy(cpu, in.address, data, 16, false)) return false;
        put32(data+8, 48);
        put64(data+16, 0x100000000ULL); put32(data+24,0x1000); put64(data+32,0x100000);
        put64(data+40, 0x200000000ULL); put32(data+48,0x10000); put64(data+56,0x10000);
        if (!guest_copy(cpu, out[0].address, data, 64, true)) return false;
        if (count > 1 && out[1].size && !guest_copy(cpu, out[1].address, data+16, out[1].size < 48 ? out[1].size : 48, true)) return false;
        return true;
    }
    if (request == 0xc0284106) {
        if (in.size < 40 || out[0].size < 40 || !guest_copy(cpu, in.address, data, 40, false)) return false;
        u32 flags=get32(data), id=get32(data+8); u64 offset=get64(data+16), size=get64(data+24), address=get64(data+32);
        printf("[HLE] GPU map request flags=0x%x id=%u offset=0x%llx size=0x%llx address=0x%llx\n", flags, id,
               (unsigned long long)offset, (unsigned long long)size, (unsigned long long)address);
        if (!id || id>p->nvmap_count || !p->nvmap[id-1].allocated || offset>p->nvmap[id-1].size || p->gpu_map_count>=sizeof(p->gpu_maps)/sizeof(p->gpu_maps[0])) return false;
        u64 backed;
        if (!gpu_mapping_lengths(p->nvmap[id-1].size, offset, size, flags & 1, &size, &backed)) return false;
        if (flags & 1) {
            bool within=false;
            for (u32 i=0;i<p->gpu_reservation_count;i++) {
                u64 start=p->gpu_reservations[i].address, len=p->gpu_reservations[i].size;
                if (address>=start && address-start<=len && size<=len-(address-start)) { within=true; break; }
            }
            if (!within) return false;
        } else {
            address=(p->gpu_va_next+0xfff)&~0xfffULL;
            if (address > (1ULL<<40) || size > (1ULL<<40)-address) return false;
            p->gpu_va_next=address+size;
        }
        u32 n=p->gpu_map_count++;
        p->gpu_maps[n].gpu_address=address; p->gpu_maps[n].guest_address=p->nvmap[id-1].address+offset;
        p->gpu_maps[n].size=size; p->gpu_maps[n].backed_size=backed; p->gpu_maps[n].nvmap_id=id;
        put64(data+32,address);
        printf("[HLE] Tracked GPU mapping 0x%llx -> guest 0x%llx size=0x%llx\n", (unsigned long long)address, (unsigned long long)p->gpu_maps[n].guest_address, (unsigned long long)size);
        if (backed != size) printf("[HLE] GPU mapping has 0x%llx backed bytes; padding is inaccessible (provisional)\n", (unsigned long long)backed);
        return guest_copy(cpu,out[0].address,data,40,true);
    }
    if (request == 0xc0184102) {
        if (in.size < 24 || out[0].size < 24 || !guest_copy(cpu, in.address, data, 24, false)) return false;
        u32 pages=get32(data), page_size=get32(data+4), flags=get32(data+8);
        u64 align=get64(data+16), size=(u64)pages*page_size;
        if (!pages || !page_size || (page_size & (page_size-1)) || !size || flags || p->gpu_reservation_count>=128) return false;
        if (align < page_size) align=page_size;
        if ((align & (align-1)) || align > (1ULL<<32)) return false;
        u64 address=(p->gpu_va_next + align-1) & ~(align-1);
        if (address > (1ULL<<40) || size > (1ULL<<40)-address) return false;
        p->gpu_reservations[p->gpu_reservation_count].address=address;
        p->gpu_reservations[p->gpu_reservation_count++].size=size; p->gpu_va_next=address+size;
        put64(data+16,address); printf("[HLE] Reserved GPU VA 0x%llx size=0x%llx\n",(unsigned long long)address,(unsigned long long)size);
        return guest_copy(cpu,out[0].address,data,24,true);
    }
    return false;
}

static u32 gpu_find_mapping(const LoaderProbe *p, u64 address) {
    for (u32 i = p->gpu_map_count; i > 0; --i)
        if (address >= p->gpu_maps[i-1].gpu_address &&
            address-p->gpu_maps[i-1].gpu_address < p->gpu_maps[i-1].backed_size)
            return i-1;
    return p->gpu_map_count;
}

/* Translate GPU virtual addresses through nvmap's backed spans. */
static bool gpu_copy(LoaderProbe *p, Arm64Cpu *cpu, u64 address, u8 *dst, size_t size, bool write) {
    while (size) {
        u32 index = gpu_find_mapping(p,address);
        if (index == p->gpu_map_count) return false;
        u64 offset = address-p->gpu_maps[index].gpu_address;
        if (offset >= p->gpu_maps[index].backed_size) return false;
        u32 id = p->gpu_maps[index].nvmap_id;
        if (!id || id > p->nvmap_count || !p->nvmap[id-1].allocated) return false;
        u64 available = p->gpu_maps[index].backed_size-offset;
        size_t chunk = available < size ? (size_t)available : size;
        if (!guest_copy(cpu,p->gpu_maps[index].guest_address+offset,dst,chunk,write)) return false;
        address += chunk;
        dst += chunk;
        size -= chunk;
    }
    return true;
}

typedef struct {
    LoaderProbe *probe;
    Arm64Cpu *cpu;
    pthread_mutex_t translate_lock;
    u64 generation;
} ChannelMemory;

static u64 gpu_memory_generation;
static bool channel_memory(void *context, u64 address, u8 *data, size_t size, bool write);

/* Write Metal-rendered pixels back to guest memory outside a GPU submission. */
static bool gpu_present_sync(LoaderProbe *p, Arm64Cpu *cpu) {
    ChannelMemory memory = {.probe = p, .cpu = cpu, .translate_lock = PTHREAD_MUTEX_INITIALIZER,
                            .generation = ++gpu_memory_generation};
    metal_gpu_bind_memory(channel_memory, &memory);
    bool ok = metal_gpu_flush();
    metal_gpu_bind_memory(NULL, NULL);
    pthread_mutex_destroy(&memory.translate_lock);
    return ok;
}

static bool channel_memory(void *context, u64 address, u8 *data, size_t size, bool write) {
    ChannelMemory *memory = context;
    /* Small cache of host-contiguous spans (not single pages): a full-surface
       clear or a large texture read then resolves to one translation plus a
       direct memcpy, instead of a page walk and mapping search per 4 KiB. */
    enum { SPAN_SLOTS = 16, SPAN_MAX = 8u << 20 /* 8 MiB cap per entry */ };
    static _Thread_local u64 generation;
    static _Thread_local struct { u64 begin, end; u8 *host; } spans[SPAN_SLOTS];
    static _Thread_local unsigned victim;
    if (generation != memory->generation) {
        memset(spans,0,sizeof(spans));
        generation = memory->generation;
        victim = 0;
    }
    for (unsigned s = 0; s < SPAN_SLOTS; ++s)
        if (spans[s].end > spans[s].begin && address >= spans[s].begin &&
            address < spans[s].end && size <= spans[s].end-address) {
            u8 *host = spans[s].host + (address-spans[s].begin);
            if (write) memcpy(host,data,size); else memcpy(data,host,size);
            return true;
        }
    LoaderProbe *p = memory->probe;
    u32 index = gpu_find_mapping(p,address);
    if (index == p->gpu_map_count) return false;
    u32 id = p->gpu_maps[index].nvmap_id;
    if (!id || id > p->nvmap_count || !p->nvmap[id-1].allocated) return false;
    u64 begin = p->gpu_maps[index].gpu_address;
    u64 end = begin + p->gpu_maps[index].backed_size;
    /* Preserve priority for overlapping mappings. These translations can only
       be reused within a submission, while the guest is stopped. */
    for (u32 i = index+1; i < p->gpu_map_count; ++i) {
        u64 other = p->gpu_maps[i].gpu_address;
        u64 other_end = other + p->gpu_maps[i].backed_size;
        if (other > address && other < end) end = other;
        if (other_end <= address && other_end > begin) begin = other_end;
    }
    u64 map_va = p->gpu_maps[index].guest_address - p->gpu_maps[index].gpu_address;
    pthread_mutex_lock(&memory->translate_lock);
    /* Translate the page holding `address`, then grow the span in both
       directions as far as the guest-physical pages stay contiguous (so a
       single host pointer is valid for the whole run), bounded by the mapping,
       the SDRAM window, and SPAN_MAX. */
    u64 page = address & ~0xFFFULL;
    u64 pa = mmu_translate(memory->cpu, map_va + page);
    u64 span_begin = page, span_end = page + 0x1000;
    u64 host_begin = pa;
    bool direct = g_bus.sdram_ptr && pa >= g_bus.sdram_base && pa < g_bus.sdram_end;
    if (direct) {
        while (span_begin > begin && page-span_begin < SPAN_MAX) {
            u64 prev = span_begin - 0x1000;
            if (mmu_translate(memory->cpu, map_va + prev) != host_begin - 0x1000) break;
            span_begin = prev; host_begin -= 0x1000;
        }
        while (span_end < end && span_end-span_begin < SPAN_MAX) {
            u64 next_pa = mmu_translate(memory->cpu, map_va + span_end);
            if (next_pa != host_begin + (span_end-span_begin)) break;
            span_end += 0x1000;
        }
        if (host_begin < g_bus.sdram_base ||
            host_begin + (span_end-span_begin) > g_bus.sdram_end) direct = false;
    }
    pthread_mutex_unlock(&memory->translate_lock);
    if (!direct || size > span_end-address) {
        pthread_mutex_lock(&memory->translate_lock);
        bool copied = gpu_copy(p,memory->cpu,address,data,size,write);
        pthread_mutex_unlock(&memory->translate_lock);
        return copied;
    }
    unsigned slot = victim++ % SPAN_SLOTS;
    spans[slot].begin = span_begin;
    spans[slot].end = span_end;
    spans[slot].host = g_bus.sdram_ptr + (host_begin-g_bus.sdram_base);
    u8 *host = spans[slot].host + (address-span_begin);
    if (write) memcpy(host,data,size); else memcpy(data,host,size);
    return true;
}

static bool gpu_submit(LoaderProbe *p, Arm64Cpu *cpu, u32 command, u32 request,
                       const NvStaticBuffer *in, const NvStaticBuffer *out) {
    u8 header[24];
    if (out->size < sizeof(header) || in->size < sizeof(header) || !guest_copy(cpu,in->address,header,sizeof(header),false))
        return false;
    u32 entries = get32(header+8);
    u64 source = get64(header);
    if (!entries || entries > p->gpu_fifo_capacity) return false;
    if ((request & 0xff) == 8) {
        if (entries > (in->size-sizeof(header))/8) return false;
        source = in->address+sizeof(header);
    } else if (command == 11) {
        /* Ioctl2 supplies the entry array inline via an input buffer. */
        u32 h0 = tls32(cpu,0), h1 = tls32(cpu,4), off = 8;
        u32 statics = (h0 >> 16) & 15;
        if (h1 & 0x80000000u) {
            u32 sp = tls32(cpu,off);
            off += 4 + (sp&1 ? 8 : 0) + 4*(((sp>>1)&15)+((sp>>5)&15));
        }
        if (statics >= 2 && off+16 <= 256) {
            u32 desc = tls32(cpu,off+8);
            if (entries > (desc >> 16)/8) return false;
            source = tls32(cpu,off+12) | (u64)((desc>>12)&15)<<32 | (u64)((desc>>6)&63)<<36;
        } else if (statics == 1 && ((h0>>20)&15) && off+20 <= 256) {
            u32 attr = tls32(cpu,off+16);
            if (entries > tls32(cpu,off+8)/8) return false;
            source = tls32(cpu,off+12) | (u64)((attr>>28)&15)<<32 | (u64)((attr>>2)&0x3fffff)<<36;
        } else return false;
    }
    if (!source || source > UINT64_MAX-entries*8ULL ||
        !guest_copy(cpu,source,(u8 *)p->gpu_fifo,entries*8ULL,false)) return false;
    MaxwellChannel *channel = p->gpu_execution;
    const u32 flags = get32(header+12);
    /* 0x100 accounts for increments emitted by the submitted methods. */
    if (channel->error || (flags & ~0x105u) ||
        ((flags & 1) && (get32(header+16) != 1 ||
                         (s32)(channel->syncpoint - get32(header+20)) < 0)))
        return false;
    const u32 before = channel->syncpoint;
    ChannelMemory memory = {.probe = p, .cpu = cpu, .translate_lock = PTHREAD_MUTEX_INITIALIZER,
                            .generation = ++gpu_memory_generation};
    channel->parallel_raster = true;
    channel->timestamp = cpu->system_counter;
    u64 profile_begin = frame_profile_time();
    for (u32 i = 0; i < entries; ++i) {
        u64 entry = p->gpu_fifo[i];
        u64 address = entry & 0xfffffffffcULL;
        u32 words = (entry >> 42) & 0x1fffff;
        if (!words) {
            if (entry) return false;
            continue;
        }
        /* NVN marks submitted pushbuffers as subroutine level even though the
           ioctl supplies their full execution order. Conditional fetch still
           requires channel control state. */
        if (entry & 1) {
            printf("[GPU] Conditional fetch entry 0x%016llx is unsupported\n",(unsigned long long)entry);
            goto failed;
        }
        u32 *pushbuffer = malloc((size_t)words * 4);
        if (!pushbuffer) goto failed;
        bool ok = gpu_copy(p,cpu,address,(u8 *)pushbuffer,(size_t)words*4,false) &&
                  maxwell_execute(channel,pushbuffer,words,channel_memory,&memory);
        free(pushbuffer);
        if (!ok) goto failed;
    }
    if (!maxwell_finish(channel,channel_memory,&memory)) goto failed;
    if ((flags & 0x100) && channel->syncpoint-before != get32(header+20))
        goto failed;
    put32(header+12,0);
    put32(header+16,1);
    put32(header+20,channel->syncpoint);
    if (!guest_copy(cpu,out->address,header,sizeof(header),true)) goto failed;
    if (profile_begin) frame_profile.gpu += frame_profile_time() - profile_begin;
    pthread_mutex_destroy(&memory.translate_lock);
    if (trace_ipc_calls()) printf("[GPU] Executed %u FIFO entries, syncpoint 1=%u\n",entries,channel->syncpoint);
    if (getenv("SWITCHOS_GPU_STATS")) {
        u64 metal_draws, cpu_draws;
        metal_gpu_stats(&metal_draws, &cpu_draws);
        printf("[GPU-STATS] metal=%llu cpu=%llu\n", (unsigned long long)metal_draws, (unsigned long long)cpu_draws);
    }
    if (getenv("SWITCHOS_GPU_STATS"))
        printf("[GPU-STATS] draws submitted=%llu completed=%llu skipped_geom=%llu failed=%llu clears_ok=%llu clears_failed=%llu\n",
               (unsigned long long)channel->draw_stats.submitted, (unsigned long long)channel->draw_stats.completed,
               (unsigned long long)channel->draw_stats.skipped_geometry, (unsigned long long)channel->draw_stats.failed,
               (unsigned long long)channel->draw_stats.clears_ok, (unsigned long long)channel->draw_stats.clears_failed);
    return true;
failed:
    pthread_mutex_destroy(&memory.translate_lock);
    if (!channel->error) channel->error = "invalid submission or fence";
    printf("[GPU] Execution stopped at class 0x%x method 0x%x: %s\n",
           channel->error_class,channel->error_method,channel->error);
    if (channel->shader_fault) printf("[GPU] Shader instruction 0x%016llx\n", (unsigned long long)channel->shader_fault);
    return false;
}

static bool gpu_channel_ioctl(LoaderProbe *p, Arm64Cpu *cpu, u32 command, u32 request) {
    if (!p->gpu_device_open || !p->gpu_channel_bound) return false;
    NvStaticBuffer in, out[2]; unsigned count; u8 data[32];
    if (!nv_static_buffers(cpu,&in,out,&count)) return false;
    if ((request & 0xff00) == 0x4800 && ((request & 0xff) == 8 || (request & 0xff) == 0x1b)) {
        return p->gpu_fifo && p->gpu_execution && count && gpu_submit(p,cpu,command,request,&in,&out[0]);
    }
    if (request == 0x40044801) {
        if (in.size<4 || !guest_copy(cpu,in.address,data,4,false) || get32(data)!=2) return false;
        p->gpu_channel_nvmap_bound=true;
        printf("[HLE] Bound nvmap to GPU channel metadata (GPU execution unavailable)\n");
        return true;
    }
    if (request == 0x40084714) { /* SetUserData */
        if (in.size < 8 || !guest_copy(cpu,in.address,data,8,false)) return false;
        p->gpu_channel_user_data = get64(data);
        return true;
    }
    if (request == 0x80084715) { /* GetUserData */
        if (!count || out[0].size < 8) return false;
        put64(data,p->gpu_channel_user_data);
        return guest_copy(cpu,out[0].address,data,8,true);
    }
    if (request == 0x40044803) { /* SetTimeout */
        if (in.size < 4 || !guest_copy(cpu,in.address,data,4,false)) return false;
        p->gpu_channel_timeout = get32(data);
        return true;
    }
    if (request == 0xc004481d) { /* SetTimeslice */
        if (in.size < 4 || !count || out[0].size < 4 ||
            !guest_copy(cpu,in.address,data,4,false) ||
            !guest_copy(cpu,out[0].address,data,4,true)) return false;
        p->gpu_channel_timeslice = get32(data);
        return true;
    }
    if (request == 0xc010480b) { /* ZCullBind */
        if (in.size < 16 || !count || out[0].size < 16 ||
            !guest_copy(cpu,in.address,data,16,false)) return false;
        u64 address = get64(data);
        u8 checked;
        if (address && !gpu_copy(p,cpu,address,&checked,1,false)) return false;
        if (!guest_copy(cpu,out[0].address,data,16,true)) return false;
        p->gpu_zcull_address = address;
        p->gpu_zcull_mode = get32(data+8);
        return true;
    }
    if (request == 0xc020481a) { /* AllocGpfifoEx2 */
        if (!p->gpu_channel_nvmap_bound || p->gpu_fifo || in.size < 32 ||
            !count || out[0].size < 32 || !guest_copy(cpu, in.address, data, 32, false))
            return false;
        u32 entries = get32(data);
        if (!entries || entries > (1u << 20)) return false;
        u64 *ring = calloc(entries, sizeof(*ring));
        MaxwellChannel *execution = calloc(1, sizeof(*execution));
        if (!ring || !execution) {
            free(ring);
            free(execution);
            return false;
        }
        /* The single emulated channel owns syncpoint 1, initially at zero. */
        put32(data+12, 1);
        put32(data+16, 0);
        if (!guest_copy(cpu, out[0].address, data, 32, true)) {
            free(ring);
            free(execution);
            return false;
        }
        p->gpu_execution = execution;
        p->gpu_fifo = ring;
        p->gpu_fifo_capacity = entries;
        printf("[HLE] Allocated GPU command FIFO with %u entries\n", entries);
        return true;
    }
    if (request == 0xc018480c) { /* SetErrorNotifier */
        if (in.size < 24 || !count || out[0].size < 24 ||
            !guest_copy(cpu, in.address, data, 24, false)) return false;
        u32 id = get32(data+16);
        u64 offset = get64(data);
        u8 status[16] = {0};
        if (id && (id > p->nvmap_count || !p->nvmap[id-1].allocated ||
                   offset > p->nvmap[id-1].size ||
                   sizeof(status) > p->nvmap[id-1].size-offset ||
                   p->nvmap[id-1].address > UINT64_MAX-offset ||
                   !guest_copy(cpu,p->nvmap[id-1].address+offset,status,sizeof(status),true)))
            return false;
        if (!guest_copy(cpu, out[0].address, data, 24, true)) return false;
        p->gpu_notifier_nvmap = id;
        p->gpu_notifier_offset = offset;
        printf("[HLE] GPU error notifier nvmap=%u offset=0x%llx\n", id, (unsigned long long)offset);
        return true;
    }
    if (request == 0xc0104809) {
        if (!p->gpu_channel_nvmap_bound || p->gpu_channel_class || in.size<16 || !count || out[0].size<16 ||
            !guest_copy(cpu,in.address,data,16,false)) return false;
        u32 cls=get32(data), flags=get32(data+4);
        if ((cls!=0x902d && cls!=0xb197 && cls!=0xb1c0 && cls!=0xa140 && cls!=0xb0b5 && cls!=0xb06f) || (flags & ~1u)) return false;
        put64(data+8,1);
        if (!guest_copy(cpu,out[0].address,data,16,true)) return false;
        p->gpu_channel_class=cls;
        printf("[HLE] GPU context class 0x%x tracked; execution unavailable\n",cls);
        return true;
    }
    return false;
}

static void end_registration(LoaderProbe *p, Arm64Cpu *cpu) {
    if (p->reg_buffers_saved) {
        guest_copy(cpu, p->reg_stack, p->reg_saved, sizeof(p->reg_saved), true);
        guest_copy(cpu, cpu->tpidrro_el0, p->tls_saved, sizeof(p->tls_saved), true);
        p->reg_buffers_saved = false;
    }
}

static void start_svc(Arm64Cpu *cpu, u32 id) {
    cpu_inject_svc(cpu, id);
}

/* Create or signal an event in the calling guest process. */
static void ipc_event_svc(LoaderProbe *probe, Arm64Cpu *cpu, u32 svc, u32 token,
                          bool domain, u32 *reader, u32 *writer) {
    probe->event_pending = true;
    probe->event_vi = !domain;
    probe->ipc_event_reader = reader;
    probe->ipc_event_writer = writer;
    probe->event_binder = probe->event_nv = false;
    probe->event_pc = cpu->pc;
    probe->event_thread = cpu->tpidrro_el0;
    probe->event_pstate = cpu->pstate;
    probe->event_token = token;
    memcpy(probe->event_regs, cpu->x, sizeof(probe->event_regs));
    memcpy(probe->event_vectors, cpu->v, sizeof(probe->event_vectors));
    cpu->x[0] = svc == 0x45 ? 0 : *writer;
    cpu->x[1] = 0;
    probe->injected_svc = svc;
    probe->event_gate_bypassed = false;
    cpu_inject_svc(cpu, svc);
}

/* ---------------------------------------------------------------------------
   Generic traced HLE services.

   Services listed in trace_services[] are not running in the guest. GetService
   for them returns a fake handle; every request is logged and answered only from
   trace_replies[]. Anything missing from that table is reported as UNSUPPORTED
   and fails with 0xf601 so the gap is explicit in the trace.
   --------------------------------------------------------------------------- */
enum { TR_EMPTY, TR_U8, TR_U32, TR_U64, TR_OBJECT, TR_EVENT, TR_ZEROS /* value = byte count */, TR_EVENT2 /* two copy handles */, TR_FAIL /* value = result code */, TR_ZEROBUF /* zero-fill the output buffer, empty reply */, TR_EVENT_U8 /* copy handle + u8 value */ };
typedef struct { const char *iface; u32 command; u8 kind; u64 value; const char *child; } TraceReply;

/* Services qlaunch's NPDM grants that no running sysmodule or other HLE provides.
   Names it is not granted still go to the real sm, which refuses them. */
static const char *const trace_services[] = { "olsc:s", "audctl", "pctl:s", "acc:su", "acc:u1", "acc:u0", "nifm:s", "btm:sys", "friend:m",
    "pdm:qry", "ovln:snd", "audin:u", "banana", "bcat:m", "bsd:a", "bsdcfg", "capmtp", "caps:a", "erpt:c", "erpt:r",
    "eupld:r", "htc", "htc:tenv", "htcs:sys", "hwopus", "irs", "ldn:s", "mig:usr", "mii:e", "miiimg", "news:m", "news:c", "news:p", "news:v", "news:a",
    "nfp:sys", "ngc:u", "ngct:s", "nim:shp", "notif:s", "npns:s", "nsd:u", "nsd:a", "ntc", "prepo:u", "prepo:m", "prepo:s", "sfdnsres", "ssl", "time:u" };
static const TraceReply trace_replies[] = {
    { "", UINT32_MAX, TR_EMPTY, 0, NULL }, /* sentinel; real entries are added as the guest asks */
    { "olsc:s", 10000, TR_OBJECT, 0, "olsc:s" },   /* CloneService -> IOlscServiceForSystemService */
    { "olsc:s", 0, TR_OBJECT, 0, "olsc:ITransferTaskListController" }, /* OpenTransferTaskListController */
    { "olsc:ITransferTaskListController", 5, TR_OBJECT, 0, "olsc:INativeHandleHolder" }, /* GetNativeHandleHolder */
    /* Command 8 returns a different interface (proxy 0x841b270 uses constructor 0x841b7c0); not yet called. */
    { "olsc:ITransferTaskListController", 9, TR_OBJECT, 0, "olsc:INativeHandleHolder" }, /* verified: proxy 0x841b300 shares cmd 5 constructor 0x841b5c0 */
    { "olsc:INativeHandleHolder", 0, TR_EVENT, 0, NULL },   /* GetNativeHandle: event, never signaled */
    /* audctl 5000 returns an object (non-domain out-object helper 0x80e8a00, proxy 0x8324400).
       Assumed IAudioController (as in yuzu); confirmed only by the commands sent on it next. */
    { "audctl", 5000, TR_OBJECT, 0, "audctl" },
    { "audctl", 13, TR_U32, 1, NULL },          /* GetOutputModeSetting(target): 1 = stereo (2ch) */
    { "audctl", 12, TR_U32, 0, NULL },          /* GetForceMutePolicy: 0 = disabled */
    { "audctl", 18, TR_U32, 0, NULL },          /* GetHeadphoneOutputLevelMode: 0 = normal */
    { "audctl", 24, TR_U32, 0x3f800000, NULL }, /* GetSystemOutputMasterVolume: 1.0f */
    { "audctl", 31, TR_U8, 0, NULL },           /* IsSpeakerAutoMuteEnabled: false */
    /* pctl:s 1 CreateServiceWithoutInitialize(pid, u64): out object (helper 0x800a0a0 parses an out object). */
    { "pctl:s", 1, TR_OBJECT, 0, "pctl:IParentalControlService" },
    { "pctl:IParentalControlService", 1, TR_EMPTY, 0, NULL }, /* Initialize: no input (domain data size 0x10), empty reply */
    { "pctl:IParentalControlService", 1031, TR_U8, 0, NULL }, /* IsRestrictionEnabled: fresh console, none */
    { "pctl:IParentalControlService", 1032, TR_U32, 0, NULL }, /* GetSafetyLevel: 0 = none (u32 helper 0x800d028) */
    { "pctl:IParentalControlService", 1035, TR_ZEROS, 3, NULL }, /* GetCurrentSettings: 3-byte RestrictionSettings (helper 0x805f058), none */
    { "pctl:IParentalControlService", 1006, TR_U8, 0, NULL }, /* IsRestrictionTemporaryUnlocked: helper 0x8055c00 reads u8 */
    { "pctl:IParentalControlService", 145601, TR_ZEROS, 0x44, NULL }, /* play-timer settings v2: helper 0x8061d10 copies 0x44 bytes; zero = timer off */
    { "pctl:IParentalControlService", 1403, TR_U8, 0, NULL }, /* IsPairingActive: false */
    { "pctl:IParentalControlService", 1432, TR_EVENT, 0, NULL }, /* GetSynchronizationEvent (helper 0x800ac58 reads a copy handle) */
    { "pctl:IParentalControlService", 1451, TR_EMPTY, 0, NULL }, /* No play timer is configured. */
    { "pctl:IParentalControlService", 1452, TR_EMPTY, 0, NULL }, /* StopPlayTimer */
    { "pctl:IParentalControlService", 1453, TR_U8, 0, NULL },    /* IsPlayTimerEnabled: false */
    { "pctl:IParentalControlService", 1455, TR_U8, 0, NULL },    /* IsRestrictedByPlayTimer: false */
    { "pctl:IParentalControlService", 1454, TR_U64, 0, NULL },   /* GetPlayTimerRemainingTime: TimeSpan (helper reads x at +0x20), 0 */
    { "pctl:IParentalControlService", 1459, TR_ZEROS, 0x18, NULL }, /* play-timer state: helper 0x8060138 reads 0x18 bytes; zero = off */
    { "ns:IContentManagementInterface", 47, TR_U64, 0x640000000ULL, NULL }, /* GetTotalSpaceSize(storage): 25 GiB */
    { "ns:IContentManagementInterface", 48, TR_U64, 0x600000000ULL, NULL }, /* GetFreeSpaceSize(storage): 24 GiB, fresh */
    /* CheckSdCardMountStatus: there is no outstanding SD mount error. */
    { "ns:IContentManagementInterface", 43, TR_EMPTY, 0, NULL },
    { "nifm:s", 5, TR_OBJECT, 0, "nifm:IGeneralService" }, /* CreateGeneralService(pid,u64): same out-object helper 0x800a0a0 as pctl:s 1 */
    { "nifm:IGeneralService", 4, TR_OBJECT, 0, "nifm:IRequest" }, /* CreateRequest(u32 preset): helper 0x8055668 reads out object id */
    { "nifm:IGeneralService", 17, TR_U8, 1, NULL },     /* IsWirelessCommunicationEnabled (u8 helper 0x8055c00): on */
    { "nifm:IGeneralService", 34, TR_EMPTY, 0, NULL },   /* Starter consumes only the result. */
    { "btm:sys", 0, TR_OBJECT, 0, "btm:IBtmSystemCore" }, /* GetCore: non-domain out-object helper 0x80e8a00 */
    { "btm:IBtmSystemCore", 6, TR_U8, 1, NULL }, /* GetRadioOnOff (u8 at +0x10): on */
    { "btm:IBtmSystemCore", 7, TR_EVENT_U8, 1, NULL }, /* AcquireRadioEvent: u8 success + copy handle (helper 0x814cf90) */
    { "btm:IBtmSystemCore", 8, TR_EVENT_U8, 1, NULL }, /* AcquireGamepadPairingEvent: same shape */
    { "friend:m", 0, TR_OBJECT, 0, "friend:IFriendService" }, /* CreateFriendService: domain out-object helper 0x800a900 */
    { "ovln:snd", 0, TR_OBJECT, 0, "ovln:ISender" }, /* OpenSender(name="overlay"): helper 0x809f960 reads out object */
    { "ovln:ISender", 0, TR_EMPTY, 0, NULL }, /* No separate overlay process in standalone HOME. */
    /* Unidentified; no input; reply = u8 at +0x10 then 0x50-byte struct (helper 0x82da940). Zero = none. */
    { "ns:IApplicationManagerInterface", 4023, TR_ZEROS, 0x58, NULL },
    { "ns:IApplicationManagerInterface", 4022, TR_EVENT, 0, NULL }, /* no input; helper 0x8005a60 extracts one copy handle */
    /* ListApplicationRecord(out buffer, s32 offset) -> s32 count (1 B buffer, helper 0x80eaa80): no apps installed */
    { "ns:IReadOnlyApplicationRecordInterface", 3, TR_U32, 0, NULL },
    { "ns:IDownloadTaskInterface", 707, TR_EMPTY, 0, NULL }, /* EnableAutoCommit (result-only helper 0x8006174) */
    { "news:m", 0, TR_OBJECT, 0, "news:INewsService" },
    { "news:c", 0, TR_OBJECT, 0, "news:INewsService" },
    { "news:p", 0, TR_OBJECT, 0, "news:INewsService" },
    { "news:p", 3, TR_OBJECT, 0, "news:IDeviceNewsDatabaseService" },
    { "news:IDeviceNewsDatabaseService", 1, TR_U32, 0, NULL }, /* Count: empty offline database. */
    { "news:a", 0, TR_OBJECT, 0, "news:INewsService" },
    { "news:v", 0, TR_OBJECT, 0, "news:INewsService" },
    { "news:INewsService", 30100, TR_U32, 0, NULL }, /* GetSubscriptionStatus: no channel subscriptions */
    { "news:INewsService", 30101, TR_U32, 0, NULL }, /* GetTopicList: empty offline news database */
    { "news:INewsService", 30200, TR_U8, 0, NULL },  /* IsSystemUpdateRequired */
    { "news:INewsService", 10100, TR_EMPTY, 0, NULL }, /* PostLocalNews */
    { "news:INewsService", 20100, TR_EMPTY, 0, NULL }, /* SetPassphrase: no news server */
    { "news:INewsService", 30110, TR_EMPTY, 0, NULL },
    { "news:INewsService", 30201, TR_U32, 0, NULL },   /* GetDefaultTopicList: empty */
    { "news:INewsService", 30300, TR_EMPTY, 0, NULL }, /* RequestImmediateReception */
    { "news:INewsService", 40100, TR_EMPTY, 0, NULL }, /* SetSubscriptionStatus */
    { "news:INewsService", 40101, TR_EMPTY, 0, NULL }, /* RequestAutoSubscription */
    { "news:INewsService", 40200, TR_EMPTY, 0, NULL }, /* ClearStorage */
    { "news:INewsService", 40201, TR_EMPTY, 0, NULL }, /* ClearSubscriptionStatusAll */
    { "nsd:a", 13, TR_EMPTY, 0, NULL },              /* DeleteSettings: no imported NSD settings */
    { "nsd:a", 14, TR_EMPTY, 0, NULL },              /* Settings import/delete: nothing to import */
    { "nsd:a", 15, TR_EMPTY, 0, NULL },
    { "nsd:a", 16, TR_EMPTY, 0, NULL },
    { "notif:s", 1510, TR_ZEROS, 16, NULL }, /* unidentified: u8 in, 16-byte struct out (helper 0x80ed180); zero */
    { "bcat:m", 0, TR_OBJECT, 0, "bcat:IBcatService" },
    { "bcat:IBcatService", 30300, TR_EMPTY, 0, NULL }, /* Register offline system delivery tasks. */
    { "friend:IFriendService", 20701, TR_ZEROS, 16, NULL }, /* No local play history. */
    { "friend:IFriendService", 20100, TR_U32, 0, NULL }, /* GetFriendCount */
    { "friend:IFriendService", 20101, TR_U32, 0, NULL }, /* GetNewlyFriendCount */
    { "friend:IFriendService", 20200, TR_ZEROS, 8, NULL }, /* GetReceivedFriendRequestCount */
    { "friend:IFriendService", 22010, TR_U32, 0, NULL }, /* No invitation notifications. */
    { "acc:IManagerForSystemService", 0, TR_U8, 0, NULL }, /* Offline user has no linked account. */
    { "erpt:c", 0, TR_EMPTY, 0, NULL }, /* SubmitContext is handled locally. */
    { "prepo:m", 20102, TR_EMPTY, 0, NULL }, /* play report save: domain result-only helper 0x80e4730 */
    { "prepo:m", 20103, TR_EMPTY, 0, NULL }, /* SaveSystemReportWithUser, handled locally. */
    { "prepo:s", 20102, TR_EMPTY, 0, NULL }, /* SaveSystemReport, acknowledged locally. */
    { "ns:IDownloadTaskInterface", 708, TR_EMPTY, 0, NULL }, /* DisableAutoCommit */
    { "nifm:IGeneralService", 18, TR_FAIL, 0xf601, NULL }, /* GetInternetConnectionStatus: not connected; caller 0x82c02b0 skips on error */
    { "nifm:IRequest", 2, TR_EVENT2, 0, NULL }, /* GetSystemEventReadableHandles: helper 0x82bdf00 reads 2 copy handles */
    { "nifm:IRequest", 3, TR_EMPTY, 0, NULL },  /* Cancel */
    { "nifm:IRequest", 4, TR_EMPTY, 0, NULL },  /* Submit */
    /* IRequest setters: input only, empty reply. */
    { "nifm:IRequest", 6, TR_EMPTY, 0, NULL },  { "nifm:IRequest", 8, TR_EMPTY, 0, NULL },
    { "nifm:IRequest", 10, TR_EMPTY, 0, NULL }, { "nifm:IRequest", 11, TR_EMPTY, 0, NULL },
    { "nifm:IRequest", 12, TR_EMPTY, 0, NULL }, { "nifm:IRequest", 13, TR_EMPTY, 0, NULL },
    { "nifm:IRequest", 14, TR_EMPTY, 0, NULL }, { "nifm:IRequest", 16, TR_EMPTY, 0, NULL },
    { "nifm:IRequest", 17, TR_EMPTY, 0, NULL }, { "nifm:IRequest", 23, TR_EMPTY, 0, NULL },
    { "pctl:IParentalControlService", 1457, TR_EVENT, 0, NULL }, /* GetPlayTimerEventToRequestSuspension */
    { "pctl:IParentalControlService", 1458, TR_U8, 0, NULL },    /* IsPlayTimerAlarmDisabled: false */
    { "pctl:IParentalControlService", 1473, TR_EVENT, 0, NULL }, /* GetUnlinkedEvent */
    /* qlaunch calls 935 through result-only helper 0x8006174 (no output). Failing it
       sent qlaunch down an error path that jumped to PC=0. */
    { "ns:IApplicationManagerInterface", 935, TR_EMPTY, 0, NULL },
    { "ns:IApplicationManagerInterface", 4053, TR_EMPTY, 0, NULL },
    { "ns:IApplicationManagerInterface", 70, TR_EMPTY, 0, NULL }, /* ResumeAll: no installs pending. */
    /* mii:e GetDatabaseService(u32) -> IDatabaseService (out-object helper 0x8055668).
       A fresh console has an empty Mii database. */
    { "mii:e", 0, TR_OBJECT, 0, "mii:IDatabaseService" },
    { "mii:IDatabaseService", 0, TR_U8, 0, NULL },    /* IsUpdated: no */
    { "mii:IDatabaseService", 1, TR_U8, 0, NULL },    /* IsFullDatabase: no */
    { "mii:IDatabaseService", 2, TR_U32, 0, NULL },   /* GetCount: 0 */
    { "mii:IDatabaseService", 3, TR_U32, 0, NULL },   /* Get: 0 entries written */
    { "mii:IDatabaseService", 4, TR_U32, 0, NULL },   /* Get1: 0 entries written */
    { "mii:IDatabaseService", 9, TR_U32, 0, NULL }, /* Get3: empty user Mii database. */
    { "mii:IDatabaseService", 22, TR_EMPTY, 0, NULL }, /* SetInterfaceVersion */
};

#define TRACE_SESSIONS 32
#define TRACE_OBJECTS 16
static struct {
    u32 handle; bool used, domain; const char *iface; int share1; /* 1 + index of session whose domain this clone shares */
    u32 next_object; struct { u32 id; const char *iface; } objects[TRACE_OBJECTS]; u32 object_count;
} trace_sessions[TRACE_SESSIONS];
static struct { const char *iface; u32 command, reader, writer; } trace_events[16];
static u32 trace_event_count;

static const TraceReply *trace_lookup(const char *iface, u32 command) {
    for (size_t i = 0; i < sizeof(trace_replies)/sizeof(trace_replies[0]); ++i)
        if (!strcmp(trace_replies[i].iface, iface) && trace_replies[i].command == command) return &trace_replies[i];
    return NULL;
}

static int trace_new_session(const char *iface) {
    for (int i = 0; i < TRACE_SESSIONS; ++i) if (!trace_sessions[i].used) {
        memset(&trace_sessions[i], 0, sizeof(trace_sessions[i]));
        trace_sessions[i].used = true; trace_sessions[i].iface = iface;
        trace_sessions[i].handle = 0xffff1100u + (u32)i;
        return i;
    }
    return -1;
}

static void trace_finish(Arm64Cpu *cpu, LoaderProbe *probe) {
    probe->ipc_return_pc = 0; cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++;
}

/* Storage and its accessors hold independent domain references to the same bytes. */
typedef struct {
    size_t size, references;
    u8 bytes[];
} AppletStorageData;

typedef struct AppletStorageObject {
    u32 id;
    bool accessor;
    AppletStorageData *data;
    struct AppletStorageObject *next;
} AppletStorageObject;

static u32 applet_next_object(LoaderProbe *probe) {
    if (probe->next_storage_object < 0x1000) probe->next_storage_object = 0x1000;
    return probe->next_storage_object++;
}

static u32 applet_storage_object(LoaderProbe *probe, AppletStorageData *data, bool accessor) {
    AppletStorageObject *obj = malloc(sizeof(*obj));
    if (!obj) return 0;
    *obj = (AppletStorageObject){applet_next_object(probe), accessor, data, probe->applet_storages};
    probe->applet_storages = obj;
    data->references++;
    return obj->id;
}

static void applet_storage_release(AppletStorageObject **link) {
    AppletStorageObject *obj = *link;
    *link = obj->next;
    if (--obj->data->references == 0) free(obj->data);
    free(obj);
}

static bool applet_queue_input(LoaderProbe *probe, Arm64Cpu *cpu, u32 sfci,
                               AppletStorageObject **head, AppletStorageObject **tail) {
    u32 header = tls32(cpu,sfci-16);
    u32 offset = sfci + (header >> 16);
    if (((header >> 8) & 0xff) != 1 || offset > 252) return false;
    u32 id = tls32(cpu,offset);
    AppletStorageObject *source = probe->applet_storages;
    while (source && source->id != id) source = source->next;
    if (!source || source->accessor) return false;
    AppletStorageObject *msg = malloc(sizeof(*msg));
    if (!msg) return false;
    *msg = (AppletStorageObject){.data = source->data};
    msg->data->references++;
    if (*tail) (*tail)->next = msg;
    else *head = msg;
    *tail = msg;
    return true;
}

static bool applet_storage_step(LoaderProbe *probe, Arm64Cpu *cpu, u32 object,
                                u32 cmd, u32 sfci, u32 token, bool close) {
    bool create = !close && object == 0x10b && cmd == 10;
    bool push = !close && object == 0x100 && cmd == 20;
    bool pop = !close && object == 0x114 && cmd == 20;
    AppletStorageObject **link = &probe->applet_storages;
    while (*link && (*link)->id != object) link = &(*link)->next;
    if (!create && !push && !pop && !*link) return false;

    u8 ipc[256] = {0};
    u32 child = 0, words = 0, result = 0;
    u64 arg = sfci ? ((u64)tls32(cpu,sfci+20) << 32) | tls32(cpu,sfci+16) : 0;
    if (close) {
        applet_storage_release(link);
    } else if (push) {
        if (!applet_queue_input(probe,cpu,sfci,&probe->channel_head,&probe->channel_tail)) result = 0xf601;
        else {
            AppletStorageData *message=probe->channel_tail->data;
            if (probe->program.title_id==STARTER_TITLE_ID && setup_state_end_message(message->bytes,message->size))
                probe->setup_end_requested=true;
            if (probe->event_writer && !probe->event_pending) {
                ipc_event_svc(probe,cpu,0x11,token,true,NULL,&probe->event_writer);
                return true;
            }
        }
    } else if (pop) {
        AppletStorageObject *msg = probe->channel_head;
        if (!msg) result = 0x680; /* NoDataInChannel */
        else {
            child = applet_storage_object(probe,msg->data,false);
            if (!child) result = 0xf601;
            else {
                applet_storage_release(&probe->channel_head);
                if (!probe->channel_head) {
                    probe->channel_tail = NULL;
                    if (probe->event_writer && !probe->event_pending) {
                        probe->cleared_channel_child = child;
                        ipc_event_svc(probe,cpu,0x12,token,true,NULL,&probe->event_writer);
                        return true;
                    }
                }
            }
        }
    } else if (create) {
        /* The Switch application-memory pool is finite. Reject oversized allocations. */
        AppletStorageData *data = arg <= 64*1024*1024 ? calloc(1, sizeof(*data) + arg) : NULL;
        if (data) {
            data->size = arg;
            child = applet_storage_object(probe, data, false);
            if (!child) free(data);
        }
        if (!child) result = 0xf601;
    } else {
        AppletStorageObject *obj = *link;
        AppletStorageData *data = obj->data;
        if (!obj->accessor && cmd == 0) {
            child = applet_storage_object(probe, data, true);
            if (!child) result = 0xf601;
        } else if (obj->accessor && cmd == 0) {
            words = 2;
            put64(ipc+48, data->size);
        } else if (obj->accessor && (cmd == 10 || cmd == 11)) {
            NvStaticBuffer buffer = {0};
            bool read = cmd == 11;
            bool valid = read ? ipc_first_output(cpu,&buffer) : ipc_first_input(cpu,&buffer);
            if (!valid || arg > data->size || buffer.size > data->size - arg ||
                !guest_copy(cpu,buffer.address,data->bytes+(size_t)arg,buffer.size,read))
                result = 0xf601;
        } else result = 0xf601;
    }
    put32(ipc+4,12 + words + (child != 0));
    put32(ipc+16,child != 0);
    put32(ipc+32,0x4f434653);
    put32(ipc+40,result);
    put32(ipc+44,token);
    if (child) put32(ipc+48,child);
    if (!write_tls(cpu,ipc)) return false;
    trace_finish(cpu,probe);
    return true;
}

typedef struct SetupInvocation {
    u32 object, applet_id, reader, writer, reader170, writer170, result;
    bool finished;
    AppletStorageObject *inputs, *last_input;
    AppletStorageData *output;
    struct SetupInvocation *next;
} SetupInvocation;

static void setup_invocation_release(SetupInvocation **link) {
    SetupInvocation *app = *link;
    *link = app->next;
    while (app->inputs) applet_storage_release(&app->inputs);
    if (app->output && --app->output->references == 0) free(app->output);
    free(app);
}

static bool run_setup_applet(LoaderProbe *probe, SetupInvocation *app) {
    AppletStorageObject *common = app->inputs;
    AppletStorageObject *argument = common ? common->next : NULL;
    if (!argument || common->data->size != 0x20) return false;
    AppletStorageData *in = argument->data;
    size_t size = app->applet_id == 0x10 ? 0x18 : app->applet_id == 0xe ? 2 : 4;
    AppletStorageData *output = calloc(1,sizeof(*output) + size);
    if (!output) return false;
    bool valid = false;
    if (app->applet_id == 0xe) {
        const u64 eula_title = 0x010000000000080cULL;
        u32 id = data_storage_object(probe,eula_title);
        for (u32 i = 0; id && i < probe->data_storage_count; ++i) {
            if (probe->data_storage[i].object_id == id) {
                valid = setup_eula_show(probe->data_storage[i].fp,probe->data_storage[i].size,
                                        probe->language_code,in->bytes,in->size);
                break;
            }
        }
    }
    if (app->applet_id == 0xf)
        valid = setup_netconnect(in->bytes,in->size,output->bytes);
    if (app->applet_id == 0x10 && in->size == 0xa0 && get32(in->bytes) == 5) {
        if (!setup_profile_create(&probe->setup_profiles,output->bytes+8))
            put32(output->bytes,0x27c); /* User canceled. */
        valid = true;
    }
    if (!valid) {
        free(output);
        return false;
    }
    output->references = 1;
    output->size = size;
    app->output = output;
    return true;
}

static bool library_applet_step(LoaderProbe *probe, Arm64Cpu *cpu, u32 object,
                                u32 cmd, u32 sfci, u32 token, bool close) {
    bool create = !close && object == 0x10b && (cmd == 0 || cmd == 3);
    SetupInvocation **link = &probe->library_applets;
    while (*link && (*link)->object != object) link = &(*link)->next;
    if (!create && !*link) return false;

    u32 result = 0, child = 0, reader = 0;
    SetupInvocation *app = *link;
    if (create) {
        u32 id = tls32(cpu,sfci+16);
        printf("[Applet] Requested library applet 0x%x\n",id);
        if ((id != 0xe && id != 0xf && id != 0x10) || !(app = calloc(1,sizeof(*app)))) result = 0xf601;
        else {
            app->object = child = applet_next_object(probe);
            app->applet_id = id;
            app->next = probe->library_applets;
            probe->library_applets = app;
        }
    } else if (close) {
        /* Readers were returned to the client. Release our kernel writer handles. */
        if (app->writer) probe->close_applet_writers[probe->close_applet_writer_count++] = app->writer;
        if (app->writer170) probe->close_applet_writers[probe->close_applet_writer_count++] = app->writer170;
        setup_invocation_release(link);
        if (probe->close_applet_writer_count) {
            u32 *writer = &probe->close_applet_writers[--probe->close_applet_writer_count];
            ipc_event_svc(probe,cpu,0x16,token,true,NULL,writer);
            return true;
        }
    } else if (cmd == 0 || cmd == 170) {
        /* Starter requests a second readable event on firmware 22+. */
        u32 *read_handle = cmd == 0 ? &app->reader : &app->reader170;
        u32 *write_handle = cmd == 0 ? &app->writer : &app->writer170;
        if (!*read_handle && !probe->event_pending) {
            probe->signal_new_applet_event = cmd == 0 && app->finished;
            ipc_event_svc(probe,cpu,0x45,token,true,read_handle,write_handle);
            return true;
        }
        reader = *read_handle;
        if (!reader) result = 0xf601;
    } else if (cmd == 100 && !app->finished) { /* PushInData */
        if (!applet_queue_input(probe,cpu,sfci,&app->inputs,&app->last_input)) result = 0xf601;
    } else if (cmd == 10 && !app->finished) { /* Start */
        app->result = run_setup_applet(probe,app) ? 0 : 0xf601;
        app->finished = true;
        if (app->writer && !probe->event_pending) {
            ipc_event_svc(probe,cpu,0x11,token,true,NULL,&app->writer);
            return true;
        }
    } else if (cmd == 30 && app->finished) { /* GetResult */
        result = app->result;
    } else if (cmd == 101) { /* PopOutData */
        if (!app->output) result = 0x680;
        else {
            child = applet_storage_object(probe,app->output,false);
            if (child) { app->output->references--; app->output = NULL; }
            else result = 0xf601;
        }
    } else if (cmd != 1 && cmd != 50 && cmd != 60 && cmd != 80 && cmd != 90) {
        printf("[Applet] Unsupported accessor command %u on applet 0x%x\n",cmd,app->applet_id);
        result = 0xf601;
    }

    if (app && !create && !close) printf("[Applet] accessor applet 0x%x cmd %u -> 0x%x\n",
                                         app->applet_id, cmd, result);
    u8 ipc[256] = {0};
    put32(ipc+4,reader ? 0x8000000cu : 12 + (child != 0 || cmd == 1));
    if (cmd == 1 && app && !close) ipc[48] = app->finished;
    if (reader) { put32(ipc+8,2); put32(ipc+12,reader); }
    put32(ipc+16,child != 0);
    put32(ipc+32,0x4f434653);
    put32(ipc+40,result);
    put32(ipc+44,token);
    if (child) put32(ipc+48,child);
    if (!write_tls(cpu,ipc)) return false;
    trace_finish(cpu,probe);
    return true;
}

/* Returns true if the SVC at cpu->pc was consumed. */
/* True if the launched program's NPDM service-access list grants client access to `name`.
   SAC entries: control byte (bits 0-2 = length-1, bit 7 = server), then the name; '*' is a wildcard suffix. */
static bool program_allows(const LoaderProbe *probe, const char *name) {
    const u8 *sac = probe->program.service_access;
    size_t size = probe->program.service_access_size, i = 0, len = strlen(name);
    if (!sac || !size) return true; /* no list parsed: do not block */
    while (i < size) {
        u8 ctrl = sac[i++];
        size_t n = (ctrl & 7) + 1;
        if (i + n > size) break;
        bool server = ctrl & 0x80;
        if (!server) {
            if (n == len && !memcmp(sac + i, name, n)) return true;
            if (sac[i + n - 1] == '*' && len >= n - 1 && !memcmp(sac + i, name, n - 1)) return true;
        }
        i += n;
    }
    return false;
}

static void trace_print_stack(Arm64Cpu *cpu) {
    printf("[TRACE]   stack: lr=0x%llx", (unsigned long long)cpu->x[30]);
    u64 fp = cpu->x[29];
    for (int depth = 0; depth < 8 && fp && !(fp & 7); ++depth) {
        u64 next = mem_read64(&g_bus, mmu_translate(cpu, fp));
        printf(" 0x%llx", (unsigned long long)mem_read64(&g_bus, mmu_translate(cpu, fp + 8)));
        if (next <= fp) break;
        fp = next;
    }
    printf("\n");
}

/* The profile object must keep referring to the UID passed to GetProfile even
   if additional users are registered while that object is open. */
static const char *const profile_ifaces[SETUP_MAX_PROFILES] = {
    "acc:IProfile/0", "acc:IProfile/1", "acc:IProfile/2", "acc:IProfile/3",
    "acc:IProfile/4", "acc:IProfile/5", "acc:IProfile/6", "acc:IProfile/7"
};

static const char *const profile_editor_ifaces[SETUP_MAX_PROFILES] = {
    "acc:IProfileEditor/0", "acc:IProfileEditor/1", "acc:IProfileEditor/2", "acc:IProfileEditor/3",
    "acc:IProfileEditor/4", "acc:IProfileEditor/5", "acc:IProfileEditor/6", "acc:IProfileEditor/7"
};

static bool trace_account_step(LoaderProbe *probe, Arm64Cpu *cpu, const char *iface,
                               int owner, bool domain, u32 sfci, u32 cmd, u32 token) {
    SetupProfiles *profiles = &probe->setup_profiles;
    SetupProfile *profile = NULL;
    unsigned profile_index = 0;
    bool editor = false;
    for (unsigned i = 0; i < profiles->count; i++) {
        if (iface != profile_ifaces[i] && iface != profile_editor_ifaces[i]) continue;
        profile = &profiles->entries[i];
        profile_index = i;
        editor = iface == profile_editor_ifaces[i];
        break;
    }
    if (!profile && strcmp(iface,"acc:su") && strcmp(iface,"acc:u1") && strcmp(iface,"acc:u0"))
        return false;

    u8 reply[256] = {0};
    u8 *payload = reply + (domain ? 48 : 32);
    u32 result = 0, words = 0, child = 0;
    NvStaticBuffer output = {0};
    if (profile) {
        if (cmd == 0 || cmd == 1) { /* IProfile::Get / GetBase */
            words = 14;
            memcpy(payload, profile->uid, 16);
            put64(payload+16, profile->edited_at);
            memcpy(payload+24, profile->nickname, 32);
            if (cmd == 0) {
                u8 user_data[128] = {0};
                if (probe->profile_metadata_present[profile_index])
                    memcpy(user_data,probe->profile_metadata[profile_index],sizeof(user_data));
                else put32(user_data+4,profile->avatar + 1);
                if (!ipc_first_output(cpu,&output) || output.size < sizeof(user_data) ||
                    !guest_copy(cpu,output.address,user_data,sizeof(user_data),true)) result = 0xf601;
            }
        } else if (cmd == 10 || cmd == 11 || cmd == 20 || cmd == 21) { /* Profile image access */
            words = 1;
            put32(payload,(u32)profile->jpeg_size);
            if ((cmd == 11 || cmd == 21) && (!ipc_first_output(cpu,&output) || output.size < profile->jpeg_size ||
                !guest_copy(cpu,output.address,profile->jpeg,profile->jpeg_size,true))) result = 0xf601;
        } else if (cmd == 30) { /* GetImageId */
            u64 image_hash = 14695981039346656037ULL;
            for (size_t i = 0; i < profile->jpeg_size; ++i)
                image_hash = (image_hash ^ profile->jpeg[i]) * 1099511628211ULL;
            words = 4;
            put64(payload,get64(profile->uid));
            put64(payload+8,get64(profile->uid+8) ^ image_hash);
        } else if (editor && cmd == 100) { /* IProfileEditor::Store */
            u8 base[0x38], metadata[0x80];
            NvStaticBuffer input;
            if (!guest_copy(cpu,cpu->tpidrro_el0+sfci+16,base,sizeof(base),false) ||
                memcmp(base,profile->uid,16) || !memchr(base+24,0,32) ||
                !ipc_first_input(cpu,&input) || input.size < sizeof(metadata) ||
                !guest_copy(cpu,input.address,metadata,sizeof(metadata),false)) result = 0xf601;
            else {
                profile->edited_at = get64(base+16);
                memcpy(profile->nickname,base+24,32);
                memcpy(probe->profile_metadata[profile_index],metadata,sizeof(metadata));
                probe->profile_metadata_present[profile_index] = true;
            }
        } else return false;
    } else if (cmd == 0 || cmd == 50) { /* GetUserCount / IsUserRegistrationRequestPermitted */
        words = 1;
        put32(payload,cmd == 0 ? profiles->count : profiles->count < SETUP_MAX_PROFILES);
    } else if (cmd == 1 || cmd == 5 || cmd == 401 || ((cmd == 102 || cmd == 205) && !strcmp(iface,"acc:su"))) {
        /* GetUserExistence / GetProfile / GetProfileEditor. Both profile
           interfaces share the same base read operations. */
        u8 uid[16];
        for (unsigned i=0; i<4; i++) put32(uid+4*i,tls32(cpu,sfci+16+4*i));
        int index = setup_profile_find(profiles,uid);
        if (cmd == 1) {
            words = 1;
            payload[0] = index >= 0;
        } else if (index < 0) result = 0xc87c; /* Account::UserNotFound */
        else if (cmd == 401) words = 1; /* No profile PIN is configured. */
        else {
            const char *child_iface = cmd == 102 ? "acc:IManagerForSystemService" :
                                      cmd == 205 ? profile_editor_ifaces[index] : profile_ifaces[index];
            if (domain) {
                if (trace_sessions[owner].object_count >= TRACE_OBJECTS) result = 0xf601;
                else {
                    u32 slot = trace_sessions[owner].object_count++;
                    child = trace_sessions[owner].next_object++;
                    trace_sessions[owner].objects[slot].id = child;
                    trace_sessions[owner].objects[slot].iface = child_iface;
                }
            } else {
                int session = trace_new_session(child_iface);
                if (session < 0) result = 0xf601;
                else child = trace_sessions[session].handle;
            }
        }
    } else if (cmd == 2 || cmd == 3) { /* ListAllUsers / ListOpenUsers */
        u8 uids[SETUP_MAX_PROFILES*16] = {0};
        if (cmd == 2) {
            for (unsigned i=0; i<profiles->count; i++) memcpy(uids+16*i,profiles->entries[i].uid,16);
        }
        if (!ipc_first_output(cpu,&output)) result = 0xf601;
        else {
            size_t bytes = output.size < sizeof(uids) ? output.size : sizeof(uids);
            if (!guest_copy(cpu,output.address,uids,bytes,true)) result = 0xf601;
        }
    } else if (cmd == 4 || cmd == 51 || cmd == 52) { /* GetLastOpenedUser / TrySelectUserWithoutInteraction */
        words = 4;
        if (cmd != 4 && profiles->count == 1 && !(tls32(cpu,sfci+16) & 0xff))
            memcpy(payload, profiles->entries[0].uid, 16);
    } else return false;

    u32 header = domain ? 32 : 16;
    put32(reply+4, (domain ? 12 : 8) + words + (domain && child ? 1 : 0));
    if (child && domain) {
        put32(reply+16,1);
        put32(payload,child);
    } else if (child) {
        put32(reply+4,0x80000008);
        put32(reply+8,0x20);
        put32(reply+12,child);
    }
    put32(reply+header,0x4f434653);
    put32(reply+header+8,result);
    put32(reply+header+12,token);
    printf("[Account] %s command %u result 0x%x\n",iface,cmd,result);
    if (!write_tls(cpu,reply)) return false;
    trace_finish(cpu,probe);
    return true;
}

static bool trace_service_step(LoaderProbe *probe, Arm64Cpu *cpu, u32 svc) {
    u32 handle = (u32)cpu->x[0];
    u8 ipc[256] = {0};
    if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu, 0) == 0x11) {
        char name[9] = {0};
        u32 lo = tls32(cpu, 8), hi = tls32(cpu, 12);
        memcpy(name, &lo, 4); memcpy(name + 4, &hi, 4);
        for (size_t i = 0; i < sizeof(trace_services)/sizeof(trace_services[0]); ++i) {
            if (strcmp(name, trace_services[i])) continue;
            /* Every news:* port serves the same IServiceCreator; the SDK picks one
               by build flavour and does not recover from a refusal. */
            const char *iface = trace_services[i];
            /* SDK telemetry selects a client endpoint by build flavour. Both
               ports use the same local report sink in this emulator. */
            if (!strcmp(name,"prepo:u")) {
                if (program_allows(probe,"prepo:m")) iface = "prepo:m";
                else if (program_allows(probe,"prepo:s")) iface = "prepo:s";
            }
            if (strncmp(name, "news:", 5) && !program_allows(probe, iface)) {
                /* A service emulated here has no guest registration. Return SM's
                   normal access error immediately so SDK privilege probes can
                   continue to a service the NPDM actually grants. */
                put32(ipc,0x11); put32(ipc+4,1); put32(ipc+8,0x1015);
                if (!write_tls(cpu,ipc)) return false;
                printf("[TRACE] sm denied %s (not in client service grants)\n",name);
                trace_finish(cpu,probe);
                return true;
            }
            int s = trace_new_session(iface);
            if (s < 0) return false;
            put32(ipc, 0x11); put32(ipc+4, 0x80000001u); put32(ipc+8, 0x20); put32(ipc+12, trace_sessions[s].handle);
            if (!write_tls(cpu, ipc)) return false;
            printf("[TRACE] Opened %s -> handle 0x%x\n", name, trace_sessions[s].handle);
            trace_finish(cpu, probe);
            return true;
        }
        return false;
    }
    int s = -1;
    for (int i = 0; i < TRACE_SESSIONS; ++i)
        if (trace_sessions[i].used && trace_sessions[i].handle == handle) { s = i; break; }
    if (s < 0) return false;
    int d = trace_sessions[s].share1 ? trace_sessions[s].share1 - 1 : s; /* owner of domain state */
    if (svc == 0x16) { /* CloseHandle on a fake session */
        printf("[TRACE] CloseHandle %s (0x%x)\n", trace_sessions[s].iface, handle);
        bool shared = false;
        for (int i = 0; i < TRACE_SESSIONS; ++i)
            if (i != s && trace_sessions[i].used && trace_sessions[i].share1 == s + 1) shared = true;
        if (shared) trace_sessions[s].handle = 0;  /* clones still use this domain state */
        else trace_sessions[s].used = false;
        trace_finish(cpu, probe); return true;
    }
    if (svc != 0x21) return false;

    u32 type = tls32(cpu, 0) & 0xffff, sfci = 0, command = UINT32_MAX, token = 0;
    for (u32 off = 8; off <= 224; off += 4) if (tls32(cpu, off) == 0x49434653u) {
        sfci = off; command = tls32(cpu, off+8); token = tls32(cpu, off+12); break;
    }
    bool control = type == 5 || type == 7;
    if (type == 2) { /* session close */
        /* The client follows this with svcCloseHandle; keep the handle valid until then. */
        printf("[TRACE] Close session %s\n", trace_sessions[s].iface);
        put32(ipc+4, 8); put32(ipc+16, 0x4f434653); put32(ipc+28, token);
        if (!write_tls(cpu, ipc)) return false;
        trace_finish(cpu, probe); return true;
    }
    if (control && (command == 2 || command == 4)) {
        /* CloneCurrentObject(Ex): new session onto the same object; a clone of a domain
           session shares that domain's object table, as in the real IPC server. */
        int c = trace_new_session(trace_sessions[s].iface);
        u32 result = c < 0 ? 0xf601 : 0;
        if (c >= 0) trace_sessions[c].share1 = d + 1;
        printf("[TRACE] %s control command %u (clone -> 0x%x)\n", trace_sessions[s].iface, command,
               c >= 0 ? trace_sessions[c].handle : 0);
        put32(ipc+4, c >= 0 ? 0x80000008u : 8);
        if (c >= 0) { put32(ipc+8, 0x20); put32(ipc+12, trace_sessions[c].handle); }
        put32(ipc+16, 0x4f434653); put32(ipc+24, result); put32(ipc+28, token);
        if (!write_tls(cpu, ipc)) return false;
        trace_finish(cpu, probe); return true;
    }
    if (control) {
        bool convert = command == 0, query = command == 3;
        printf("[TRACE] %s control command %u%s\n", trace_sessions[s].iface, command,
               convert || query ? "" : " UNSUPPORTED");
        put32(ipc+4, convert || query ? 9 : 8); put32(ipc+16, 0x4f434653);
        put32(ipc+24, convert || query ? 0 : 0xf601); put32(ipc+28, token);
        if (query) put32(ipc+32, 0x1000);
        if (convert) {
            trace_sessions[d].domain = true; trace_sessions[d].next_object = 2;
            trace_sessions[d].objects[0].id = 1; trace_sessions[d].objects[0].iface = trace_sessions[s].iface;
            trace_sessions[d].object_count = 1;
            put32(ipc+32, 1);
        }
        if (!write_tls(cpu, ipc)) return false;
        trace_finish(cpu, probe); return true;
    }

    bool domain = trace_sessions[d].domain;
    const char *iface = trace_sessions[s].iface;
    u32 object = 0;
    if (domain) {
        /* Domain header precedes SFCI; a Close message (type 2) has no SFCI. */
        u32 dh = sfci >= 16 ? sfci - 16 : 0;
        if (!sfci) {
            u32 h0 = tls32(cpu, 0), h1 = tls32(cpu, 4), raw = 8;
            if (h1 & 0x80000000u) { u32 spec = tls32(cpu, raw); raw += 4 + (spec & 1 ? 8 : 0) + 4 * (((spec >> 1) & 15) + ((spec >> 5) & 15)); }
            raw += 8 * ((h0 >> 16) & 15) + 12 * (((h0 >> 20) & 15) + ((h0 >> 24) & 15) + ((h0 >> 28) & 15));
            dh = (raw + 15) & ~15u;
        }
        object = tls32(cpu, dh + 4);
        iface = NULL;
        for (u32 i = 0; i < trace_sessions[d].object_count; ++i)
            if (trace_sessions[d].objects[i].id == object) iface = trace_sessions[d].objects[i].iface;
        if ((tls32(cpu, dh) & 0xff) == 2) {
            printf("[TRACE] %s domain close object %u (%s)\n", trace_sessions[s].iface, object, iface ? iface : "?");
            for (u32 i = 0; i < trace_sessions[d].object_count; i++) {
                if (trace_sessions[d].objects[i].id == object) {
                    trace_sessions[d].objects[i] = trace_sessions[d].objects[--trace_sessions[d].object_count];
                    break;
                }
            }
            put32(ipc+4, 12); put32(ipc+32, 0x4f434653); put32(ipc+44, token);
            if (!write_tls(cpu, ipc)) return false;
            trace_finish(cpu, probe); return true;
        }
        if (!iface) iface = "?";
    }

    if (trace_account_step(probe,cpu,iface,d,domain,sfci,command,token)) return true;

    const TraceReply *r = trace_lookup(iface, command);
    /* Auto-classify by qlaunch's generic CMIF helper. Each helper below was disassembled and
       verified on at least one command; its reply shape is the same for every command using it. */
    static TraceReply auto_reply;
    static char auto_names[64][64]; static u32 auto_name_count;
    if (!r && cpu->x[29] && !(cpu->x[29] & 7)) {
        static const struct { u64 ret; u8 kind; const char *seen; } helpers[] = {
            { 0x800a9a0, TR_OBJECT, "olsc 0/9, friend:m 0" },
            { 0x800a140, TR_OBJECT, "pctl:s 1, nifm:s 5" },
            { 0x80e8a70, TR_OBJECT, "audctl 5000, btm:sys 0" },
            { 0x8055c88, TR_U8,     "pctl 1006, nifm 17" },
            { 0x80063ec, TR_U8,     "btm 6" },
            { 0x800cb68, TR_U64,    "pctl 1454" },
            { 0x800d028, TR_U32,    "pctl 1032" },
            { 0x800c094, TR_U32,    "notif:s 520" },
            { 0x8003048, TR_U64,    "ns 47" },
            { 0x800ac58, TR_EVENT,  "pctl 1432" },
            { 0x8005ac8, TR_EVENT,  "ns 4022" },
        };
        u64 helper_ret = mem_read64(&g_bus, mmu_translate(cpu, cpu->x[29] + 8));
        for (size_t i = 0; i < sizeof(helpers)/sizeof(helpers[0]); ++i) if (helpers[i].ret == helper_ret) {
            auto_reply.iface = iface; auto_reply.command = command; auto_reply.kind = helpers[i].kind;
            auto_reply.value = 0; auto_reply.child = NULL;
            if (helpers[i].kind == TR_OBJECT && auto_name_count < 64) {
                snprintf(auto_names[auto_name_count], 64, "%s#%u", iface, command);
                auto_reply.child = auto_names[auto_name_count++];
            } else if (helpers[i].kind == TR_OBJECT) break;
            /* Events must persist per (iface, command); key them on a stable string. */
            if (helpers[i].kind == TR_EVENT) {
                bool found = false;
                for (u32 e = 0; e < trace_event_count && !found; ++e)
                    if (!strcmp(trace_events[e].iface, iface) && trace_events[e].command == command) {
                        auto_reply.iface = trace_events[e].iface; found = true;
                    }
                if (!found) {
                    if (auto_name_count >= 64) break;
                    snprintf(auto_names[auto_name_count], 64, "%s", iface);
                    auto_reply.iface = auto_names[auto_name_count++];
                }
            }
            printf("[TRACE] %s command %u AUTO via helper 0x%llx (%s): kind %u%s%s\n", iface, command,
                   (unsigned long long)helper_ret, helpers[i].seen, helpers[i].kind,
                   auto_reply.child ? " -> " : "", auto_reply.child ? auto_reply.child : "");
            r = &auto_reply;
            break;
        }
    }
    if (!r) {
        printf("[TRACE] %s%s%.0u command %u UNSUPPORTED (args %08x %08x %08x %08x)\n", iface,
               domain ? " object " : "", domain ? object : 0, command,
               sfci ? tls32(cpu, sfci+16) : 0, sfci ? tls32(cpu, sfci+20) : 0,
               sfci ? tls32(cpu, sfci+24) : 0, sfci ? tls32(cpu, sfci+28) : 0);
        /* Guest call stack: LR of the SVC wrapper, then the frame-pointer chain. */
        printf("[TRACE]   stack: lr=0x%llx", (unsigned long long)cpu->x[30]);
        u64 fp = cpu->x[29];
        for (int depth = 0; depth < 8 && fp && !(fp & 7); ++depth) {
            u64 next = mem_read64(&g_bus, mmu_translate(cpu, fp));
            u64 ret = mem_read64(&g_bus, mmu_translate(cpu, fp + 8));
            printf(" 0x%llx", (unsigned long long)ret);
            if (next <= fp) break;
            fp = next;
        }
        printf("\n");
    } else {
        printf("[TRACE] %s command %u\n", iface, command);
    }

    if (r && r->kind == TR_EVENT) {
        u32 e = 0;
        while (e < trace_event_count && !(trace_events[e].iface == r->iface && trace_events[e].command == command)) e++;
        if (e == trace_event_count && trace_event_count < 16) {
            trace_events[e].iface = r->iface; trace_events[e].command = command; trace_event_count++;
        }
        if (e < 16 && !trace_events[e].reader && !probe->event_pending) {
            ipc_event_svc(probe, cpu, 0x45, token, domain, &trace_events[e].reader, &trace_events[e].writer);
            return true;
        }
        if (e < 16 && trace_events[e].reader) {
            if (domain) {
                put32(ipc+4, 0x8000000cu); put32(ipc+8, 2); put32(ipc+12, trace_events[e].reader);
                put32(ipc+32, 0x4f434653); put32(ipc+44, token);
            } else {
                put32(ipc+4, 0x80000008u); put32(ipc+8, 2); put32(ipc+12, trace_events[e].reader);
                put32(ipc+16, 0x4f434653); put32(ipc+28, token);
            }
            if (!write_tls(cpu, ipc)) return false;
            trace_finish(cpu, probe); return true;
        }
        r = NULL;
    }

    if (r && r->kind == TR_EVENT2) {
        u32 ev[2] = { UINT32_MAX, UINT32_MAX };
        for (u32 k = 0; k < 2; ++k) {
            u32 key = command | (k ? 0x80000000u : 0);
            u32 e = 0;
            while (e < trace_event_count && !(trace_events[e].iface == r->iface && trace_events[e].command == key)) e++;
            if (e == trace_event_count && trace_event_count < 16) {
                trace_events[e].iface = r->iface; trace_events[e].command = key; trace_event_count++;
            }
            ev[k] = e;
        }
        if (ev[0] >= 16 || ev[1] >= 16) { r = NULL; }
        else {
            for (u32 k = 0; k < 2; ++k) if (!trace_events[ev[k]].reader) {
                if (probe->event_pending) return false;
                ipc_event_svc(probe, cpu, 0x45, token, domain, &trace_events[ev[k]].reader, &trace_events[ev[k]].writer);
                probe->event_retry = true; /* come back to create the next one / reply */
                return true;
            }
            /* Two copy handles: special header + 2 handles, raw data aligned to +32. */
            put32(ipc+4, 0x80000000u | (domain ? 12 : 8)); put32(ipc+8, 2 << 1);
            put32(ipc+12, trace_events[ev[0]].reader); put32(ipc+16, trace_events[ev[1]].reader);
            u32 sfco = domain ? 48 : 32;
            put32(ipc+sfco, 0x4f434653); put32(ipc+sfco+8, 0); put32(ipc+sfco+12, token);
            if (!write_tls(cpu, ipc)) return false;
            trace_finish(cpu, probe); return true;
        }
    }

    if (r && r->kind == TR_EVENT_U8) {
        u32 e = 0;
        while (e < trace_event_count && !(!strcmp(trace_events[e].iface, r->iface) && trace_events[e].command == command)) e++;
        if (e == trace_event_count && trace_event_count < 16) {
            trace_events[e].iface = r->iface; trace_events[e].command = command; trace_event_count++;
        }
        if (e < 16 && !trace_events[e].reader) {
            if (probe->event_pending) return false;
            ipc_event_svc(probe, cpu, 0x45, token, domain, &trace_events[e].reader, &trace_events[e].writer);
            probe->event_retry = true; /* re-run to reply with handle + value */
            return true;
        }
        if (e < 16) {
            /* One copy handle; raw data aligned to +16. */
            put32(ipc+4, 0x80000000u | (domain ? 13 : 9)); put32(ipc+8, 2); put32(ipc+12, trace_events[e].reader);
            u32 sfco = domain ? 32 : 16;
            put32(ipc+sfco, 0x4f434653); put32(ipc+sfco+8, 0); put32(ipc+sfco+12, token);
            ipc[sfco+16] = (u8)r->value;
            if (!write_tls(cpu, ipc)) return false;
            trace_finish(cpu, probe); return true;
        }
        r = NULL;
    }
    if (r && r->kind == TR_ZEROBUF) {
        NvStaticBuffer out = {0};
        if (ipc_first_output(cpu, &out) && out.size && out.size <= 0x10000) {
            static u8 zeros[0x10000];
            guest_copy(cpu, out.address, zeros, out.size, true);
            printf("[TRACE]   zeroed output buffer 0x%llx size 0x%llx\n", (unsigned long long)out.address, (unsigned long long)out.size);
        }
    }
    u32 result = !r ? 0xf601 : r->kind == TR_FAIL ? (u32)r->value : 0;
    if (r && r->kind == TR_FAIL) printf("[TRACE]   -> intentional failure 0x%x\n", result);
    u32 payload_words =!r ? 0 : r->kind == TR_U8 || r->kind == TR_U32 ? 1 : r->kind == TR_U64 ? 2 :
                        r->kind == TR_ZEROS ? (u32)((r->value + 3) / 4) : 0;
    bool child = r && r->kind == TR_OBJECT;
    if (domain) {
        u32 child_id = 0;
        if (child && trace_sessions[d].object_count < TRACE_OBJECTS) {
            child_id = trace_sessions[d].next_object++;
            trace_sessions[d].objects[trace_sessions[d].object_count].id = child_id;
            trace_sessions[d].objects[trace_sessions[d].object_count++].iface = r->child;
        } else if (child) { result = 0xf601; child = false; }
        /* domain out header (4 words) + SFCO (4 words) + payload + out object ids */
        put32(ipc+4, 12 + payload_words + (child ? 1 : 0));
        put32(ipc+16, child ? 1 : 0);
        put32(ipc+32, 0x4f434653); put32(ipc+40, result); put32(ipc+44, token);
        if (r && r->kind == TR_U8) ipc[48] = (u8)r->value;
        if (r && r->kind == TR_U32) put32(ipc+48, (u32)r->value);
        if (r && r->kind == TR_U64) put64(ipc+48, r->value);
        if (child) put32(ipc+48 + 4*payload_words, child_id);
    } else {
        int c = -1;
        if (child) { c = trace_new_session(r->child); if (c < 0) { result = 0xf601; child = false; } }
        put32(ipc+4, (child ? 0x80000000u : 0) | (8 + payload_words));
        if (child) { put32(ipc+8, 0x20); put32(ipc+12, trace_sessions[c].handle); }
        /* Raw data is 16-byte aligned, so SFCO sits at +16 with or without the handle header. */
        put32(ipc+16, 0x4f434653); put32(ipc+24, result); put32(ipc+28, token);
        if (r && r->kind == TR_U8) ipc[32] = (u8)r->value;
        if (r && r->kind == TR_U32) put32(ipc+32, (u32)r->value);
        if (r && r->kind == TR_U64) put64(ipc+32, r->value);
    }
    if (!write_tls(cpu, ipc)) return false;
    trace_finish(cpu, probe);
    return true;
}

/* ---------------------------------------------------------------------------
   fsp-srv save data: IFileSystem / IFile / IDirectory backed by a host directory.
   Each run starts with empty saves (fresh console) under /tmp/switchos-save-<pid>/.
   Objects share the fsp-srv domain id space with the RomFS/data storages.
   --------------------------------------------------------------------------- */
#define FS_RESULT_PATH_NOT_FOUND      0x202u   /* fs 2002-0001 */
#define FS_RESULT_PATH_ALREADY_EXISTS 0x402u   /* fs 2002-0002 */
#define FS_RESULT_UNSUPPORTED         0xf601u
enum { FSO_NONE, FSO_FS, FSO_FILE, FSO_DIR, FSO_READER };
static struct {
    u32 id; u8 kind; char root[256]; char host[768];
    FILE *fp; u32 dir_pos;
} fs_objs[96];

static int fs_obj_find(u32 id) {
    for (int i = 0; i < 96; ++i) if (fs_objs[i].kind && fs_objs[i].id == id) return i;
    return -1;
}
static int fs_obj_new(LoaderProbe *probe, u8 kind) {
    for (int i = 0; i < 96; ++i) if (!fs_objs[i].kind) {
        memset(&fs_objs[i], 0, sizeof(fs_objs[i]));
        if (!probe->next_object_id) probe->next_object_id = 3;
        fs_objs[i].id = probe->next_object_id++; fs_objs[i].kind = kind;
        return i;
    }
    return -1;
}
static void fs_mkdirs(const char *path) {
    char tmp[768]; snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; ++p) if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    mkdir(tmp, 0755);
}
static void fs_rmtree(const char *path) {
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char sub[1024]; snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
            struct stat st;
            if (!lstat(sub, &st) && S_ISDIR(st.st_mode)) fs_rmtree(sub); else unlink(sub);
        }
        closedir(d);
    }
    rmdir(path);
}
/* X (pointer) descriptor `index`: a guest path. */
static bool fs_path_arg(Arm64Cpu *cpu, u32 index, char *out, size_t cap) {
    u32 h0 = tls32(cpu, 0), h1 = tls32(cpu, 4), off = 8;
    if (h1 & 0x80000000u) { u32 sp = tls32(cpu, off); off += 4 + (sp & 1 ? 8 : 0) + 4 * (((sp >> 1) & 15) + ((sp >> 5) & 15)); }
    if (index >= ((h0 >> 16) & 15)) return false;
    off += 8 * index;
    u32 desc = tls32(cpu, off), low = tls32(cpu, off + 4);
    u64 addr = low | (u64)((desc >> 12) & 15) << 32 | (u64)((desc >> 6) & 7) << 36;
    u32 size = desc >> 16;
    if (!size || size > 0x301) size = 0x301;
    size_t n = 0;
    for (; n + 1 < cap && n < size; ++n) {
        out[n] = (char)mem_read8(&g_bus, mmu_translate(cpu, addr + n));
        if (!out[n]) break;
    }
    out[n < cap ? n : cap - 1] = 0;
    return true;
}
/* Map a guest path under an fs object's root; rejects "..". */
static bool fs_host_path(int o, const char *guest, char *host, size_t cap) {
    if (strstr(guest, "..")) return false;
    snprintf(host, cap, "%s%s%s", fs_objs[o].root, guest[0] == '/' ? "" : "/", guest);
    size_t len = strlen(host);
    while (len > 1 && host[len - 1] == '/') host[--len] = 0;
    return true;
}
/* A (mapped input) descriptor `index`. */
static bool fs_mapped_input(Arm64Cpu *cpu, u32 index, NvStaticBuffer *in) {
    u32 h0 = tls32(cpu, 0), h1 = tls32(cpu, 4), off = 8;
    if (h1 & 0x80000000u) { u32 sp = tls32(cpu, off); off += 4 + (sp & 1 ? 8 : 0) + 4 * (((sp >> 1) & 15) + ((sp >> 5) & 15)); }
    if (index >= ((h0 >> 20) & 15)) return false;
    off += 8 * ((h0 >> 16) & 15) + 12 * index;
    u32 size = tls32(cpu, off), low = tls32(cpu, off + 4), attr = tls32(cpu, off + 8);
    in->size = size; in->address = low | (u64)((attr >> 28) & 15) << 32 | (u64)((attr >> 2) & 0x3fffff) << 36;
    return true;
}

static bool fs_save_step(LoaderProbe *probe, Arm64Cpu *cpu) {
    u32 type = tls32(cpu, 0) & 0xffff;
    if (type == 5 || type == 7 || type == 2) return false; /* control/close: existing handler */
    u32 sfci = 0, command = UINT32_MAX, token = 0;
    for (u32 off = 8; off <= 224; off += 4) if (tls32(cpu, off) == 0x49434653u) {
        sfci = off; command = tls32(cpu, off + 8); token = tls32(cpu, off + 12); break;
    }
    u32 object, dom_type;
    if (sfci >= 16) { object = tls32(cpu, sfci - 12); dom_type = tls32(cpu, sfci - 16) & 0xff; }
    else {
        u32 h0 = tls32(cpu, 0), h1 = tls32(cpu, 4), raw = 8;
        if (h1 & 0x80000000u) { u32 sp = tls32(cpu, raw); raw += 4 + (sp & 1 ? 8 : 0) + 4 * (((sp >> 1) & 15) + ((sp >> 5) & 15)); }
        raw += 8 * ((h0 >> 16) & 15) + 12 * (((h0 >> 20) & 15) + ((h0 >> 24) & 15) + ((h0 >> 28) & 15));
        raw = (raw + 15) & ~15u;
        object = tls32(cpu, raw + 4); dom_type = tls32(cpu, raw) & 0xff;
    }
    int o = fs_obj_find(object);
    bool proxy_save = object == 1 && (command == 51 || command == 52 || command == 22 || command == 23 ||
                                       command == 60 || command == 61 || command == 62);
    if (o < 0 && !proxy_save) return false;

    u8 ipc[256] = {0};
    u32 result = 0, payload_words = 0, out_object = 0;
    u8 payload[16] = {0};
    static char save_base[128];
    if (!save_base[0]) snprintf(save_base, sizeof(save_base), "/tmp/switchos-save-%d", (int)getpid());

    if (dom_type == 2) { /* domain close of one of our objects */
        if (fs_objs[o].fp) fclose(fs_objs[o].fp);
        printf("[FS] close object %u\n", object);
        fs_objs[o].kind = FSO_NONE;
        put32(ipc+4, 12); put32(ipc+32, 0x4f434653); put32(ipc+44, token);
        goto reply;
    }
    u32 a32 = sfci ? tls32(cpu, sfci + 16) : 0;
    u64 a64_0 = sfci ? (u64)tls32(cpu, sfci + 16) | (u64)tls32(cpu, sfci + 20) << 32 : 0;
    u64 a64_8 = sfci ? (u64)tls32(cpu, sfci + 24) | (u64)tls32(cpu, sfci + 28) << 32 : 0;
    u64 a64_16 = sfci ? (u64)tls32(cpu, sfci + 32) | (u64)tls32(cpu, sfci + 36) << 32 : 0;

    if (o < 0) { /* proxy save-data commands */
        u32 space = a32 & 0xff;
        /* SaveDataAttribute at raw+8: program_id +0, user_id +8, system_save_data_id +0x18 */
        u64 program_id = (u64)tls32(cpu, sfci + 24) | (u64)tls32(cpu, sfci + 28) << 32;
        u64 uid_lo = (u64)tls32(cpu, sfci + 32) | (u64)tls32(cpu, sfci + 36) << 32;
        u64 sys_id = (u64)tls32(cpu, sfci + 48) | (u64)tls32(cpu, sfci + 52) << 32;
        if (command == 22 || command == 23) {
            printf("[FS] CreateSaveData cmd %u (space %u) -> ok (saves are created on open)\n", command, space);
        } else if (command >= 60 && command <= 62) {
            /* OpenSaveDataInfoReader(/BySaveDataSpaceId/WithFilter) -> ISaveDataInfoReader */
            int n = fs_obj_new(probe, FSO_READER);
            if (n < 0) result = FS_RESULT_UNSUPPORTED;
            else { out_object = fs_objs[n].id; printf("[FS] OpenSaveDataInfoReader cmd %u space %u -> object %u\n", command, space, out_object); }
        } else {
            int n = fs_obj_new(probe, FSO_FS);
            if (n < 0) { result = FS_RESULT_UNSUPPORTED; }
            else {
                snprintf(fs_objs[n].root, sizeof(fs_objs[n].root), "%s/%u_%016llx_%016llx_%016llx", save_base, space,
                         (unsigned long long)sys_id, (unsigned long long)program_id, (unsigned long long)uid_lo);
                fs_mkdirs(fs_objs[n].root);
                out_object = fs_objs[n].id;
                printf("[FS] OpenSaveData cmd %u space %u sys_id 0x%llx program 0x%llx -> object %u (%s)\n", command, space,
                       (unsigned long long)sys_id, (unsigned long long)program_id, out_object, fs_objs[n].root);
            }
        }
        goto build;
    }

    if (fs_objs[o].kind == FSO_FS) {
        char g1[0x302] = {0}, g2[0x302] = {0}, h1[768], h2[768];
        bool p1 = fs_path_arg(cpu, 0, g1, sizeof(g1)) && fs_host_path(o, g1, h1, sizeof(h1));
        bool p2 = (command == 5 || command == 6) && fs_path_arg(cpu, 1, g2, sizeof(g2)) && fs_host_path(o, g2, h2, sizeof(h2));
        struct stat st;
        switch (command) {
        case 0: { /* CreateFile(path, s64 size, s32 option) */
            if (!p1) { result = FS_RESULT_PATH_NOT_FOUND; break; }
            if (!stat(h1, &st)) { result = FS_RESULT_PATH_ALREADY_EXISTS; break; }
            FILE *f = fopen(h1, "wb");
            if (!f) { result = FS_RESULT_PATH_NOT_FOUND; break; }
            fclose(f); truncate(h1, (off_t)a64_0);
            break; }
        case 1: result = p1 && !unlink(h1) ? 0 : FS_RESULT_PATH_NOT_FOUND; break;
        case 2: if (!p1) result = FS_RESULT_PATH_NOT_FOUND;
                else if (!stat(h1, &st)) result = FS_RESULT_PATH_ALREADY_EXISTS;
                else if (mkdir(h1, 0755)) result = FS_RESULT_PATH_NOT_FOUND;
                break;
        case 3: result = p1 && !rmdir(h1) ? 0 : FS_RESULT_PATH_NOT_FOUND; break;
        case 4: if (p1 && !stat(h1, &st)) fs_rmtree(h1); else result = FS_RESULT_PATH_NOT_FOUND; break;
        case 5: case 6: result = p1 && p2 && !rename(h1, h2) ? 0 : FS_RESULT_PATH_NOT_FOUND; break;
        case 7: /* GetEntryType -> u32: 0 directory, 1 file */
            if (p1 && !stat(h1, &st)) { put32(payload, S_ISDIR(st.st_mode) ? 0 : 1); payload_words = 1; }
            else result = FS_RESULT_PATH_NOT_FOUND;
            break;
        case 8: case 9: { /* OpenFile / OpenDirectory(path, u32 mode) */
            if (!p1 || stat(h1, &st) || (command == 8) == !!S_ISDIR(st.st_mode)) { result = FS_RESULT_PATH_NOT_FOUND; break; }
            int n = fs_obj_new(probe, command == 8 ? FSO_FILE : FSO_DIR);
            if (n < 0) { result = FS_RESULT_UNSUPPORTED; break; }
            snprintf(fs_objs[n].host, sizeof(fs_objs[n].host), "%s", h1);
            if (command == 8) {
                fs_objs[n].fp = fopen(h1, (a32 & 2) ? "r+b" : "rb");
                if (!fs_objs[n].fp) { fs_objs[n].kind = FSO_NONE; result = FS_RESULT_PATH_NOT_FOUND; break; }
            }
            out_object = fs_objs[n].id;
            break; }
        case 10: break; /* Commit */
        case 11: put64(payload, 0x10000000ULL); payload_words = 2; break; /* free: 256 MiB */
        case 12: put64(payload, 0x10000000ULL); payload_words = 2; break; /* total */
        case 13: if (p1 && !stat(h1, &st)) {
                     DIR *d = opendir(h1); struct dirent *e;
                     while (d && (e = readdir(d))) {
                         if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                         char sub[1024]; snprintf(sub, sizeof(sub), "%s/%s", h1, e->d_name);
                         struct stat s2; if (!lstat(sub, &s2) && S_ISDIR(s2.st_mode)) fs_rmtree(sub); else unlink(sub);
                     }
                     if (d) closedir(d);
                 } else result = FS_RESULT_PATH_NOT_FOUND;
                 break;
        case 14: payload_words = 8; break; /* GetFileTimeStampRaw: zeros (0x20 bytes) */
        default: result = FS_RESULT_UNSUPPORTED;
        }
        printf("[FS] IFileSystem obj %u cmd %u path '%s'%s%s -> 0x%x\n", object, command, g1,
               p2 ? " -> " : "", p2 ? g2 : "", result);
    } else if (fs_objs[o].kind == FSO_FILE) {
        FILE *f = fs_objs[o].fp;
        switch (command) {
        case 0: { /* Read(u32 option, s64 offset, s64 size) -> out buffer, u64 bytes read */
            NvStaticBuffer out = {0}; u64 done = 0;
            if (!ipc_mapped_output(cpu, 0, &out) && out.size == 0) { result = FS_RESULT_UNSUPPORTED; break; }
            u64 want = a64_16 < out.size ? a64_16 : out.size;
            if (fseeko(f, (off_t)a64_8, SEEK_SET) == 0) {
                u8 block[4096];
                while (done < want) {
                    size_t n = want - done > sizeof(block) ? sizeof(block) : (size_t)(want - done);
                    size_t got = fread(block, 1, n, f);
                    if (!got || !guest_copy(cpu, out.address + done, block, got, true)) break;
                    done += got; if (got < n) break;
                }
            }
            put64(payload, done); payload_words = 2;
            printf("[FS] IFile obj %u Read off 0x%llx size 0x%llx -> 0x%llx\n", object,
                   (unsigned long long)a64_8, (unsigned long long)a64_16, (unsigned long long)done);
            break; }
        case 1: { /* Write(u32 option, s64 offset, s64 size) <- in buffer */
            NvStaticBuffer in;
            if (!fs_mapped_input(cpu, 0, &in) || fseeko(f, (off_t)a64_8, SEEK_SET)) { result = FS_RESULT_UNSUPPORTED; break; }
            u64 want = a64_16 < in.size ? a64_16 : in.size, done = 0;
            u8 block[4096];
            while (done < want) {
                size_t n = want - done > sizeof(block) ? sizeof(block) : (size_t)(want - done);
                if (!guest_copy(cpu, in.address + done, block, n, false) || fwrite(block, 1, n, f) != n) { result = FS_RESULT_UNSUPPORTED; break; }
                done += n;
            }
            if (a32 & 1) fflush(f);
            printf("[FS] IFile obj %u Write off 0x%llx size 0x%llx\n", object, (unsigned long long)a64_8, (unsigned long long)want);
            break; }
        case 2: fflush(f); break;
        case 3: fflush(f); if (ftruncate(fileno(f), (off_t)a64_0)) result = FS_RESULT_UNSUPPORTED; break;
        case 4: { struct stat st; fflush(f); fstat(fileno(f), &st); put64(payload, (u64)st.st_size); payload_words = 2; break; }
        case 5: payload_words = 0x40 / 4; break; /* OperateRange: zero QueryRangeInfo */
        default: result = FS_RESULT_UNSUPPORTED;
        }
        if (command != 0 && command != 1) printf("[FS] IFile obj %u cmd %u -> 0x%x\n", object, command, result);
    } else if (fs_objs[o].kind == FSO_READER) {
        /* ReadSaveDataInfo(out buffer SaveDataInfo[]) -> u64 count: fresh console, none listed. */
        if (command == 0) { put64(payload, 0); payload_words = 2; }
        else result = FS_RESULT_UNSUPPORTED;
        printf("[FS] ISaveDataInfoReader obj %u cmd %u -> 0 entries (0x%x)\n", object, command, result);
    } else { /* FSO_DIR */
        DIR *d = opendir(fs_objs[o].host);
        u32 count = 0, index = 0; struct dirent *e;
        if (command == 0) { /* Read -> out buffer of 0x310-byte DirectoryEntry, u64 count */
            NvStaticBuffer out;
            bool have = ipc_mapped_output(cpu, 0, &out);
            while (d && (e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                if (index++ < fs_objs[o].dir_pos) continue;
                if (!have || (u64)(count + 1) * 0x310 > out.size) break;
                u8 ent[0x310] = {0};
                snprintf((char *)ent, 0x301, "%s", e->d_name);
                char sub[1024]; struct stat st;
                snprintf(sub, sizeof(sub), "%s/%s", fs_objs[o].host, e->d_name);
                if (!stat(sub, &st)) { ent[0x304] = S_ISDIR(st.st_mode) ? 0 : 1; put64(ent + 0x308, S_ISDIR(st.st_mode) ? 0 : (u64)st.st_size); }
                guest_copy(cpu, out.address + (u64)count * 0x310, ent, sizeof(ent), true);
                count++;
            }
            fs_objs[o].dir_pos += count;
            put64(payload, count); payload_words = 2;
        } else if (command == 1) {
            while (d && (e = readdir(d))) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) count++;
            put64(payload, count); payload_words = 2;
        } else result = FS_RESULT_UNSUPPORTED;
        if (d) closedir(d);
        printf("[FS] IDirectory obj %u cmd %u -> %u entries (0x%x)\n", object, command, count, result);
    }

build:
    if (result) { payload_words = 0; out_object = 0; }
    put32(ipc+4, 12 + payload_words + (out_object ? 1 : 0));
    put32(ipc+16, out_object ? 1 : 0);
    put32(ipc+32, 0x4f434653); put32(ipc+40, result); put32(ipc+44, token);
    if (payload_words) memcpy(ipc+48, payload, payload_words * 4 <= sizeof(payload) ? payload_words * 4 : sizeof(payload));
    if (out_object) put32(ipc+48 + 4 * payload_words, out_object);
    if (result == FS_RESULT_UNSUPPORTED)
        printf("[FS] UNSUPPORTED object %u command %u\n", object, command);
reply:
    if (!write_tls(cpu, ipc)) return false;
    probe->ipc_return_pc = 0; cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++;
    return true;
}

/* Sleep in the guest scheduler and retry the IPC from its original registers. */
static void sleep_guest_until(LoaderProbe *probe, Arm64Cpu *cpu, u64 ticks) {
    probe->guest_sleep_pc = cpu->pc;
    probe->guest_sleep_thread = cpu->tpidrro_el0;
    probe->guest_sleep_pstate = cpu->pstate;
    memcpy(probe->guest_sleep_regs,cpu->x,sizeof(cpu->x));
    memcpy(probe->guest_sleep_vectors,cpu->v,sizeof(cpu->v));
    cpu->x[0] = (ticks * 625 + 11) / 12;
    cpu_inject_svc(cpu,0xb);
}

static void trace_settings_step(Arm64Cpu *cpu) {
    enum { start = 0x8000000, end = 0x8bd4000, bytes = (end-start)/32 };
    static u8 coverage[3][bytes];
    static bool saved;
    unsigned phase = settings_trace.phase;
    static u64 scene;
    static unsigned long next_sample;
    if (cpu->pc == 0x85f57dc) {
        scene = cpu->x[0];
        printf("[SETTINGS-SUBSCENE] scene=%llx parent=%llx\n", scene,cpu->x[1]);
    }
    if (scene && cpu->cycle_count >= next_sample) {
        next_sample = cpu->cycle_count+3000000;
        u64 node = mem_read64(&g_bus,mmu_translate(cpu,scene+672));
        u64 label = node ? mem_read64(&g_bus,mmu_translate(cpu,node+48)) : 0;
        char name[48] = {0};
        if (label) guest_copy(cpu,label,(u8 *)name,sizeof(name)-1,false);
        printf("[SETTINGS-SUBSCENE] state=%s index=%u flags=%x/%x node=%llx\n",name,
            mem_read32(&g_bus,mmu_translate(cpu,scene+680)),
            mem_read32(&g_bus,mmu_translate(cpu,scene+2168)),
            mem_read32(&g_bus,mmu_translate(cpu,scene+2256)),node);
    }
    if (cpu->pc == 0x824a108) {
        printf("[SETTINGS-HEAP] request=%llx thread=%llx\n",cpu->x[1],cpu->tpidrro_el0);
        trace_print_stack(cpu);
    }
    if (cpu->pc == 0x824a10c) {
        printf("[SETTINGS-HEAP] result=%llx heap=%llx thread=%llx\n",cpu->x[0],cpu->x[1],cpu->tpidrro_el0);
        trace_print_stack(cpu);
    }
    if (phase && phase < 4 && cpu->pc >= start && cpu->pc < end) {
        unsigned index = (cpu->pc-start)/4;
        coverage[phase-1][index/8] |= 1u << (index%8);
    }
    if (phase == 4 && !saved) {
        saved = true;
        FILE *out = fopen("/tmp/dec-settings-coverage.bin","wb");
        if (out) { fwrite(coverage,1,sizeof(coverage),out); fclose(out); }
    }
    if (cpu->pc == 0x8b2bf60) {
        char name[64] = {0};
        if (cpu->x[1]) guest_copy(cpu,cpu->x[1],(u8 *)name,sizeof(name)-1,false);
        printf("[SETTINGS-LOCK] lock %s phase=%u\n",name,phase);
        trace_print_stack(cpu);
    }
    switch (cpu->pc) {
        case 0x8465be8: case 0x85f565c: case 0x85fc0e0: case 0x87d3534:
        case 0x87dc908: case 0x87ddac4: case 0x87ddb74: case 0x87de3d0:
        case 0x8977160: case 0x89771d0: case 0x89833d0: case 0x8983444:
        case 0x8986d10: case 0x8986d84: case 0x89aeca0:
            printf("[SETTINGS-SCENE] pc=%llx phase=%u\n",cpu->pc,phase);
            trace_print_stack(cpu);
    }
}

bool loader_probe_step(LoaderProbe *probe, Arm64Cpu *cpu, u32 insn) {
    if (display_take_home_press()) {
        probe->home_message_pending = true;
    }
    /* Deliver vsync even when its consumer is asleep in the kernel. Borrow a
       running user thread only while executing the real SignalEvent SVC; its
       registers and PC are restored by the continuation below. */
    u32 periodic_writer = 0;
    u64 *last_signal = NULL;
    if (!probe->event_pending && cpu->ttbr0_el1 == probe->program_ttbr && (cpu->pstate & 15) == 0) {
        if (probe->home_message_pending && !probe->home_message_signaled && probe->applet_message_writer) {
            periodic_writer = probe->applet_message_writer;
        } else if (probe->vsync_writer && cpu->system_counter - probe->vsync_last >= 320000) {
            periodic_writer = probe->vsync_writer;
            last_signal = &probe->vsync_last;
        } else if (probe->audio_started && probe->audren_event_writer &&
                   cpu->system_counter - probe->audio_event_last >= 192000) {
            periodic_writer = probe->audren_event_writer;
            last_signal = &probe->audio_event_last;
        } else if (probe->binder_writer && probe->buffer_queue_connected &&
                   cpu->system_counter - probe->binder_event_last >= 320000) {
            for (unsigned i = 0; i < sizeof(probe->buffer_slots) / sizeof(probe->buffer_slots[0]); ++i) {
                if (probe->buffer_slots[i].present && !probe->buffer_slots[i].dequeued) {
                    periodic_writer = probe->binder_writer;
                    last_signal = &probe->binder_event_last;
                    break;
                }
            }
        }
    }
    /* IPC and other SVC sites must still pass through their normal hooks. */
    if (periodic_writer && (insn & 0xffe0001f) != 0xd4000001) {
        if (last_signal) *last_signal = cpu->system_counter;
        else probe->home_message_signaled = true;
        probe->vsync_pump = probe->event_pending = true;
        probe->event_vi = false;
        probe->ipc_event_reader = probe->ipc_event_writer = NULL;
        probe->event_pc = cpu->pc; probe->event_thread = cpu->tpidrro_el0;
        probe->event_pstate = cpu->pstate;
        memcpy(probe->event_regs, cpu->x, sizeof(probe->event_regs));
        memcpy(probe->event_vectors, cpu->v, sizeof(probe->event_vectors));
        probe->injected_svc = 0x11; probe->event_gate_bypassed = false;
        cpu->x[0] = periodic_writer;
        cpu_inject_svc(cpu, 0x11);
        return true;
    }
    /* Retry the IPC after the guest sleep. */
    if (probe->guest_sleep_pc && cpu->pc == probe->guest_sleep_pc &&
        cpu->tpidrro_el0 == probe->guest_sleep_thread &&
        cpu->ttbr0_el1 == probe->program_ttbr && (cpu->pstate & 15) == 0) {
        memcpy(cpu->x,probe->guest_sleep_regs,sizeof(cpu->x));
        memcpy(cpu->v,probe->guest_sleep_vectors,sizeof(cpu->v));
        cpu->pstate = probe->guest_sleep_pstate;
        probe->guest_sleep_pc = 0;
    }
    /* Create the channel event in qlaunch's handle table through the real kernel. */
    if (probe->event_pending && !probe->event_gate_bypassed &&
        (cpu->pstate & 0xf) == 5 && cpu->ttbr0_el1 == probe->program_ttbr &&
        (cpu->esr_el1 & 0xffff) == probe->injected_svc && (cpu->pstate & PSTATE_Z) &&
        insn == 0x540003e0 &&
        mem_read32(&g_bus, mmu_translate(cpu, cpu->pc - 4)) == 0xf240015f &&
        mem_read32(&g_bus, mmu_translate(cpu, cpu->pc - 8)) == 0x9aca252a) {
        cpu->pstate &= ~PSTATE_Z; cpu_step(cpu); cpu->pstate |= PSTATE_Z;
        probe->event_gate_bypassed = true;
        printf("[HLE] Bypassed capability check for host SVC 0x%x\n", probe->injected_svc);
        return true;
    }
    if (probe->event_pending && (cpu->pstate & 0xf) == 0 &&
        cpu->ttbr0_el1 == probe->program_ttbr && cpu->pc == probe->event_pc &&
        cpu->tpidrro_el0 == probe->event_thread) {
        if (probe->vsync_pump) {
            static unsigned vr = 0;
            if (vr < 4) { vr++; printf("[VSYNC] SignalEvent result=0x%llx\n", (unsigned long long)cpu->x[0]); }
            /* Restore the borrowed thread at its original instruction. */
            memcpy(cpu->x, probe->event_regs, sizeof(cpu->x));
            memcpy(cpu->v, probe->event_vectors, sizeof(cpu->v));
            cpu->pstate = probe->event_pstate;
            probe->event_pending = false; probe->vsync_pump = false;
            probe->injected_svc = 0; probe->event_gate_bypassed = false;
            probe->ipc_event_reader = probe->ipc_event_writer = NULL;
            return false;
        }
        u32 result = (u32)cpu->x[0];
        if (probe->injected_svc == 0x50) {
            u32 h=result ? 0 : (u32)cpu->x[1];
            if (probe->event_hid) probe->hid_shared_handle=h;
            else if (probe->event_font) probe->font_shared_handle=h; else probe->time_shared_handle=h;
            printf("[HLE] CreateSharedMemory result=0x%x handle=0x%x\n", result, h);
        } else if (probe->injected_svc == 0x45 && probe->ipc_event_reader) {
            *probe->ipc_event_writer = result ? 0 : (u32)cpu->x[1];
            *probe->ipc_event_reader = result ? 0 : (u32)cpu->x[2];
            bool signal_now = probe->signal_new_applet_event;
            probe->signal_new_applet_event = false;
            if (!result && (signal_now || (probe->ipc_event_reader == &probe->event_reader && probe->channel_head) || (probe->ipc_event_reader == &probe->sleep_lock_reader && probe->sleep_lock_held) ||
                            probe->ipc_event_reader == &probe->launchable_reader)) {
                cpu->x[0] = *probe->ipc_event_writer;
                probe->injected_svc = 0x11;
                probe->event_gate_bypassed = false;
                cpu_inject_svc(cpu,0x11);
                return true;
            }
            if (probe->event_retry) {
                /* Multi-handle reply: keep the new event, restore the guest and re-run the
                   original svc #0x21 (PC still points at it; the TLS message is untouched). */
                probe->event_retry = false;
                probe->ipc_event_reader = probe->ipc_event_writer = NULL;
                memcpy(cpu->x, probe->event_regs, sizeof(probe->event_regs));
                memcpy(cpu->v, probe->event_vectors, sizeof(probe->event_vectors));
                cpu->pstate = probe->event_pstate;
                probe->event_pending = false; probe->ipc_return_pc = 0;
                return true;
            }
        } else if (probe->injected_svc == 0x11 && !probe->ipc_event_reader && probe->event_vi) {
            /* The buffer has already been accepted by the silent output. */
            if (result) printf("[HLE] Audio output event signal failed: 0x%x\n", result);
            result = 0;
        } else if (probe->injected_svc == 0x16) {
            if (probe->close_applet_writer_count) {
                cpu->x[0] = probe->close_applet_writers[--probe->close_applet_writer_count];
                probe->event_gate_bypassed = false;
                cpu_inject_svc(cpu,0x16);
                return true;
            }
        } else if (probe->injected_svc == 0x11 || probe->injected_svc == 0x12) {
            /* Signal or clear an existing event. The IPC reply uses the SVC result. */
        } else if (probe->event_nv) {
            probe->nv_writer = (u32)cpu->x[1]; probe->nv_reader = (u32)cpu->x[2];
            if (!result) {
                probe->gpu_events[probe->event_gpu_fd].reader = probe->nv_reader;
                probe->gpu_events[probe->event_gpu_fd].writer = probe->nv_writer;
            }
            printf("[HLE] CreateGpuEvent result=0x%x writer=0x%x reader=0x%x\n", result, probe->nv_writer, probe->nv_reader);
        } else if (probe->event_binder) {
            probe->binder_writer = (u32)cpu->x[1]; probe->binder_reader = (u32)cpu->x[2];
            printf("[HLE] CreateBinderEvent result=0x%x writer=0x%x reader=0x%x\n", result, probe->binder_writer, probe->binder_reader);
        } else if (probe->event_vi) {
            probe->vsync_writer = (u32)cpu->x[1]; probe->vsync_reader = (u32)cpu->x[2];
            printf("[HLE] CreateVsyncEvent result=0x%x writer=0x%x reader=0x%x\n", result, probe->vsync_writer, probe->vsync_reader);
        } else {
            probe->event_writer = (u32)cpu->x[1]; probe->event_reader = (u32)cpu->x[2];
            printf("[HLE] CreateEvent result=0x%x writer=0x%x reader=0x%x\n", result, probe->event_writer, probe->event_reader);
        }
        u8 reply[256] = {0};
        put32(reply+4, probe->event_vi ? (result ? 8 : 0x80000008u) : (result ? 12 : 0x8000000cu));
        bool event_copy = probe->injected_svc == 0x45 || probe->injected_svc == 0x50 ||
                          (probe->injected_svc == 0x11 && probe->ipc_event_reader);
        if (!result && event_copy) { put32(reply+8, 2); put32(reply+12, probe->ipc_event_reader ? *probe->ipc_event_reader : probe->event_hid ? probe->hid_shared_handle : probe->event_font ? probe->font_shared_handle : probe->event_nv ? probe->nv_reader : probe->event_binder ? probe->binder_reader : probe->event_vi ? probe->vsync_reader : probe->injected_svc == 0x50 ? probe->time_shared_handle : probe->event_reader); }
        if (probe->event_vi) { put32(reply+16, 0x4f434653); put32(reply+24, result); put32(reply+28, probe->event_token); if (probe->event_nv && !result) put32(reply+4, 0x80000009u); }
        else { put32(reply+32, 0x4f434653); put32(reply+40, result); put32(reply+44, probe->event_token); }
        if (!event_copy) put32(reply+4, probe->event_vi ? 8 : 12);
        if (probe->home_message_reply && probe->injected_svc == 0x12) {
            put32(reply+4,13);
            put32(reply+48,APPLET_MESSAGE_HOME_PRESSED);
            probe->home_message_reply = false;
        }
        if (probe->cleared_channel_child && probe->injected_svc == 0x12) {
            put32(reply+4,13);
            put32(reply+16,1);
            put32(reply+48,probe->cleared_channel_child);
            probe->cleared_channel_child = 0;
        }
        if (!write_tls(cpu, reply)) return false;
        probe->ipc_event_reader = probe->ipc_event_writer = NULL;
        memcpy(cpu->x, probe->event_regs, sizeof(probe->event_regs));
        memcpy(cpu->v, probe->event_vectors, sizeof(probe->event_vectors));
        cpu->pstate = probe->event_pstate; cpu->x[0] = 0;
        cpu->pc += 4; cpu->cycle_count++; probe->event_pending = false; probe->event_font = false; probe->event_hid = false;
        probe->ipc_return_pc = 0;
        return true;
    }
    if (probe->launch_process && (cpu->pstate & 0xf) == 0) {
        if (!probe->program_ttbr && cpu->pc == 0x8000000ULL) {
            probe->program_ttbr = cpu->ttbr0_el1;
            printf("[PROGRAM] %s entered guest code, core %u PC=0x%llx\n",
                   probe->program.name, cpu->core_id, (unsigned long long)cpu->pc);
        }
        if (probe->program_ttbr && cpu->ttbr0_el1 == probe->program_ttbr) {
            static int settings_debug = -1;
            if (settings_debug < 0) settings_debug = getenv("SWITCHOS_TRACE_SETTINGS") != NULL;
            if (settings_debug) trace_settings_step(cpu);
            if (probe->home_heap_base && cpu->pc == 0x8000000ULL + HOME_HEAP_SETUP_OFFSET &&
                cpu->x[9] == 0x92bafe0 && cpu->x[10] == 0x2f94000) {
                cpu->x[9] = probe->home_heap_base;
                cpu->x[10] = HOME_HEAP_CAPACITY;
                printf("[LOADER] Using expanded HOME Menu heap\n");
            }
            if (probe->hid_map_pc && cpu->pc == probe->hid_map_pc && cpu->tpidrro_el0 == probe->hid_map_thread) {
                probe->hid_map_pc = 0;
                if (!(u32)cpu->x[0]) {
                    probe->hid_shared_addr = probe->hid_map_addr;
                    probe->hid_sample = probe->hid_tick = probe->touch_sample = 0;
                }
            }
            if (probe->hid_shared_addr && (probe->npad_active || probe->touch_active) &&
                (probe->hid_input_pending || cpu->system_counter - probe->hid_tick >= 320000)) {
                probe->hid_input_pending = false;
                probe->hid_tick = cpu->system_counter;
                if ((probe->npad_active && !update_handheld_input(probe,cpu)) ||
                    (probe->touch_active && !update_touch_input(probe,cpu))) {
                    fprintf(stderr,"[HLE] Failed to write mapped HID input\n");
                    probe->hid_shared_addr = 0;
                }
            }
            if (probe->font_map_pc && cpu->pc == probe->font_map_pc && cpu->tpidrro_el0 == probe->font_map_thread) {
                bool font_ok = !(u32)cpu->x[0] && guest_copy(cpu,probe->font_map_addr+0x1000,probe->font_data,probe->font_size,true) &&
                    (!probe->font_extended_data || guest_copy(cpu,probe->font_map_addr+probe->font_extended_offset,probe->font_extended_data,probe->font_extended_size,true));
                for (u32 fi=0; font_ok && fi<probe->extra_font_count; ++fi)
                    font_ok = guest_copy(cpu,probe->font_map_addr+probe->extra_fonts[fi].offset,probe->extra_fonts[fi].data,probe->extra_fonts[fi].size,true);
                if (font_ok) printf("[HLE] Populated shared font memory (%u fonts)\n", 2 + probe->extra_font_count);
                else printf("[HLE] Failed to populate shared font memory (result=0x%llx)\n",(unsigned long long)cpu->x[0]);
                probe->font_map_pc=0;
            }
            if (probe->time_map_pc && cpu->pc == probe->time_map_pc && cpu->tpidrro_el0 == probe->time_map_thread) {
                printf("[HLE] Map time shared memory result=0x%llx\n", (unsigned long long)cpu->x[0]);
                if (!(u32)cpu->x[0]) {
                    u8 page[0x1000] = {0};
                    u64 epoch = (u64)time(NULL) - cpu->system_counter / 19200000ULL;
                    /* Clock objects use double-buffered contexts at offsets 0x00, 0x38 and 0x80. */
                    put64(page+0x40, epoch); put64(page+0x60, epoch);
                    put64(page+0x88, epoch); put64(page+0xa8, epoch);
                    if (guest_copy(cpu, probe->time_map_addr, page, sizeof(page), true))
                        printf("[HLE] Initialized time shared memory\n");
                }
                probe->time_map_pc = 0;
            }
            if (probe->port_return_pc && cpu->pc == probe->port_return_pc &&
                cpu->tpidrro_el0 == probe->port_thread) {
                if (!(u32)cpu->x[0]) probe->sm_handle = (u32)cpu->x[1];
                probe->port_return_pc = 0;
            }
            if (probe->ipc_return_pc && cpu->pc == probe->ipc_return_pc &&
                cpu->tpidrro_el0 == probe->ipc_thread) {
                u32 reply = mem_read32(&g_bus, mmu_translate(cpu, cpu->tpidrro_el0));
                u32 word1 = mem_read32(&g_bus, mmu_translate(cpu, cpu->tpidrro_el0 + 4));
                u32 word2 = mem_read32(&g_bus, mmu_translate(cpu, cpu->tpidrro_el0 + 8));
                u32 word3 = mem_read32(&g_bus, mmu_translate(cpu, cpu->tpidrro_el0 + 12));
                printf("[PROGRAM] IPC return: svc=0x%llx words=%08x,%08x,%08x,%08x%s%s\n",
                       (unsigned long long)cpu->x[0], reply, word1, word2, word3,
                       probe->ipc_service[0] ? " service=" : "", probe->ipc_service);
                probe->ipc_return_pc = 0;
                probe->ipc_service[0] = 0;
            }
            /* Report any qlaunch SVC that returns a kernel error (module 1). */
            static struct { u64 thread, ret_pc, a[4]; u32 svc; } svc_pend[64];
            static unsigned svc_fail_prints = 0;
            unsigned i = (cpu->tpidrro_el0 >> 9) & 63;
            if (svc_pend[i].ret_pc && svc_pend[i].thread == cpu->tpidrro_el0 && svc_pend[i].ret_pc == cpu->pc) {
                u32 rc = (u32)cpu->x[0], n = svc_pend[i].svc;
                bool non_result = n == 0x07 || n == 0x0a || n == 0x0b || n == 0x10 || n == 0x1d || n == 0x1e || n == 0x26;
                if (!non_result && rc && (rc & 0x1ff) == 1 && rc != 0xea01 && !(n == 0x17 && rc == 0xfa01) && svc_fail_prints < 40) {
                    svc_fail_prints++;
                    printf("[SVC-FAIL] svc 0x%x at 0x%llx -> 0x%x (desc %u) args x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx thread=0x%llx\n",
                           n, (unsigned long long)(svc_pend[i].ret_pc - 4), rc, (rc >> 9) & 0x1fff,
                           (unsigned long long)svc_pend[i].a[0], (unsigned long long)svc_pend[i].a[1],
                           (unsigned long long)svc_pend[i].a[2], (unsigned long long)svc_pend[i].a[3],
                           (unsigned long long)cpu->tpidrro_el0);
                    if (n == 0x1c) printf("[SVC-FAIL] lock=0x%08x condition=0x%08x\n",
                        mem_read32(&g_bus,mmu_translate(cpu,svc_pend[i].a[0])),
                        mem_read32(&g_bus,mmu_translate(cpu,svc_pend[i].a[1])));
                }
                svc_pend[i].ret_pc = 0;
            }
            if ((insn & 0xffe0001f) == 0xd4000001) {
                u32 svc = (insn >> 5) & 0xffff;
                /* One-shot per (thread,caller) census of what each thread blocks
                   on, so the gating wait call-sites in Starter can be located. */
                if (svc == 0x0b || svc == 0x18 || svc == 0x1c || svc == 0x34) {
                    static struct { u64 thread, lr; } seen[64]; static unsigned seen_n = 0;
                    u64 lr = cpu->x[30];
                    unsigned k = 0; while (k < seen_n && !(seen[k].thread==cpu->tpidrro_el0 && seen[k].lr==lr)) k++;
                    if (k == seen_n && seen_n < 64) {
                        seen[seen_n].thread = cpu->tpidrro_el0; seen[seen_n].lr = lr; seen_n++;
                        u32 n = svc == 0x18 ? (u32)cpu->x[2] : 0;
                        printf("[WAIT] svc 0x%x thread=0x%llx lr=0x%llx x0=0x%llx x1=0x%llx handles=", svc,
                               (unsigned long long)cpu->tpidrro_el0, (unsigned long long)lr,
                               (unsigned long long)cpu->x[0], (unsigned long long)cpu->x[1]);
                        for (u32 h = 0; svc==0x18 && h < n && h < 8; ++h)
                            printf("0x%x ", mem_read32(&g_bus, mmu_translate(cpu, cpu->x[1] + h*4)));
                        printf("timeout=0x%llx\n", (unsigned long long)cpu->x[svc == 0x0b ? 0 : 3]);
                        if (svc == 0x0b) trace_print_stack(cpu);
                    }
                }

                svc_pend[i].thread = cpu->tpidrro_el0;
                svc_pend[i].ret_pc = cpu->pc + 4;
                svc_pend[i].svc = svc;
                for (unsigned r = 0; r < 4; ++r) svc_pend[i].a[r] = cpu->x[r];

                if (svc == 0x13 && (u32)cpu->x[0] == probe->time_shared_handle && probe->time_shared_handle) {
                    probe->time_map_pc = cpu->pc + 4; probe->time_map_thread = cpu->tpidrro_el0;
                    probe->time_map_addr = cpu->x[1];
                }
                if (svc == 0x13 && (u32)cpu->x[0] == probe->font_shared_handle && probe->font_shared_handle) {
                    probe->font_map_pc=cpu->pc+4; probe->font_map_thread=cpu->tpidrro_el0; probe->font_map_addr=cpu->x[1];
                }
                if (svc == 0x13 && probe->hid_shared_handle && (u32)cpu->x[0] == probe->hid_shared_handle &&
                    cpu->x[2] == 0x40000) {
                    probe->hid_map_pc = cpu->pc+4;
                    probe->hid_map_thread = cpu->tpidrro_el0;
                    probe->hid_map_addr = cpu->x[1];
                }
                if (svc == 0x14 && probe->hid_shared_addr && cpu->x[1] == probe->hid_shared_addr)
                    probe->hid_shared_addr = 0;
                if (svc == 0x1f) {
                    char port[13] = {0};
                    for (unsigned i = 0; i < sizeof(port)-1; ++i) {
                        port[i] = (char)mem_read8(&g_bus, mmu_translate(cpu, cpu->x[1] + i));
                        if (!port[i]) break;
                    }
                    printf("[PROGRAM] ConnectToNamedPort: %s\n", port);
                    if (!strcmp(port, "sm:")) {
                        probe->port_return_pc = cpu->pc + 4;
                        probe->port_thread = cpu->tpidrro_el0;
                    }
                } else if (svc == 0x21) {
                    u64 tls = cpu->tpidrro_el0;
                    u32 type = mem_read32(&g_bus, mmu_translate(cpu, tls)) & 0xffff;
                    probe->ipc_return_pc = cpu->pc + 4;
                    probe->ipc_thread = tls;
                    probe->ipc_service[0] = 0;
                    if (probe->sm_handle && (u32)cpu->x[0] == probe->sm_handle && type == 0x11) { /* TIPC sm:GetService */
                        for (unsigned i = 0; i < 8; ++i)
                            probe->ipc_service[i] = (char)mem_read8(&g_bus, mmu_translate(cpu, tls + 8 + i));
                        probe->ipc_service[8] = 0;
                        printf("[PROGRAM] sm:GetService request: %s\n", probe->ipc_service);
                    } else if (trace_ipc_calls()) {
                        printf("[PROGRAM] IPC request: handle=0x%llx type=0x%x\n",
                               (unsigned long long)cpu->x[0], type);
                    }
                } else if (svc == 0x26) {
                    u32 detail = mem_read32(&g_bus, mmu_translate(cpu, cpu->x[1]));
                    printf("[PROGRAM] Break: reason=0x%llx detail=0x%x\n",
                           (unsigned long long)cpu->x[0], detail);
                }
            }
            if ((insn & 0xffe0001f) == 0xd4000001) {
                u32 svc = (insn >> 5) & 0xffff;
                u32 handle = (u32)cpu->x[0];
                const u32 lm_handle = 0xffff1000u, logger_handle = 0xffff1001u, applet_handle = 0xffff1002u, time_handle = 0xffff1003u, fs_handle = 0xffff1004u, nv_handle = 0xffff1005u, vi_handle = 0xffff1006u, display_handle = 0xffff1007u, binder_handle = 0xffff1008u, system_display_handle = 0xffff1009u, nssu_handle = 0xffff100au, nsvm_handle = 0xffff100bu, nsam_handle = 0xffff100cu, setsys_handle = 0xffff100du, set_handle = 0xffff100eu, font_handle = 0xffff100fu, fatal_handle = 0xffff1010u;
                u8 ipc[256] = {0};
                const u32 ldn_manager = 0xffff101cu, ldn_monitor = 0xffff101du;
                const u32 lp2p_manager = 0xffff101eu, lp2p_monitor = 0xffff101fu;
                if (svc == 0x16 && handle && handle == probe->launchable_reader) {
                    /* This keeper belongs to the self controller and is shared by its clients. */
                    trace_finish(cpu,probe);
                    return true;
                }
                if ((svc == 0x21 || svc == 0x16) && trace_service_step(probe, cpu, svc)) return true;
                const u32 psm_handle = 0xffff1020u, psm_session = 0xffff1021u;
                /* psm (power state): full battery on a connected charger. */
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu,0) == 0x11 &&
                    tls32(cpu,8) == 0x6d7370 && tls32(cpu,12) == 0) {
                    put32(ipc,0x11); put32(ipc+4,0x80000001u); put32(ipc+8,0x20); put32(ipc+12,psm_handle);
                    if (!write_tls(cpu,ipc)) return false;
                    printf("[HLE] Opened psm service\n");
                    probe->ipc_return_pc = 0; cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++;
                    return true;
                }
                if (svc == 0x21 && (handle == psm_handle || handle == psm_session)) {
                    u32 type = tls32(cpu,0) & 0xffff, off = 8;
                    while (off <= 224 && tls32(cpu,off) != 0x49434653u) off += 4;
                    u32 command = off <= 224 ? tls32(cpu,off+8) : UINT32_MAX;
                    u32 token = off <= 224 ? tls32(cpu,off+12) : 0;
                    bool control = type == 5 || type == 7, request = type == 4 || type == 6;
                    bool query = control && command == 3;
                    bool server = request && handle == psm_handle, session = request && handle == psm_session;
                    bool u32_out = server && (command == 0 || command == 1 || command == 4 || command == 12 || command == 14);
                    bool f64_out = server && (command == 13 || command == 15);
                    bool open_session = server && command == 7;
                    bool charge_event = server && command == 16;
                    bool state_event = session && command == 0;
                    bool session_ack = session && command >= 1 && command <= 4;
                    u32 *ev_reader = charge_event ? &probe->psm_charge_reader : state_event ? &probe->psm_state_reader : NULL;
                    u32 *ev_writer = charge_event ? &probe->psm_charge_writer : &probe->psm_state_writer;
                    if (ev_reader && !*ev_reader && !probe->event_pending) {
                        printf("[HLE] psm %s command %u: creating event\n", server ? "server" : "session", command);
                        ipc_event_svc(probe, cpu, 0x45, token, false, ev_reader, ev_writer);
                        return true;
                    }
                    bool handled = query || u32_out || f64_out || open_session || (ev_reader && *ev_reader) ||
                                   session_ack || type == 2;
                    printf("[HLE] psm %s type %u command %u%s\n", handle == psm_handle ? "server" : "session",
                           type, command, handled ? "" : " unhandled");
                    put32(ipc+4, open_session || ev_reader ? 0x80000008u : query || u32_out ? 9 : f64_out ? 10 : 8);
                    if (open_session) { put32(ipc+8,0x20); put32(ipc+12,psm_session); }
                    if (ev_reader && *ev_reader) { put32(ipc+8,2); put32(ipc+12,*ev_reader); }
                    put32(ipc+16,0x4f434653);
                    put32(ipc+24,handled ? 0 : 0xf601);
                    put32(ipc+28,token);
                    if (query) put32(ipc+32,0x1000);
                    if (u32_out) {
                        /* 0: 100%, 1: charger type 1 (enough power), 4: charging on,
                           12: voltage state 3 (good), 14: enough power supplied. */
                        put32(ipc+32, command == 0 ? 100 : command == 12 ? 3 : 1);
                    }
                    if (f64_out) put64(ipc+32, 0x4059000000000000ULL); /* 100.0 */
                    if (!write_tls(cpu,ipc)) return false;
                    probe->ipc_return_pc = 0; cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++;
                    return true;
                }
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu,0) == 0x11 &&
                    ((tls32(cpu,8) == 0x3a6e646c && tls32(cpu,12) == 0x6d) ||
                     (tls32(cpu,8) == 0x7032706c && tls32(cpu,12) == 0x6d3a))) {
                    put32(ipc,0x11);
                    put32(ipc+4,0x80000001u);
                    put32(ipc+8,0x20);
                    put32(ipc+12,tls32(cpu,8) == 0x3a6e646c ? ldn_manager : lp2p_manager);
                    if (!write_tls(cpu,ipc)) return false;
                    probe->ipc_return_pc = 0;
                    cpu->x[0] = 0;
                    cpu->pc += 4;
                    cpu->cycle_count++;
                    return true;
                }
                if (svc == 0x21 && (handle == ldn_manager || handle == ldn_monitor || handle == lp2p_manager || handle == lp2p_monitor)) {
                    u32 type = tls32(cpu,0) & 0xffff, off = 8;
                    while (off <= 224 && tls32(cpu,off) != 0x49434653u) off += 4;
                    u32 command = off <= 224 ? tls32(cpu,off+8) : UINT32_MAX;
                    bool query = (type == 5 || type == 7) && command == 3;
                    bool request = type == 4 || type == 6;
                    bool create = request && (handle == ldn_manager || handle == lp2p_manager) && command == 0;
                    bool init = request && ((handle == ldn_monitor && (command == 100 || command == 101)) ||
                                            (handle == lp2p_monitor && command == 0));
                    bool state = request && ((handle == ldn_monitor && command == 0) ||
                                             (handle == lp2p_monitor && command == 320));
                    bool handled = query || create || init || state || type == 2;
                    printf("[HLE] %s handle=0x%x command=%u%s\n",
                           handle == ldn_manager || handle == ldn_monitor ? "ldn:m" : "lp2p:m",
                           handle,command,handled ? "" : " unhandled");
                    put32(ipc+4,create ? 0x80000008u : query || state ? 9 : 8);
                    if (create) { put32(ipc+8,0x20); put32(ipc+12,handle == ldn_manager ? ldn_monitor : lp2p_monitor); }
                    put32(ipc+16,0x4f434653);
                    put32(ipc+24,handled ? 0 : 0xf601);
                    if (off <= 224) put32(ipc+28,tls32(cpu,off+12));
                    if (query) put32(ipc+32,0x1000);
                    /* The emulator has no active local wireless network. */
                    if (state) put32(ipc+32,0);
                    if (!write_tls(cpu,ipc)) return false;
                    probe->ipc_return_pc = 0;
                    cpu->x[0] = 0;
                    cpu->pc += 4;
                    cpu->cycle_count++;
                    return true;
                }
                const u32 lbl_handle = 0xffff101bu;
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu,0) == 0x11 &&
                    tls32(cpu,8) == 0x6c626c && tls32(cpu,12) == 0) {
                    put32(ipc,0x11);
                    put32(ipc+4,0x80000001u);
                    put32(ipc+8,0x20);
                    put32(ipc+12,lbl_handle);
                    if (!write_tls(cpu,ipc)) return false;
                    probe->ipc_return_pc = 0;
                    cpu->x[0] = 0;
                    cpu->pc += 4;
                    cpu->cycle_count++;
                    return true;
                }
                if (svc == 0x21 && handle == lbl_handle) {
                    u32 type = tls32(cpu,0) & 0xffff, off = 8;
                    while (off <= 224 && tls32(cpu,off) != 0x49434653u) off += 4;
                    u32 cmd = off <= 224 ? tls32(cpu,off+8) : UINT32_MAX;
                    u32 token = off <= 224 ? tls32(cpu,off+12) : 0;
                    bool handled = type == 2, has_value = false;
                    u32 value = 0;
                    if ((type == 5 || type == 7) && cmd == 3) {
                        handled = has_value = true;
                        value = 0x1000;
                    }
                    if ((type == 4 || type == 6) && cmd >= 1 && cmd <= 14) {
                        handled = true;
                        switch (cmd) {
                        case 1: break; /* Settings are already loaded. */
                        case 2: {
                            u32 bits = tls32(cpu,off+16);
                            if (bits <= 0x3f800000u) probe->brightness = bits;
                            else handled = false;
                            break;
                        }
                        case 3: value = probe->brightness; has_value = true; break;
                        case 4: probe->applied_brightness = probe->brightness; break;
                        case 5: value = probe->applied_brightness; has_value = true; break;
                        case 6: case 7: probe->backlight_on = cmd == 6; break;
                        case 8: value = probe->backlight_on; has_value = true; break;
                        case 9: case 10: probe->backlight_dimming = cmd == 9; break;
                        case 11: value = probe->backlight_dimming; has_value = true; break;
                        case 12: case 13: probe->backlight_auto = cmd == 12; break;
                        case 14: value = probe->backlight_auto; has_value = true; break;
                        }
                    }
                    printf("[HLE] lbl type=%u cmd=%u%s\n",type,cmd,handled ? "" : " unhandled");
                    put32(ipc+4,has_value ? 9 : 8);
                    put32(ipc+16,0x4f434653);
                    put32(ipc+24,handled ? 0 : 0xf601);
                    put32(ipc+28,token);
                    if (has_value) put32(ipc+32,value);
                    if (!write_tls(cpu,ipc)) return false;
                    probe->ipc_return_pc = 0;
                    cpu->x[0] = 0;
                    cpu->pc += 4;
                    cpu->cycle_count++;
                    return true;
                }
                const u32 nfc_manager = 0xffff1019u, nfc_interface = 0xffff101au;
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu,0) == 0x11 &&
                    tls32(cpu,8) == 0x3a63666e && tls32(cpu,12) == 0x737973) {
                    put32(ipc,0x11);
                    put32(ipc+4,0x80000001u);
                    put32(ipc+8,0x20);
                    put32(ipc+12,nfc_manager);
                    if (!write_tls(cpu,ipc)) return false;
                    probe->ipc_return_pc = 0;
                    cpu->x[0] = 0;
                    cpu->pc += 4;
                    cpu->cycle_count++;
                    return true;
                }
                if (svc == 0x21 && (handle == nfc_manager || handle == nfc_interface)) {
                    u32 type = tls32(cpu,0) & 0xffff, off = 8;
                    while (off <= 224 && tls32(cpu,off) != 0x49434653u) off += 4;
                    u32 cmd = off <= 224 ? tls32(cpu,off+8) : UINT32_MAX;
                    u32 token = off <= 224 ? tls32(cpu,off+12) : 0;
                    bool ctrl = type == 5 || type == 7;
                    bool domain = probe->nfc_domain && handle == nfc_manager && !ctrl && type != 2;
                    u32 object = domain ? (off >= 24 && off <= 224 ? tls32(cpu,off-12) : tls32(cpu,20))
                                        : handle == nfc_manager ? 1 : 2;
                    bool convert = ctrl && cmd == 0 && object == 1;
                    bool query = ctrl && cmd == 3;
                    bool clone = ctrl && (cmd == 2 || cmd == 4);
                    bool request = (type == 4 || type == 6) && off <= 224;
                    bool create = request && object == 1 && cmd == 0;
                    bool init = request && object == 2 && (cmd == 400 || cmd == 401);
                    bool value = request && object == 2 && (cmd == 402 || cmd == 403 || cmd == 404);
                    bool event = request && object == 2 && cmd == 407;
                    if (event && !probe->nfc_event_reader && !probe->event_pending) {
                        ipc_event_svc(probe,cpu,0x45,token,domain,&probe->nfc_event_reader,&probe->nfc_event_writer);
                        return true;
                    }
                    event = event && probe->nfc_event_reader;
                    if (convert) probe->nfc_domain = true;
                    if (init) probe->nfc_initialized = cmd == 400;
                    bool handled = convert || query || clone || create || init || value || event || type == 2 ||
                                   (domain && off > 224 && (tls32(cpu,16) & 0xff) == 2);
                    u32 reply = domain ? 32 : 16;
                    put32(ipc+4,event ? (domain ? 0x8000000cu : 0x80000008u) :
                                  clone || (create && !domain) ? 0x80000008u :
                                  (domain ? 12 : 8) + (query || convert || value || create));
                    if (event || clone || (create && !domain)) {
                        put32(ipc+8,event ? 2 : 0x20);
                        put32(ipc+12,event ? probe->nfc_event_reader : clone ? handle : nfc_interface);
                    }
                    if (create && domain) { put32(ipc+16,1); put32(ipc+48,2); }
                    put32(ipc+reply,0x4f434653);
                    put32(ipc+reply+8,handled ? 0 : 0xf601);
                    put32(ipc+reply+12,token);
                    if (convert) put32(ipc+reply+16,1);
                    if (query) put32(ipc+reply+16,0x1000);
                    if (value && cmd == 402) put32(ipc+reply+16,probe->nfc_initialized);
                    printf("[HLE] nfc:sys object=%u cmd=%u%s\n",object,cmd,handled ? "" : " unhandled");
                    if (!write_tls(cpu,ipc)) return false;
                    probe->ipc_return_pc = 0;
                    cpu->x[0] = 0;
                    cpu->pc += 4;
                    cpu->cycle_count++;
                    return true;
                }
                const u32 audio_manager = 0xffff1014u, audio_renderer = 0xffff1015u, audio_device = 0xffff1016u;
                const u32 output_manager = 0xffff1017u, audio_output = 0xffff1018u;
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu,0) == 0x11 &&
                    ((tls32(cpu,8) == 0x72647561 && tls32(cpu,12) == 0x753a6e65) ||
                     (tls32(cpu,8) == 0x6f647561 && tls32(cpu,12) == 0x753a7475))) {
                    put32(ipc,0x11);
                    put32(ipc+4,0x80000001u);
                    put32(ipc+8,0x20);
                    put32(ipc+12,tls32(cpu,8) == 0x72647561 ? audio_manager : output_manager);
                    if (!write_tls(cpu,ipc)) return false;
                    probe->ipc_return_pc = 0;
                    cpu->x[0] = 0;
                    cpu->pc += 4;
                    cpu->cycle_count++;
                    return true;
                }
                if (svc == 0x21 && (handle == audio_manager || handle == audio_renderer || handle == audio_device || handle == output_manager || handle == audio_output)) {
                    u32 type = tls32(cpu,0) & 0xffff, off = 8;
                    while (off <= 224 && tls32(cpu,off) != 0x49434653u) off += 4;
                    u32 cmd = off <= 224 ? tls32(cpu,off+8) : UINT32_MAX;
                    bool request = type == 4 || type == 6;
                    bool query = (type == 5 || type == 7) && cmd == 3;
                    if (handle == output_manager || handle == audio_output) {
                        bool manager = handle == output_manager;
                        bool list = request && manager && (cmd == 0 || cmd == 2);
                        bool open = request && manager && (cmd == 1 || cmd == 3);
                        if (list || open) {
                            NvStaticBuffer out;
                            u8 name[256] = "DeviceOut";
                            bool valid = ipc_first_output(cpu,&out) && out.size >= sizeof(name);
                            if (valid && open) {
                                NvStaticBuffer in;
                                u8 requested[256];
                                valid = ipc_first_input(cpu,&in) && in.size >= sizeof(requested) &&
                                        guest_copy(cpu,in.address,requested,sizeof(requested),false) &&
                                        (!requested[0] || !memcmp(name,requested,10));
                            }
                            if (!valid || !guest_copy(cpu,out.address,name,sizeof(name),true)) list = open = false;
                        }
                        bool state = request && !manager && cmd == 0;
                        bool toggle = request && !manager && (cmd == 1 || cmd == 2);
                        bool event = request && !manager && cmd == 4;
                        u32 token = off <= 224 ? tls32(cpu,off+12) : 0;
                        if (event && !probe->output_event_reader && !probe->event_pending) {
                            ipc_event_svc(probe,cpu,0x45,token,false,
                                          &probe->output_event_reader,&probe->output_event_writer);
                            return true;
                        }
                        event = event && probe->output_event_reader;
                        bool append = request && !manager && (cmd == 3 || cmd == 7);
                        if (append) {
                            NvStaticBuffer in;
                            u8 desc[40];
                            u64 tag = (u64)tls32(cpu,off+16) | (u64)tls32(cpu,off+20) << 32;
                            append = tag && ipc_first_input(cpu,&in) && in.size >= sizeof(desc) &&
                                     guest_copy(cpu,in.address,desc,sizeof(desc),false) &&
                                     probe->output_released_count < 32;
                            u64 bytes = append ? get64(desc+24) : 0;
                            u64 offset = append ? get64(desc+32) : 0;
                            u64 capacity = append ? get64(desc+16) : 0;
                            append = append && bytes && bytes <= 48000*4 && !(bytes & 3) &&
                                     offset <= capacity && bytes <= capacity-offset;
                            if (append) {
                                u32 i = probe->output_released_count++;
                                u64 start = cpu->system_counter;
                                if (i && probe->output_released[i-1].ready_tick > start)
                                    start = probe->output_released[i-1].ready_tick;
                                probe->output_released[i].tag = tag;
                                /* 19.2 MHz guest clock, stereo PCM16 at 48 kHz. */
                                probe->output_released[i].ready_tick = start + bytes*100;
                                if (probe->output_event_writer && !probe->event_pending) {
                                    ipc_event_svc(probe,cpu,0x11,token,false,NULL,&probe->output_event_writer);
                                    return true;
                                }
                            }
                        }
                        bool released = request && !manager && (cmd == 5 || cmd == 8);
                        u32 count = 0;
                        if (released) {
                            NvStaticBuffer out;
                            released = ipc_first_output(cpu,&out) && out.size >= 8;
                            if (released) {
                                while (count < probe->output_released_count && count < out.size/8 &&
                                       probe->output_released[count].ready_tick <= cpu->system_counter)
                                    ++count;
                                if (!count && probe->output_released_count && !probe->guest_sleep_pc) {
                                    u64 ticks = probe->output_released[0].ready_tick - cpu->system_counter;
                                    sleep_guest_until(probe,cpu,ticks);
                                    return true;
                                }
                                u8 tags[32*8];
                                for (u32 i = 0; i < count; ++i)
                                    put64(tags + i*8, probe->output_released[i].tag);
                                released = guest_copy(cpu,out.address,tags,count*8,true);
                                if (released) {
                                    probe->output_released_count -= count;
                                    memmove(probe->output_released,probe->output_released+count,
                                            probe->output_released_count*sizeof(probe->output_released[0]));
                                }
                            }
                        }
                        if (open) {
                            probe->output_started = false;
                            probe->output_released_count = 0;
                        }
                        if (toggle) probe->output_started = cmd == 1;
                        bool handled = query || type == 2 || list || open || toggle || state || event || append || released;
                        printf("[HLE] audout:u handle=0x%x type=%u command=%u%s\n",handle,type,cmd,handled ? "" : " unhandled");
                        put32(ipc+4,open ? 0x8000000cu : event ? 0x80000008u :
                                    query || list || state || released ? 9 : 8);
                        if (open) {
                            put32(ipc+8,0x20);
                            put32(ipc+12,audio_output);
                            put32(ipc+32,48000);
                            put32(ipc+36,2);
                            put32(ipc+40,2); /* PCM16 */
                            put32(ipc+44,1); /* stopped */
                        }
                        if (event) { put32(ipc+8,2); put32(ipc+12,probe->output_event_reader); }
                        put32(ipc+16,0x4f434653);
                        put32(ipc+24,handled ? 0 : 0xf601);
                        put32(ipc+28,token);
                        if (query) put32(ipc+32,0x1000);
                        if (list) put32(ipc+32,1);
                        if (state) put32(ipc+32,probe->output_started ? 0 : 1);
                        if (released) put32(ipc+32,count);
                        if (!write_tls(cpu,ipc)) return false;
                        probe->ipc_return_pc = 0;
                        cpu->x[0] = 0;
                        cpu->pc += 4;
                        cpu->cycle_count++;
                        return true;
                    }
                    bool sizing = request && handle == audio_manager && cmd == 1;
                    bool open = request && handle == audio_manager && cmd == 0;
                    bool open_device = request && handle == audio_manager && (cmd == 2 || cmd == 4);
                    bool device = request && handle == audio_device;
                    bool list = device && (cmd == 0 || cmd == 6);
                    bool active_name = device && (cmd == 3 || cmd == 10);
                    if (list || active_name) {
                        NvStaticBuffer out;
                        u8 name[256] = "AudioBuiltInSpeakerOutput";
                        bool copied = ipc_first_output(cpu, &out) && out.size >= sizeof(name) &&
                                      guest_copy(cpu, out.address, name, sizeof(name), true);
                        if (!copied) list = active_name = false;
                    }
                    bool volume_set = device && (cmd == 1 || cmd == 7);
                    bool volume_get = device && (cmd == 2 || cmd == 8);
                    if (volume_set || volume_get) {
                        NvStaticBuffer in;
                        char name[256];
                        bool valid = ipc_first_input(cpu, &in) && in.size >= sizeof(name) &&
                                     guest_copy(cpu, in.address, (u8 *)name, sizeof(name), false) &&
                                     !strncmp(name, "AudioBuiltInSpeakerOutput", sizeof(name));
                        if (!valid) volume_set = volume_get = false;
                        if (volume_set) probe->speaker_volume_bits = tls32(cpu,off+16);
                    }
                    bool channels = device && cmd == 5;
                    bool property = request && handle == audio_renderer && cmd <= 3;
                    bool control_audio = request && handle == audio_renderer && (cmd == 5 || cmd == 6);
                    bool audren_update = request && handle == audio_renderer && cmd == 4;
                    if (audren_update) {
                        /* RequestUpdate mirrors the input's element counts. The
                           silent renderer advances voice timing without mixing. Output sizes (rev 10): errorInfo 0xB0 fixed,
                           memory pools 0x10/pool, voices 0x10/voice, effects 0x10/effect, perf/renderInfo
                           0x10; sinks absorb the remainder so the total matches the guest's output buffer. */
                        NvStaticBuffer in = {0}, out = {0};
                        if (!ipc_mapped_output(cpu, 0, &out)) ipc_first_output(cpu, &out);
                        fs_mapped_input(cpu, 0, &in);
                        u32 rev = in.address ? mem_read32(&g_bus, mmu_translate(cpu, in.address)) : 0x40564552u;
                        u32 behavior_sz = in.size >= 0x40 ? mem_read32(&g_bus, mmu_translate(cpu, in.address + 4)) : 0;
                        u32 mem_sz = in.address ? mem_read32(&g_bus, mmu_translate(cpu, in.address + 0x08)) : 0;
                        u32 voice_sz = in.address ? mem_read32(&g_bus, mmu_translate(cpu, in.address + 0x0c)) : 0;
                        u32 vres_sz = in.address ? mem_read32(&g_bus, mmu_translate(cpu, in.address + 0x10)) : 0;
                        u32 eff_sz = in.address ? mem_read32(&g_bus, mmu_translate(cpu, in.address + 0x14)) : 0;
                        u32 perf_sz = in.address ? mem_read32(&g_bus, mmu_translate(cpu, in.address + 0x20)) : 0x10;
                        u32 pools_out = (mem_sz / 0x20) * 0x10;
                        u32 voices_out = (vres_sz / 0x70) * 0x10;
                        u32 effects_out = (eff_sz / 0xc0) * 0x10;
                        u32 render_out = 0x10;
                        u64 fixed = 0x40ULL + 0xB0 + pools_out + voices_out + effects_out + perf_sz + render_out;
                        u32 sinks_out = out.size > fixed ? out.size - fixed : 0;
                        if (out.address && out.size >= fixed && out.size <= 0x4000) {
                            u8 buf[0x4000] = {0};
                            /* Output header shares the input UpdateDataHeader offsets; sections with no
                               output (voice resources, mixes) stay zero. */
                            put32(buf+0x00, rev);           /* revision */
                            put32(buf+0x04, 0xB0);          /* errorInfo / behavior */
                            put32(buf+0x08, pools_out);     /* memory pools */
                            put32(buf+0x0c, voices_out);    /* voices */
                            put32(buf+0x14, effects_out);   /* effects */
                            put32(buf+0x1c, sinks_out);     /* sinks */
                            put32(buf+0x20, perf_sz);       /* performance manager */
                            put32(buf+0x28, render_out);    /* render info */
                            put32(buf+0x3c, out.size);      /* total size */
                            /* Pool statuses are the first output section. A
                               silent renderer can still acknowledge mapped
                               pools so guest audio initialization can finish. */
                            u64 pool_offset = 0x40ULL + behavior_sz;
                            if (pool_offset <= in.size && mem_sz <= in.size - pool_offset) {
                                for (u32 i = 0; i < pools_out / 0x10; ++i) {
                                    u8 pool[0x20];
                                    if (!guest_copy(cpu, in.address + pool_offset + i * sizeof(pool),
                                                    pool, sizeof(pool), false)) break;
                                    u32 state = get32(pool + 0x10);
                                    if (state == 2) {
                                        put32(buf + 0x40 + i * 0x10, 3); /* Detached */
                                    } else if (state == 4) {
                                        u64 address = get64(pool), size = get64(pool + 8);
                                        if (address && size && size - 1 <= UINT64_MAX - address &&
                                            mem_get_ptr(&g_bus, mmu_translate(cpu, address)) &&
                                            mem_get_ptr(&g_bus, mmu_translate(cpu, address + size - 1))) {
                                            put32(buf + 0x40 + i * 0x10, 5); /* Attached */
                                            printf("[HLE] Audio renderer attached pool %u\n", i);
                                        }
                                    }
                                }
                            }
                            update_silent_voices(probe,cpu,in,pool_offset+mem_sz+vres_sz,
                                                 voice_sz,buf+0x40+pools_out,voices_out/0x10);
                            if (probe->audio_started && probe->audio_rate && probe->audio_samples) {
                                u64 ticks_per_frame = 19200000ULL * probe->audio_samples / probe->audio_rate;
                                u64 frames = (cpu->system_counter - probe->audio_start_tick) / ticks_per_frame;
                                put64(buf + out.size - render_out, frames);
                            }
                            audren_update = guest_copy(cpu, out.address, buf, out.size, true);
                            if (trace_ipc_calls())
                                printf("[HLE] audren:u RequestUpdate rev=0x%x out=0x%x (pools 0x%x voices 0x%x sinks 0x%x)\n",
                                   rev, out.size, pools_out, voices_out, sinks_out);
                        } else { audren_update = false; printf("[HLE] audren:u RequestUpdate: bad output buffer 0x%x\n", out.size); }
                    }
                    /* The silent renderer signals this event on its update cadence. */
                    if (request && handle == audio_renderer && cmd == 7) {
                        if (!probe->audren_event_reader && !probe->event_pending) {
                            printf("[HLE] audren:u QuerySystemEvent: creating event\n");
                            ipc_event_svc(probe, cpu, 0x45, off <= 224 ? tls32(cpu,off+12) : 0, false,
                                          &probe->audren_event_reader, &probe->audren_event_writer);
                            return true;
                        }
                        if (probe->audren_event_reader) {
                            put32(ipc+4, 0x80000008u); put32(ipc+8, 2); put32(ipc+12, probe->audren_event_reader);
                            put32(ipc+16, 0x4f434653); put32(ipc+24, 0); put32(ipc+28, off <= 224 ? tls32(cpu,off+12) : 0);
                            printf("[HLE] audren:u QuerySystemEvent\n");
                            if (!write_tls(cpu, ipc)) return false;
                            probe->ipc_return_pc = 0; cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                        }
                    }
                    if (sizing || open) {
                        u32 rate = tls32(cpu,off+16), samples = tls32(cpu,off+20);
                        if ((rate != 48000 && rate != 32000) || samples == 0 || samples > 1024) {
                            sizing = open = false;
                        } else if (open) {
                            probe->audio_rate = rate;
                            probe->audio_samples = samples;
                            probe->audio_mix_buffers = tls32(cpu,off+24);
                            probe->audio_started = false;
                        }
                    }
                    if (control_audio) {
                        if (cmd == 5 && !probe->audio_started)
                            probe->audio_start_tick = cpu->system_counter;
                        probe->audio_started = cmd == 5;
                    }
                    bool handled = query || sizing || open || open_device || list || active_name || volume_set || volume_get || channels || property || control_audio || audren_update || type == 2;
                    printf("[HLE] audren:u handle=0x%x type=%u command=%u%s\n",handle,type,cmd,handled ? "" : " unhandled");
                    put32(ipc+4,open || open_device ? 0x80000008u : sizing ? 10 : query || property || channels || list || volume_get ? 9 : 8);
                    if (open || open_device) { put32(ipc+8,0x20); put32(ipc+12,open_device ? audio_device : audio_renderer); }
                    if (volume_get) put32(ipc+32,probe->speaker_volume_bits);
                    if (channels) put32(ipc+32,2);
                    if (list) put32(ipc+32,1);
                    put32(ipc+16,0x4f434653);
                    put32(ipc+24,handled ? 0 : 0xf601);
                    put32(ipc+28,off <= 224 ? tls32(cpu,off+12) : 0);
                    if (query) put32(ipc+32,0x1000);
                    /* The host's silent renderer requires one guest transfer-memory page. */
                    if (sizing) put64(ipc+32,0x1000);
                    if (property) {
                        u32 values[] = {probe->audio_rate,probe->audio_samples,probe->audio_mix_buffers,
                                        probe->audio_started ? 0u : 1u};
                        put32(ipc+32,values[cmd]);
                    }
                    if (!write_tls(cpu,ipc)) return false;
                    probe->ipc_return_pc = 0;
                    cpu->x[0] = 0;
                    cpu->pc += 4;
                    cpu->cycle_count++;
                    return true;
                }
                const u32 hid_handle = 0xffff1011u, hid_resource = 0xffff1012u, hid_system = 0xffff1013u;
                const u32 hid_vibration_list = 0xffff1022u;
                if (svc == 0x16 && handle == hid_vibration_list) {
                    trace_finish(cpu, probe);
                    return true;
                }
                if (svc == 0x16 && ((handle == hid_handle && probe->hid_service_open) ||
                                    (handle == hid_resource && probe->hid_resource_open))) {
                    if (handle == hid_handle) probe->hid_service_open = false;
                    else probe->hid_resource_open = false;
                    cpu->x[0] = 0;
                    cpu->pc += 4;
                    cpu->cycle_count++;
                    return true;
                }
                if (svc == 0x16 && handle == probe->hid_shared_handle) probe->hid_shared_handle = 0;
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu, 0) == 0x11 &&
                    ((tls32(cpu, 8) == 0x646968 && tls32(cpu, 12) == 0) ||
                     (tls32(cpu, 8) == 0x3a646968 && tls32(cpu, 12) == 0x737973))) {
                    bool system = tls32(cpu, 8) == 0x3a646968;
                    put32(ipc, 0x11);
                    put32(ipc+4, 0x80000001u);
                    put32(ipc+8, 0x20);
                    if (!system) probe->hid_service_open = true;
                    put32(ipc+12, system ? hid_system : hid_handle);
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0;
                    cpu->x[0] = 0;
                    cpu->pc += 4;
                    cpu->cycle_count++;
                    return true;
                }
                if (svc == 0x21 && (handle == hid_handle || handle == hid_resource || handle == hid_system || handle == hid_vibration_list)) {
                    u32 type = tls32(cpu, 0) & 0xffff, sfci = 0;
                    for (u32 off = 8; off <= 224; off += 4) {
                        if (tls32(cpu, off) == 0x49434653u) { sfci = off; break; }
                    }
                    u32 cmd = sfci ? tls32(cpu, sfci+8) : UINT32_MAX;
                    u32 token = sfci ? tls32(cpu, sfci+12) : 0;
                    bool query = (type == 5 || type == 7) && cmd == 3;
                    bool create = (type == 4 || type == 6) && cmd == 0 && handle == hid_handle;
                    bool memory = (type == 4 || type == 6) && cmd == 0 && handle == hid_resource;
                    if (memory && !probe->hid_shared_handle && !probe->event_pending) {
                        probe->event_pending = true;
                        probe->event_hid = true;
                        probe->event_vi = true;
                        probe->event_nv = probe->event_binder = false;
                        probe->event_pc = cpu->pc;
                        probe->event_thread = cpu->tpidrro_el0;
                        probe->event_token = token;
                        probe->event_pstate = cpu->pstate;
                        memcpy(probe->event_regs, cpu->x, sizeof(probe->event_regs));
                        memcpy(probe->event_vectors, cpu->v, sizeof(probe->event_vectors));
                        cpu->x[0] = 0;
                        cpu->x[1] = 0x40000;
                        cpu->x[2] = cpu->x[3] = 1;
                        probe->injected_svc = 0x50;
                        probe->event_gate_bypassed = false;
                        cpu_inject_svc(cpu, 0x50);
                        return true;
                    }
                    /* hid event getters (helper 0x8247b80: pid + u64 in, one copy handle out, verified on
                       hid:sys 751). One real kernel event per command, created on first request. */
                    {
                        static u32 hid_ev_cmd[16], hid_ev_reader[16], hid_ev_writer[16]; static u32 hid_ev_count;
                        u64 hret = (cpu->x[29] && !(cpu->x[29] & 7)) ? mem_read64(&g_bus, mmu_translate(cpu, cpu->x[29] + 8)) : 0;
                        if ((type == 4 || type == 6) && hret == 0x8247b80) {
                            u32 e = 0;
                            while (e < hid_ev_count && hid_ev_cmd[e] != cmd) e++;
                            if (e == hid_ev_count && hid_ev_count < 16) { hid_ev_cmd[e] = cmd; hid_ev_count++; }
                            if (e < 16 && !hid_ev_reader[e] && !probe->event_pending) {
                                printf("[HLE] hid handle=0x%x command=%u: creating event\n", handle, cmd);
                                ipc_event_svc(probe, cpu, 0x45, token, false, &hid_ev_reader[e], &hid_ev_writer[e]);
                                return true;
                            }
                            if (e < 16 && hid_ev_reader[e]) {
                                put32(ipc+4, 0x80000008u); put32(ipc+8, 2); put32(ipc+12, hid_ev_reader[e]);
                                put32(ipc+16, 0x4f434653); put32(ipc+24, 0); put32(ipc+28, token);
                                printf("[HLE] hid handle=0x%x command=%u (event)\n", handle, cmd);
                                if (!write_tls(cpu, ipc)) return false;
                                probe->ipc_return_pc = 0; cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++;
                                return true;
                            }
                        }
                    }
                    bool shared = memory && probe->hid_shared_handle;
                    bool npad = handle == hid_handle && (type == 4 || type == 6) &&
                                (cmd == 103 || cmd == 104 || cmd == 109);
                    bool touch_request = handle == hid_handle && (type == 4 || type == 6);
                    bool touch_range = touch_request && cmd == 1004;
                    if (touch_range) {
                        probe->touch_width = tls32(cpu, sfci+16);
                        probe->touch_height = tls32(cpu, sfci+20);
                        printf("[HLE] Touchscreen configured for %ux%u\n", probe->touch_width, probe->touch_height);
                    }
                    bool activate_touch = touch_request && cmd == 11;
                    if (activate_touch) probe->touch_active = true;
                    bool handheld_set = touch_request && cmd == 128 && tls32(cpu, sfci+24) <= 2 &&
                                        tls32(cpu, sfci+28) == 0;
                    bool handheld_get = touch_request && cmd == 129;
                    bool hold_set = touch_request && cmd == 120 &&
                                    tls32(cpu, sfci+24) <= 1 && tls32(cpu, sfci+28) == 0;
                    bool hold_get = touch_request && cmd == 121;
                    u32 npad_id = tls32(cpu, sfci+16);
                    /* The virtual Joy-Con pair already uses the dual assignment. */
                    bool dual_assignment = touch_request && cmd == 124 &&
                                           (npad_id < 8 || npad_id == 0x10 || npad_id == 0x20);
                    bool style_set = touch_request && cmd == 100;
                    bool style_get = touch_request && cmd == 101;
                    if (handheld_set) probe->npad_handheld_mode = tls32(cpu, sfci+24);
                    if (hold_set) probe->npad_joy_hold_type = tls32(cpu, sfci+24);
                    if (style_set) probe->npad_style_set = tls32(cpu, sfci+16);
                    bool vib_permitted = touch_request && cmd == 205; /* IsVibrationPermitted: true */
                    bool vib_permit = touch_request && cmd == 204;    /* PermitVibration(bool): empty */
                    bool vibration_info = touch_request && cmd == 200; /* Unknown device, no position. */
                    bool send_vibration = touch_request && (cmd == 201 || cmd == 206); /* No haptic output device. */
                    bool open_vibration = touch_request && cmd == 203;
                    bool activate_vibration = handle == hid_vibration_list && (type == 4 || type == 6) && cmd == 0;
                    bool controller_config = handheld_set || handheld_get || hold_set || hold_get ||
                                             dual_assignment || style_set || style_get;
                    bool system_request = handle == hid_system && (type == 4 || type == 6);
                    bool common_policy = system_request && cmd == 303;
                    bool enumerate_pads = system_request && cmd == 703; /* No extra unique-pad devices. */
                    bool rails_connected = system_request && cmd == 525;
                    bool hotfix_policy = system_request && cmd == 1120; /* Virtual pads have no firmware updater. */
                    bool usb_firmware_session = system_request && (cmd == 1131 || cmd == 1135);
                    bool usb_firmware_required = system_request && cmd == 1132;
                    if (common_policy) probe->npad_system_policy = true;
                    if (npad) probe->npad_active = cmd != 104;
                    if (create) probe->hid_resource_open = true;
                    bool handled = create || shared || query || npad || touch_range || activate_touch || common_policy ||
                                   enumerate_pads || rails_connected ||
                                   hotfix_policy || usb_firmware_session || usb_firmware_required ||
                                   controller_config || vib_permitted || vib_permit || open_vibration ||
                                   activate_vibration || vibration_info || send_vibration || type == 2;
                    printf("[HLE] hid handle=0x%x type=%u command=%u%s\n", handle, type, cmd, handled ? "" : " unhandled");
                    put32(ipc+4, create || shared || open_vibration ? 0x80000008u :
                                 handheld_get || hold_get || vibration_info || enumerate_pads ? 10 :
                                 query || style_get || vib_permitted || rails_connected || usb_firmware_required ? 9 : 8);
                    if (create || shared || open_vibration) {
                        put32(ipc+8, shared ? 2 : 0x20);
                        put32(ipc+12, create ? hid_resource : open_vibration ? hid_vibration_list : probe->hid_shared_handle);
                    }
                    put32(ipc+16, 0x4f434653);
                    put32(ipc+24, handled ? 0 : 0xf601);
                    put32(ipc+28, token);
                    if (query) put32(ipc+32, 0x1000);
                    if (handheld_get) put64(ipc+32, probe->npad_handheld_mode);
                    if (hold_get) put64(ipc+32, probe->npad_joy_hold_type);
                    if (style_get) put32(ipc+32, probe->npad_style_set);
                    if (vib_permitted) put32(ipc+32, 1);
                    if (rails_connected) put32(ipc+32, display_controller_attached());
                    if (get32(ipc+24) == 0xf601) {
                        /* Same verified non-domain getter helpers as set:sys: zero of the helper's width. */
                        u64 hret = (cpu->x[29] && !(cpu->x[29] & 7)) ? mem_read64(&g_bus, mmu_translate(cpu, cpu->x[29] + 8)) : 0;
                        u32 words = hret == 0x8006c94 || hret == 0x80063ec || hret == 0x8005d70 ? 1 : hret == 0x8003048 ? 2 : hret == 0x80fa2fc ? 4 : 0;
                        if (words) {
                            put32(ipc+4, 8 + words); put32(ipc+24, 0); memset(ipc+32, 0, 16);
                            printf("[HLE]   AUTO: hid command %u via helper 0x%llx -> zero (%u word%s)\n", cmd, (unsigned long long)hret, words, words > 1 ? "s" : "");
                        } else trace_print_stack(cpu);
                    }
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0;
                    cpu->x[0] = 0;
                    cpu->pc += 4;
                    cpu->cycle_count++;
                    return true;
                }
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu, 0) == 0x11 &&
                    ((tls32(cpu, 8) == 0x733a736eu && tls32(cpu, 12) == 0x75) ||
                     (tls32(cpu, 8) == 0x763a736eu && tls32(cpu, 12) == 0x6d) ||
                     (tls32(cpu, 8) == 0x613a736eu && tls32(cpu, 12) == 0x326d) ||
                     (tls32(cpu, 8) == 0x3a746573u && tls32(cpu, 12) == 0x737973) ||
                     (tls32(cpu, 8) == 0x746573u && tls32(cpu, 12) == 0) ||
                     (tls32(cpu, 8) == 0x753a6c70u && tls32(cpu, 12) == 0))) {
                    u32 which=tls32(cpu,8)==0x733a736e ? nssu_handle : tls32(cpu,8)==0x763a736e ? nsvm_handle : tls32(cpu,8)==0x613a736e ? nsam_handle : tls32(cpu,8)==0x3a746573 ? setsys_handle : tls32(cpu,8)==0x746573 ? set_handle : font_handle;
                    put32(ipc, 0x11); put32(ipc+4, 0x80000001u); put32(ipc+8, 0x20); put32(ipc+12, which);
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0; printf("[HLE] Opened %s service for tracing\n", which==nssu_handle ? "ns:su" : which==nsvm_handle ? "ns:vm" : which==nsam_handle ? "ns:am2" : which==setsys_handle ? "set:sys" : which==set_handle ? "set" : "pl:u");
                    cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && (handle == nssu_handle || handle == nsvm_handle || handle == nsam_handle || handle == setsys_handle || handle == set_handle || handle == font_handle)) {
                    u32 command=UINT32_MAX, token=0, sfci=0, type=tls32(cpu,0)&0xffff;
                    for (u32 off=8; off<=224; off+=4) if (tls32(cpu,off)==0x49434653u) {
                        command=tls32(cpu,off+8); token=tls32(cpu,off+12); sfci=off; break;
                    }
                    if (handle==font_handle && type==6 && command==4 && probe->font_data && !probe->font_shared_handle) {
                        probe->event_pending=true; probe->event_vi=true; probe->event_binder=false; probe->event_nv=false; probe->event_font=true;
                        probe->event_pc=cpu->pc; probe->event_thread=cpu->tpidrro_el0; probe->event_token=token; probe->event_pstate=cpu->pstate;
                        memcpy(probe->event_regs,cpu->x,sizeof(probe->event_regs)); memcpy(probe->event_vectors,cpu->v,sizeof(probe->event_vectors));
                        cpu->x[0]=0; cpu->x[1]=0x1100000; cpu->x[2]=1; cpu->x[3]=1;
                        probe->injected_svc=0x50; probe->event_gate_bypassed=false;
                        printf("[HLE] Creating shared font memory\n"); cpu_inject_svc(cpu,0x50); return true;
                    }
                    /* ns:su GetSystemUpdateNotificationEventForContentDelivery: a real event, never signaled
                       (no content-delivery system update is in progress). */
                    if (handle==nssu_handle && type==6 && command==9) {
                        if (!probe->nssu_event_reader && !probe->event_pending) {
                            printf("[HLE] ns:su command 9: creating system-update notification event\n");
                            ipc_event_svc(probe,cpu,0x45,token,false,&probe->nssu_event_reader,&probe->nssu_event_writer);
                            return true;
                        }
                        if (probe->nssu_event_reader) {
                            put32(ipc+4,0x80000008u); put32(ipc+8,2); put32(ipc+12,probe->nssu_event_reader);
                            put32(ipc+16,0x4f434653); put32(ipc+24,0); put32(ipc+28,token);
                            printf("[HLE] ns:su type 6 command 9\n");
                            if (!write_tls(cpu,ipc)) return false;
                            probe->ipc_return_pc=0; cpu->x[0]=0; cpu->pc+=4; cpu->cycle_count++; return true;
                        }
                    }
                    if (handle == setsys_handle && type == 6 && (command == 21 || command == 22)) {
                        /* Each EulaVersion has a version, region, clock type and two timestamps. */
                        enum { record_size = 0x30 };
                        NvStaticBuffer buffer = {0};
                        bool ok = true;
                        if (command == 21) {
                            ipc_mapped_output(cpu,0,&buffer);
                            u32 count = buffer.size / record_size;
                            if (count > probe->eula_version_count) count = probe->eula_version_count;
                            if (count) ok = guest_copy(cpu,buffer.address,probe->eula_versions,count*record_size,true);
                            put32(ipc+32,probe->eula_version_count);
                        } else {
                            ipc_first_input(cpu,&buffer);
                            ok = buffer.size % record_size == 0;
                            u8 *versions = ok && buffer.size ? malloc(buffer.size) : NULL;
                            if (buffer.size) ok = versions && guest_copy(cpu,buffer.address,versions,buffer.size,false);
                            if (ok) {
                                free(probe->eula_versions);
                                probe->eula_versions = versions;
                                probe->eula_version_count = buffer.size / record_size;
                            } else free(versions);
                        }
                        put32(ipc+4,command == 21 ? 9 : 8);
                        put32(ipc+16,0x4f434653);
                        put32(ipc+24,ok ? 0 : 0xf601);
                        put32(ipc+28,token);
                        if (!write_tls(cpu,ipc)) return false;
                        probe->ipc_return_pc=0; cpu->x[0]=0; cpu->pc+=4; cpu->cycle_count++;
                        return true;
                    }
                    if (type == 6 && ((handle == setsys_handle && (command == 77 || command == 78)) ||
                                      (handle == set_handle && command == 11))) {
                        NvStaticBuffer buffer;
                        size_t size = sizeof(probe->device_nickname);
                        u8 nickname[sizeof(probe->device_nickname)];
                        bool ok;
                        if (command == 78) {
                            ok = ipc_first_input(cpu,&buffer) && buffer.size >= size &&
                                 guest_copy(cpu,buffer.address,nickname,size,false) &&
                                 memchr(nickname,0,size);
                            if (ok) memcpy(probe->device_nickname,nickname,size);
                        } else {
                            ok = ipc_mapped_output(cpu,0,&buffer) && buffer.size >= size &&
                                 guest_copy(cpu,buffer.address,probe->device_nickname,size,true);
                        }
                        put32(ipc+4,8);
                        put32(ipc+16,0x4f434653);
                        put32(ipc+24,ok ? 0 : 0xf601);
                        put32(ipc+28,token);
                        if (!write_tls(cpu,ipc)) return false;
                        trace_finish(cpu,probe);
                        return true;
                    }
                    if (handle == setsys_handle && type == 6 && (command == 71 || command == 72)) {
                        /* SleepSettings consists of flags, handheld timeout and console timeout. */
                        for (unsigned i = 0; i < 3; ++i) {
                            if (command == 72) probe->sleep_settings[i] = tls32(cpu, sfci + 16 + 4*i);
                            else put32(ipc + 32 + 4*i, probe->sleep_settings[i]);
                        }
                        put32(ipc+4, command == 71 ? 11 : 8);
                        put32(ipc+16, 0x4f434653);
                        put32(ipc+28, token);
                        if (!write_tls(cpu,ipc)) return false;
                        trace_finish(cpu,probe);
                        return true;
                    }
                    if (handle == setsys_handle && type == 6 && (command == 0 || command == 57 || command == 136 || command == 137)) {
                        bool valid = true;
                        if (command == 57) {
                            u32 region = tls32(cpu,sfci+16);
                            valid = region <= 5;
                            if (valid) probe->region_code = region;
                        } else if (command == 137) {
                            probe->keyboard_layout = tls32(cpu,sfci+16);
                        } else if (command == 136) {
                            put32(ipc+32,probe->keyboard_layout);
                        } else {
                            probe->language_code = (u64)tls32(cpu,sfci+16) | (u64)tls32(cpu,sfci+20) << 32;
                        }
                        put32(ipc+4,command == 136 ? 9 : 8);
                        put32(ipc+16,0x4f434653);
                        put32(ipc+24,valid ? 0 : 0xf601);
                        put32(ipc+28,token);
                        if (!write_tls(cpu,ipc)) return false;
                        probe->ipc_return_pc=0; cpu->x[0]=0; cpu->pc+=4; cpu->cycle_count++;
                        return true;
                    }
                    if (handle == setsys_handle && type == 6 && command == 321) {
                        /* GetDefaultAccountUserSettings returns a 64-byte record
                           with no local account preferences configured. */
                        put32(ipc+4,24);
                        put32(ipc+16,0x4f434653);
                        put32(ipc+28,token);
                        if (!write_tls(cpu,ipc)) return false;
                        trace_finish(cpu,probe);
                        return true;
                    }
                    /* set:sys fixed-size struct getters (fresh-console defaults). */
                    if (handle==setsys_handle && type==6) {
                        static const struct { u32 command, size; u32 words[8]; const char *what; } setsys_structs[] = {
                            { 79, 4, {1}, "GetProductModel: 1 (Nx)" },
                            { 63, 4, {0}, "GetPrimaryAlbumStorage: 0 (NAND)" },
                            { 17, 4, {0}, "GetAccountSettings: flags 0" },
                            { 31, 4, {0}, "GetAccountNotificationSettings(out buffer): 0 entries (no accounts)" },
                            { 29, 0x18, {0x300, 2, 9, 0, 21, 0}, "GetNotificationSettings: news+lamp, volume high, 9:00-21:00" },
                            { 62, 4, {0}, "GetDebugModeFlag: off" },
                            { 69, 4, {1}, "GetNfcEnableFlag: on" },
                            { 73, 4, {1}, "GetWirelessLanEnableFlag: on" },
                        };
                        for (size_t i = 0; i < sizeof(setsys_structs)/sizeof(setsys_structs[0]); ++i) {
                            if (setsys_structs[i].command != command) continue;
                            u32 words = setsys_structs[i].size / 4;
                            put32(ipc+4, 8 + words); put32(ipc+16,0x4f434653); put32(ipc+24,0); put32(ipc+28,token);
                            for (u32 w = 0; w < words; ++w) put32(ipc+32+4*w, setsys_structs[i].words[w]);
                            printf("[HLE] set:sys command %u (%s)\n", command, setsys_structs[i].what);
                            if (!write_tls(cpu,ipc)) return false;
                            probe->ipc_return_pc=0; cpu->x[0]=0; cpu->pc+=4; cpu->cycle_count++; return true;
                        }
                    }
                    /* ns:am2 IServiceGetterInterface (7988-7999): each returns an interface object.
                       Hand the child to the generic tracer so its commands are traced explicitly. */
                    if (handle==nsam_handle && type==6 && command>=7988 && command<=7999) {
                        static const char *const getters[12] = {
                            "ns:IDynamicRightsInterface", "ns:IReadOnlyApplicationControlDataInterface", NULL,
                            "ns:IReadOnlyApplicationRecordInterface", "ns:IECommerceInterface",
                            "ns:IApplicationVersionInterface", "ns:IFactoryResetInterface",
                            "ns:IAccountProxyInterface", "ns:IApplicationManagerInterface",
                            "ns:IDownloadTaskInterface", "ns:IContentManagementInterface", "ns:IDocumentInterface" };
                        const char *iface = getters[command-7988];
                        int c = iface ? trace_new_session(iface) : -1;
                        if (c >= 0) {
                            put32(ipc+4,0x80000008u); put32(ipc+8,0x20); put32(ipc+12,trace_sessions[c].handle);
                            put32(ipc+16,0x4f434653); put32(ipc+24,0); put32(ipc+28,token);
                            printf("[HLE] ns:am2 command %u -> %s (traced, handle 0x%x)\n", command, iface, trace_sessions[c].handle);
                            if (!write_tls(cpu,ipc)) return false;
                            probe->ipc_return_pc=0; cpu->x[0]=0; cpu->pc+=4; cpu->cycle_count++; return true;
                        }
                    }
                    bool query=(type==5 || type==7) && command==3;
                    bool initial_launch = handle == setsys_handle && type == 6 && command == 75;
                    bool update_initial_launch = handle == setsys_handle && type == 6 && command == 76 &&
                                                 sfci+16+sizeof(probe->initial_launch_settings) <= sizeof(ipc);
                    if (update_initial_launch) {
                        for (unsigned i = 0; i < sizeof(probe->initial_launch_settings); i += 4)
                            put32(probe->initial_launch_settings+i,tls32(cpu,sfci+16+i));
                    }
                    bool launch_flags = handle == setsys_handle && type == 6 && command == 126;
                    bool set_launch_flags = handle == setsys_handle && type == 6 && command == 127;
                    if (set_launch_flags) probe->applet_launch_flags = tls32(cpu,sfci+16);
                    bool get_quest_flag = handle == setsys_handle && type == 6 && command == 47;
                    /* GetHomeMenuSchemeModel (9.0.0+): u32 model, 0 = standard. */
                    bool scheme_model = handle == setsys_handle && type == 6 && command == 185;
                    bool battery_pct = handle == setsys_handle && type == 6 && command == 99; /* GetBatteryPercentageFlag: false */
                    /* Get/SetTvSettings (39/40): 0x20-byte TvSettings, held for the session.
                       Fresh-console defaults: flags CEC|BurnInReduction, resolution Auto,
                       content type Game (4), RGB Auto, CMU None, underscan 0, gamma 1.0, contrast 0.5. */
                    static u8 tv_settings[0x20]; static bool tv_init = false;
                    if (!tv_init) {
                        tv_init = true; put32(tv_settings+0x00, 0xc); put32(tv_settings+0x08, 4);
                        put32(tv_settings+0x18, 0x3f800000); put32(tv_settings+0x1c, 0x3f000000);
                    }
                    bool get_tv = handle == setsys_handle && type == 6 && command == 39;
                    bool set_tv = handle == setsys_handle && type == 6 && command == 40 && sfci+16+sizeof(tv_settings) <= sizeof(ipc);
                    if (set_tv) for (unsigned i = 0; i < sizeof(tv_settings); i += 4) put32(tv_settings+i, tls32(cpu,sfci+16+i));
                    bool get_color = handle == setsys_handle && type == 6 && command == 23;
                    bool set_color = handle == setsys_handle && type == 6 && command == 24 && tls32(cpu,sfci+16) <= 1;
                    if (set_color) probe->color_set = tls32(cpu,sfci+16);
                    bool language=handle==set_handle && type==6 && command==0;
                    bool region=handle==set_handle && type==6 && command==4;
                    bool close=type==2;
                    bool version=false;
                    bool font_list=false;
                    u32 font_type=tls32(cpu,sfci+16);
                    /* Resolve the requested SharedFontType to its offset/size within
                       the font region, covering Standard(0), the CJK fonts(1-4), and
                       NintendoExtended(5). */
                    u32 fi_offset=0; u32 fi_size=0; bool fi_have=false;
                    if (font_type==0 && probe->font_data) { fi_offset=0x1000; fi_size=(u32)probe->font_size; fi_have=true; }
                    else if (font_type==5 && probe->font_extended_data) { fi_offset=probe->font_extended_offset; fi_size=(u32)probe->font_extended_size; fi_have=true; }
                    else for (u32 i=0;i<probe->extra_font_count;i++) if (probe->extra_fonts[i].type==font_type) { fi_offset=probe->extra_fonts[i].offset; fi_size=(u32)probe->extra_fonts[i].size; fi_have=true; break; }
                    bool font_info=handle==font_handle && type==6 && command<=3 && fi_have;
                    bool font_shared=handle==font_handle && type==6 && command==4 && probe->font_shared_handle;
                    u32 font_list_count=0;
                    if (handle==font_handle && type==6 && (command==5 || command==6) && probe->font_data) {
                        NvStaticBuffer buffers[3];
                        /* Priority order: extended symbols, general font, then the CJK
                           fonts, so language-specific glyphs resolve by fallback. */
                        u32 ftypes[6], foffs[6], fsizes[6], fc=0;
                        if (probe->font_extended_data) { ftypes[fc]=5; foffs[fc]=probe->font_extended_offset; fsizes[fc]=(u32)probe->font_extended_size; fc++; }
                        ftypes[fc]=0; foffs[fc]=0x1000; fsizes[fc]=(u32)probe->font_size; fc++;
                        for (u32 i=0;i<probe->extra_font_count && fc<6;i++) { ftypes[fc]=probe->extra_fonts[i].type; foffs[fc]=probe->extra_fonts[i].offset; fsizes[fc]=(u32)probe->extra_fonts[i].size; fc++; }
                        font_list=true;
                        for (u32 i=0;i<3;i++) if (!ipc_mapped_output(cpu,i,&buffers[i]) || buffers[i].size<4*fc) font_list=false;
                        if (font_list) {
                            u8 tb[24]={0}, ob[24]={0}, sb[24]={0};
                            for (u32 i=0;i<fc;i++) { put32(tb+i*4,ftypes[i]); put32(ob+i*4,foffs[i]); put32(sb+i*4,fsizes[i]); }
                            if (!guest_copy(cpu,buffers[0].address,tb,4*fc,true)) font_list=false;
                            if (!guest_copy(cpu,buffers[1].address,ob,4*fc,true)) font_list=false;
                            if (!guest_copy(cpu,buffers[2].address,sb,4*fc,true)) font_list=false;
                        }
                        if (font_list) { font_list_count=fc; printf("[HLE] Returned %u shared font entries\n",fc); }
                    }
                    if (handle==setsys_handle && type==6 && (command==3 || command==4) && probe->has_system_version) {
                        NvStaticBuffer out;
                        version=ipc_first_output(cpu,&out) && out.size>=sizeof(probe->system_version) &&
                            guest_copy(cpu,out.address,probe->system_version,sizeof(probe->system_version),true);
                    }
                    printf("[HLE] %s type %u command %u%s\n", handle==nssu_handle ? "ns:su" : handle==nsvm_handle ? "ns:vm" : handle==nsam_handle ? "ns:am2" : handle==setsys_handle ? "set:sys" : handle==set_handle ? "set" : "pl:u", type, command, query || version || language || region || close || font_list || font_info || font_shared || get_color || set_color || get_quest_flag || scheme_model || battery_pct || launch_flags || set_launch_flags || initial_launch || update_initial_launch || get_tv || set_tv ? "" : " unhandled");
                    put32(ipc+4, font_shared ? 0x80000008u : initial_launch || get_tv ? 16 : language || font_list ? 10 : query || get_color || region || get_quest_flag || scheme_model || battery_pct || launch_flags || (font_info && command>0) ? 9 : 8); put32(ipc+16,0x4f434653);
                    if (font_shared) { put32(ipc+8,2); put32(ipc+12,probe->font_shared_handle); }
                    put32(ipc+24,query || version || language || region || close || font_list || font_info || font_shared || get_color || set_color || get_quest_flag || scheme_model || battery_pct || launch_flags || set_launch_flags || initial_launch || update_initial_launch || get_tv || set_tv ? 0 : 0xf601); put32(ipc+28,token);
                    if (query) put32(ipc+32,0x1000);
                    /* Initial HLE default until settings storage is implemented. */
                    if (get_color) put32(ipc+32,probe->color_set);
                    if (launch_flags) put32(ipc+32,probe->applet_launch_flags);
                    if (initial_launch) memcpy(ipc+32,probe->initial_launch_settings,sizeof(probe->initial_launch_settings));
                    if (get_tv) memcpy(ipc+32,tv_settings,sizeof(tv_settings));
                    if (get_quest_flag) ipc[32] = 0; /* Retail mode. */
                    if (region) put32(ipc+32,probe->region_code);
                    if (language) put64(ipc+32,probe->language_code);
                    if (font_list) { put32(ipc+32,1); put32(ipc+36,font_list_count); }
                    if (font_info && command>0) put32(ipc+32,command==1 ? 1 : command==2 ? fi_size : fi_offset);
                    if (get32(ipc+24) == 0xf601) {
                        /* Auto-answer zero through verified non-domain getter helpers (no input, one value). */
                        u64 hret = (cpu->x[29] && !(cpu->x[29] & 7)) ? mem_read64(&g_bus, mmu_translate(cpu, cpu->x[29] + 8)) : 0;
                        u32 words = hret == 0x8006c94 || hret == 0x80063ec || hret == 0x8005d70 ? 1 : hret == 0x8003048 ? 2 : hret == 0x80fa2fc ? 4 : 0;
                        if (words) {
                            put32(ipc+4, 8 + words); put32(ipc+24, 0); memset(ipc+32, 0, 16);
                            printf("[HLE]   AUTO: command %u via helper 0x%llx -> zero (%u word%s)\n", command, (unsigned long long)hret, words, words > 1 ? "s" : "");
                        } else trace_print_stack(cpu);
                    }
                    if (!write_tls(cpu,ipc)) return false;
                    probe->ipc_return_pc=0; cpu->x[0]=0; cpu->pc+=4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && handle == probe->sm_handle &&
                    tls32(cpu, 0) == 0x11 && tls32(cpu, 8) == 0x6d6c && tls32(cpu, 12) == 0) {
                    /* HLE the logging service at the IPC boundary. */
                    put32(ipc, 0x11); put32(ipc+4, 0x80000001u);
                    put32(ipc+8, 0x20); put32(ipc+12, lm_handle);
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0;
                    printf("[HLE] Opened lm logging service\n");
                    cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu, 0) == 0x11 &&
                    tls32(cpu, 8) == 0x6c707061 && tls32(cpu, 12) == 0x45417465) {
                    put32(ipc, 0x11); put32(ipc+4, 0x80000001u);
                    put32(ipc+8, 0x20); put32(ipc+12, applet_handle);
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0;
                    printf("[HLE] Opened appletAE service for tracing\n");
                    cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu, 0) == 0x11 &&
                    tls32(cpu, 8) == 0x656d6974 && tls32(cpu, 12) == 0x613a) {
                    put32(ipc, 0x11); put32(ipc+4, 0x80000001u);
                    put32(ipc+8, 0x20); put32(ipc+12, time_handle);
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0; printf("[HLE] Opened time:a service\n");
                    cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && handle == time_handle) {
                    u32 command = UINT32_MAX, token = 0, sfci_offset = 0, type = tls32(cpu, 0) & 0xffff;
                    for (u32 off = 8; off <= 224; off += 4) if (tls32(cpu, off) == 0x49434653u) {
                        command = tls32(cpu, off+8); token = tls32(cpu, off+12); sfci_offset = off; break;
                    }
                    bool control = type == 5 || type == 7;
                    bool query = control && command == 3, convert = control && command == 0;
                    bool domain = probe->time_domain && !control;
                    u32 object = domain && sfci_offset >= 16 ? tls32(cpu, sfci_offset-12) : 1;
                    if (domain && object == 1 && command == 20 && !probe->time_shared_handle) {
                        probe->event_pending = true; probe->event_vi = false; probe->event_binder = false; probe->event_nv = false; probe->event_pc = cpu->pc;
                        probe->event_thread = cpu->tpidrro_el0; probe->event_token = token;
                        probe->event_pstate = cpu->pstate;
                        memcpy(probe->event_regs, cpu->x, sizeof(probe->event_regs));
                        memcpy(probe->event_vectors, cpu->v, sizeof(probe->event_vectors));
                        cpu->x[0] = 0; cpu->x[1] = 0x1000; cpu->x[2] = 1; cpu->x[3] = 1;
                        probe->injected_svc = 0x50; probe->event_gate_bypassed = false;
                        printf("[HLE] Creating time shared memory\n");
                        cpu_inject_svc(cpu, 0x50); return true;
                    }
                    bool open_clock = domain && object == 1 && command <= 5;
                    bool current_time = domain && object >= 0x200 && object <= 0x205 && object != 0x202 && object != 0x203 && command == 0;
                    bool steady_now = domain && object == 0x202 && command == 0;
                    u8 tz_payload[0x24] = {0};
                    u32 tz_words = 0;
                    bool zone_ok = domain && object == 0x203 && sfci_offset &&
                                   time_zone_command(probe,cpu,command,sfci_offset,tz_payload,&tz_words);
                    if (steady_now) {
                        put64(tz_payload, cpu->system_counter / 19200000ULL);
                        put64(tz_payload+8, 0x5357495443484f53ULL); put64(tz_payload+16, 0x0000000000000001ULL);
                        tz_words = 6;
                    }
                    /* Remaining IStaticService / ISystemClock commands the setup clock screen uses. */
                    static s64 user_clock_offset;
                    bool static_cmd = domain && object == 1 && !zone_ok && !steady_now;
                    bool clock_obj = domain && object >= 0x200 && object <= 0x205 && object != 0x202 && object != 0x203;
                    bool misc_ok = false;
                    if (static_cmd) {
                        misc_ok = true;
                        switch (command) {
                        case 100: case 200: tz_words = 1; break;                 /* auto-correction off / accuracy insufficient: u8 0 */
                        case 101: case 50: break;                                /* setters */
                        case 102: put32(tz_payload, 2019); tz_words = 1; break;  /* GetStandardUserSystemClockInitialYear */
                        case 51: case 300:
                            put64(tz_payload, (u64)time(NULL)); tz_words = 2; break;
                        case 201:                                                /* SteadyClockTimePoint */
                            put64(tz_payload, cpu->system_counter / 19200000ULL);
                            put64(tz_payload+8, 0x5357495443484f53ULL); put64(tz_payload+16, 1);
                            tz_words = 6; break;
                        default: misc_ok = false;
                        }
                    } else if (clock_obj) {
                        misc_ok = true;
                        switch (command) {
                        case 1: user_clock_offset = (s64)((u64)tls32(cpu, sfci_offset+16) | (u64)tls32(cpu, sfci_offset+20) << 32) - (s64)time(NULL);
                                break;                                           /* SetCurrentTime */
                        case 3: break;                                           /* SetSystemClockContext */
                        case 2:                                                  /* GetSystemClockContext */
                            put64(tz_payload, (u64)(user_clock_offset));
                            put64(tz_payload+8, cpu->system_counter / 19200000ULL);
                            put64(tz_payload+16, 0x5357495443484f53ULL); put64(tz_payload+24, 1);
                            tz_words = 8; break;
                        default: misc_ok = false;
                        }
                    }
                    bool time_extra = zone_ok || steady_now || misc_ok;
                    printf("[HLE] time:a object %u type %u command %u%s\n", object, type, command,
                           query || convert || open_clock || current_time || time_extra ? "" : " unhandled");
                    if (domain) {
                        put32(ipc+4, open_clock ? 13 : current_time ? 14 : time_extra ? 12 + tz_words : 12);
                        put32(ipc+16, open_clock ? 1 : 0); put32(ipc+32, 0x4f434653);
                        put32(ipc+40, open_clock || current_time || time_extra ? 0 : 0xf601); put32(ipc+44, token);
                        if (open_clock) put32(ipc+48, 0x200+command);
                        if (current_time) put64(ipc+48, (u64)((s64)time(NULL) + user_clock_offset));
                        if (time_extra) memcpy(ipc+48, tz_payload, tz_words * 4);
                    } else {
                        put32(ipc+4, query || convert ? 9 : 8); put32(ipc+16, 0x4f434653);
                        put32(ipc+24, query || convert ? 0 : 0xf601); put32(ipc+28, token);
                        if (query) put32(ipc+32, 0x1000);
                        if (convert) { put32(ipc+32, 1); probe->time_domain = true; }
                    }
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0; cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                /* fatal:u is not running; serve it so qlaunch's abort reports its Result. */
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu, 0) == 0x11 &&
                    tls32(cpu, 8) == 0x61746166 && tls32(cpu, 12) == 0x753a6c) {
                    put32(ipc, 0x11); put32(ipc+4, 0x80000001u); put32(ipc+8, 0x20); put32(ipc+12, fatal_handle);
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0; printf("[HLE] Opened fatal:u service\n");
                    cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && handle == fatal_handle) {
                    u32 command = UINT32_MAX, token = 0, sfci = 0, type = tls32(cpu, 0) & 0xffff;
                    for (u32 off = 8; off <= 224; off += 4) if (tls32(cpu, off) == 0x49434653u) {
                        command = tls32(cpu, off+8); token = tls32(cpu, off+12); sfci = off; break;
                    }
                    bool control = type == 5 || type == 7, query = control && command == 3;
                    if (!control && sfci) {
                        u32 rc = tls32(cpu, sfci+16);
                        printf("[FATAL] %s ThrowFatal cmd=%u result=0x%x (%04u-%04u, module %u desc %u) thread=0x%llx\n",
                               probe->program.name, command, rc, 2000 + (rc & 0x1ff), (rc >> 9) & 0x1fff, rc & 0x1ff, (rc >> 9) & 0x1fff,
                               (unsigned long long)cpu->tpidrro_el0);
                        printf("[FATAL]   caller x30=0x%llx sp=0x%llx\n",
                               (unsigned long long)cpu->x[30], (unsigned long long)cpu->sp);
                        trace_print_stack(cpu);
                    } else {
                        printf("[HLE] fatal:u control command %u\n", command);
                    }
                    put32(ipc+4, query ? 9 : 8); put32(ipc+16, 0x4f434653);
                    put32(ipc+24, 0); put32(ipc+28, token);
                    if (query) put32(ipc+32, 0x1000);
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0; cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu, 0) == 0x11 &&
                    tls32(cpu, 8) == 0x2d707366 && tls32(cpu, 12) == 0x767273) {
                    put32(ipc, 0x11); put32(ipc+4, 0x80000001u); put32(ipc+8, 0x20); put32(ipc+12, fs_handle);
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0; printf("[HLE] Opened fsp-srv service for tracing\n");
                    cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && handle == fs_handle) {
                    if (probe->fs_domain && fs_save_step(probe, cpu)) return true; /* save data (IFileSystem/IFile/IDirectory) */
                    u32 command = UINT32_MAX, token = 0, sfci = 0, type = tls32(cpu, 0) & 0xffff;
                    for (u32 off = 8; off <= 224; off += 4) if (tls32(cpu, off) == 0x49434653u) {
                        command = tls32(cpu, off+8); token = tls32(cpu, off+12); sfci = off; break;
                    }
                    bool control = type == 5 || type == 7;
                    bool query = control && command == 3, convert = control && command == 0;
                    bool domain = probe->fs_domain && !control;
                    u32 object = domain && sfci >= 16 ? tls32(cpu, sfci-12) : 1;
                    /* A domain Close carries only the domain header (type 2), no SFCI payload. */
                    bool domain_close = false;
                    if (domain && sfci == 0) {
                        u32 h0 = tls32(cpu, 0), h1 = tls32(cpu, 4), raw = 8;
                        if (h1 & 0x80000000u) {
                            u32 spec = tls32(cpu, raw);
                            raw += 4 + (spec & 1 ? 8 : 0) + 4 * (((spec >> 1) & 15) + ((spec >> 5) & 15));
                        }
                        raw += 8 * ((h0 >> 16) & 15) + 12 * (((h0 >> 20) & 15) + ((h0 >> 24) & 15) + ((h0 >> 28) & 15));
                        raw = (raw + 15) & ~15u;
                        if ((tls32(cpu, raw) & 0xff) == 2) {
                            domain_close = true; object = tls32(cpu, raw + 4);
                            printf("[HLE] fsp-srv close object %u\n", object);
                        }
                    }
                    bool set_pid = domain && object == 1 && command == 1;
                    bool open_romfs = domain && object == 1 && command == 200 && probe->romfs;
                    /* Backing storage for this object: 2 = own RomFS, >=3 = data archives. */
                    FILE *stg_fp = NULL; u64 stg_size = 0;
                    if (domain && object == 2 && probe->romfs) { stg_fp = probe->romfs; stg_size = probe->romfs_size; }
                    else if (domain && object >= 3) {
                        for (u32 i = 0; i < probe->data_storage_count; ++i)
                            if (probe->data_storage[i].object_id == object) {
                                stg_fp = probe->data_storage[i].fp; stg_size = probe->data_storage[i].size; break;
                            }
                    }
                    /* OpenDataStorageByDataId(u8 storage_id, u64 data_id) -> IStorage */
                    bool open_data = domain && object == 1 && command == 202;
                    u32 data_object = 0;
                    if (open_data) {
                        u64 arg16 = (u64)tls32(cpu, sfci+16) | (u64)tls32(cpu, sfci+20) << 32;
                        u64 arg24 = (u64)tls32(cpu, sfci+24) | (u64)tls32(cpu, sfci+28) << 32;
                        u64 data_id = (arg24 >> 56) == 0x01 ? arg24 : arg16;
                        printf("[HLE] OpenDataStorageByDataId args +16=0x%016llx +24=0x%016llx -> data_id=0x%016llx\n",
                               (unsigned long long)arg16, (unsigned long long)arg24, (unsigned long long)data_id);
                        data_object = data_storage_object(probe, data_id);
                    }
                    bool get_size = domain && command == 4 && stg_fp;
                    bool read_data = domain && command == 0 && stg_fp;
                    u32 result = 0xf601;
                    if (set_pid || open_romfs || get_size || (open_data && data_object) || domain_close) result = 0;
                    if (read_data) {
                        u64 off = (u64)tls32(cpu, sfci+16) | (u64)tls32(cpu, sfci+20) << 32;
                        u64 size = (u64)tls32(cpu, sfci+24) | (u64)tls32(cpu, sfci+28) << 32;
                        u32 h0 = tls32(cpu, 0), h1 = tls32(cpu, 4), desc = 8;
                        if (h1 & 0x80000000u) {
                            u32 spec = tls32(cpu, desc); desc += 4 + (spec & 1 ? 8 : 0) + 4 * (((spec >> 1) & 15) + ((spec >> 5) & 15));
                        }
                        desc += 8 * ((h0 >> 16) & 15) + 12 * ((h0 >> 20) & 15);
                        u32 lo = tls32(cpu, desc), addrlo = tls32(cpu, desc+4), attr = tls32(cpu, desc+8);
                        u64 length = lo | (u64)((attr >> 24) & 15) << 32;
                        u64 addr = addrlo | (u64)((attr >> 28) & 15) << 32 | (u64)((attr >> 2) & 0x3fffff) << 36;
                        printf("[HLE] RomFS read offset=0x%llx size=0x%llx buffer=0x%llx\n", (unsigned long long)off, (unsigned long long)size, (unsigned long long)addr);
                        if (((h0 >> 24) & 15) && size <= length && off <= stg_size && size <= stg_size - off && off <= LONG_MAX && fseek(stg_fp, (long)off, SEEK_SET) == 0) {
                            u8 block[4096]; result = 0;
                            for (u64 pos = 0; pos < size;) {
                                size_t n = size - pos > sizeof(block) ? sizeof(block) : (size_t)(size - pos);
                                if (fread(block, 1, n, stg_fp) != n || !guest_copy(cpu, addr + pos, block, n, true)) { result = 0xf601; break; }
                                pos += n;
                            }
                        }
                    }
                    printf("[HLE] fsp-srv object %u type %u command %u%s\n", object, type, command,
                           query || convert || result == 0 ? "" : " unhandled or failed");
                    if (domain) {
                        bool open_obj = open_romfs || (open_data && data_object);
                        put32(ipc+4, open_obj ? 13 : get_size ? 14 : 12); put32(ipc+16, open_obj ? 1 : 0);
                        put32(ipc+32, 0x4f434653); put32(ipc+40, result); put32(ipc+44, token);
                        if (open_obj) put32(ipc+48, open_romfs ? 2 : data_object);
                        if (get_size) put64(ipc+48, stg_size);
                    } else {
                        put32(ipc+4, query || convert ? 9 : 8); put32(ipc+16, 0x4f434653);
                        put32(ipc+24, query || convert ? 0 : 0xf601); put32(ipc+28, token);
                        if (query) put32(ipc+32, 0x1000);
                        if (convert) { put32(ipc+32, 1); probe->fs_domain = true; }
                    }
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0; cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu, 0) == 0x11 &&
                    tls32(cpu, 8) == 0x7264766e && tls32(cpu, 12) == 0x613a76) {
                    put32(ipc, 0x11); put32(ipc+4, 0x80000001u); put32(ipc+8, 0x20); put32(ipc+12, nv_handle);
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0; printf("[HLE] Opened nvdrv:a service for tracing\n");
                    cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && handle == nv_handle) {
                    u32 command = UINT32_MAX, token = 0, sfci = 0, type = tls32(cpu, 0) & 0xffff;
                    for (u32 off = 8; off <= 224; off += 4) if (tls32(cpu, off) == 0x49434653u) {
                        command = tls32(cpu, off+8); token = tls32(cpu, off+12); sfci = off; break;
                    }
                    bool control = type == 5 || type == 7;
                    bool query = control && command == 3, convert = control && command == 0;
                    bool clone = control && (command == 2 || command == 4);
                    bool domain = probe->nv_domain && !control;
                    u32 object = domain && sfci >= 16 ? tls32(cpu, sfci-12) : 1;
                    u32 device_fd = 0;
                    if (!control && command == 0) {
                        u32 h0 = tls32(cpu, 0), h1 = tls32(cpu, 4), desc = 8;
                        if (h1 & 0x80000000u) {
                            u32 sp = tls32(cpu, desc); desc += 4 + (sp & 1 ? 8 : 0) + 4 * (((sp >> 1) & 15) + ((sp >> 5) & 15));
                        }
                        desc += 8 * ((h0 >> 16) & 15);
                        if ((h0 >> 20) & 15) {
                            u32 size = tls32(cpu, desc), lo = tls32(cpu, desc+4), attr = tls32(cpu, desc+8);
                            u64 addr = lo | (u64)((attr >> 28) & 15) << 32 | (u64)((attr >> 2) & 0x3fffff) << 36;
                            char path[128] = {0}; size_t n = size < sizeof(path)-1 ? size : sizeof(path)-1;
                            if (guest_copy(cpu, addr, (u8 *)path, n, false)) {
                                printf("[HLE] nvdrv:a device open: %s\n", path);
                                if (!strcmp(path, "/dev/nvhost-ctrl-gpu")) device_fd = 1;
                                else if (!strcmp(path, "/dev/nvmap")) device_fd = 2;
                                else if (!strcmp(path, "/dev/nvhost-as-gpu")) device_fd = 3;
                                else if (!strcmp(path, "/dev/nvhost-gpu") && !probe->gpu_device_open) device_fd = 4;
                            }
                        }
                    }
                    u32 event_fd = tls32(cpu, sfci+16);
                    if (!control && object == 1 && command == 4 && !domain && !probe->event_pending &&
                        event_fd > 0 && event_fd < 5 && !probe->gpu_events[event_fd].reader) {
                        probe->event_gpu_fd = event_fd;
                        probe->gpu_events[event_fd].event_id = tls32(cpu, sfci+20);
                        probe->event_pending = true; probe->event_vi = true; probe->event_binder = false; probe->event_nv = true; probe->event_pc = cpu->pc;
                        probe->event_thread = cpu->tpidrro_el0; probe->event_token = token; probe->event_pstate = cpu->pstate;
                        memcpy(probe->event_regs, cpu->x, sizeof(probe->event_regs)); memcpy(probe->event_vectors, cpu->v, sizeof(probe->event_vectors));
                        cpu->x[0] = 0; cpu->x[1] = 0; probe->injected_svc = 0x45; probe->event_gate_bypassed = false;
                        printf("[HLE] Creating GPU event (not yet signaled)\n"); cpu_inject_svc(cpu, 0x45); return true;
                    }
                    bool init = !control && object == 1 && (command == 3 || command == 8 || command == 13);
                    bool open_device = !control && object == 1 && command == 0 && device_fd;
                    bool close_device = !control && object == 1 && command == 2 && event_fd == 4 && probe->gpu_device_open;
                    if (open_device && device_fd == 4) probe->gpu_device_open = true;
                    if (close_device) {
                        probe->gpu_device_open = false;
                        probe->gpu_channel_bound = probe->gpu_channel_nvmap_bound = false;
                        probe->gpu_channel_class = probe->gpu_fifo_capacity = 0;
                        probe->gpu_channel_timeout = probe->gpu_channel_timeslice = probe->gpu_zcull_mode = 0;
                        probe->gpu_zcull_address = 0;
                        probe->gpu_channel_user_data = 0;
                        probe->gpu_notifier_nvmap = 0;
                        probe->gpu_notifier_offset = 0;
                        memset(&probe->gpu_events[4],0,sizeof(probe->gpu_events[4]));
                        free(probe->gpu_execution);
                        probe->gpu_execution = NULL;
                        free(probe->gpu_fifo);
                        probe->gpu_fifo = NULL;
                    }
                    bool map_info = !control && object == 1 && command == 1 && tls32(cpu, sfci+16) == 2 &&
                                    nvmap_ioctl(probe, cpu, tls32(cpu, sfci+20));
                    u32 nv_request = tls32(cpu, sfci+20);
                    bool as_info = !control && object == 1 && (command == 1 || command == 12) && tls32(cpu, sfci+16) == 3 &&
                                   gpu_as_ioctl(probe, cpu, tls32(cpu, sfci+20));
                    bool channel_info = !control && object == 1 && (command == 1 || command == 11) && tls32(cpu,sfci+16)==4 &&
                                        gpu_channel_ioctl(probe,cpu,command,nv_request);
                    bool gpu_info = !control && object == 1 && tls32(cpu, sfci+16) == 1 &&
                                    ((command == 12 && nv_request == 0xc0b04705 && nv_gpu_characteristics(cpu)) ||
                                     ((command == 1 || command == 12) && nv_gpu_query(cpu, nv_request)));
                    if (!control && (command == 1 || command == 11 || command == 12) &&
                        (trace_ipc_calls() || !(gpu_info || map_info || as_info || channel_info))) {
                        u32 h0 = tls32(cpu, 0), h1 = tls32(cpu, 4), desc = 8;
                        if (h1 & 0x80000000u) {
                            u32 special = tls32(cpu, desc); desc += 4 + (special & 1 ? 8 : 0) + 4 * (((special >> 1) & 15) + ((special >> 5) & 15));
                        }
                        desc += 8 * ((h0 >> 16) & 15);
                        printf("[HLE] nvdrv:a ioctl fd=%u request=0x%x buffers=%u/%u/%u\n", tls32(cpu, sfci+16), tls32(cpu, sfci+20), (h0>>20)&15, (h0>>24)&15, (h0>>28)&15);
                        unsigned count = ((h0>>20)&15) + ((h0>>24)&15) + ((h0>>28)&15);
                        for (unsigned j=0; j<count && j<6; ++j, desc+=12) {
                            u32 size=tls32(cpu,desc), low=tls32(cpu,desc+4), attr=tls32(cpu,desc+8);
                            u64 addr=low | (u64)((attr>>28)&15)<<32 | (u64)((attr>>2)&0x3fffff)<<36;
                            if (size) printf("[HLE] nvdrv:a mapped buffer %u address=0x%llx size=0x%x\n", j, (unsigned long long)addr, size);
                        }
                        NvStaticBuffer input, outputs[2]; unsigned noutputs;
                        if (nv_static_buffers(cpu, &input, outputs, &noutputs)) {
                            printf("[HLE] nvdrv:a static input address=0x%llx size=0x%x\n", (unsigned long long)input.address, input.size);
                            for (unsigned j=0; j<noutputs; ++j)
                                printf("[HLE] nvdrv:a static output %u address=0x%llx size=0x%x\n", j, (unsigned long long)outputs[j].address, outputs[j].size);
                        }
                    }
                    if (trace_ipc_calls() || !channel_info)
                        printf("[HLE] nvdrv:a object %u type %u command %u%s\n", object, type, command,
                           query || convert || clone || init || open_device || close_device || gpu_info || map_info || as_info || channel_info ? " (provisional)" : " unhandled");
                    if (domain) {
                        put32(ipc+4, open_device ? 14 : close_device || gpu_info || map_info || as_info || channel_info ? 13 : 12); put32(ipc+32, 0x4f434653);
                        put32(ipc+40, init || open_device || close_device || gpu_info || map_info || as_info || channel_info ? 0 : 0xf601); put32(ipc+44, token);
                        if (open_device) put32(ipc+48, device_fd);
                    } else {
                        put32(ipc+4, clone ? 0x80000008u : open_device ? 10 : close_device || gpu_info || map_info || as_info || channel_info ? 9 : query || convert ? 9 : 8);
                        if (clone) { put32(ipc+8, 0x20); put32(ipc+12, nv_handle); }
                        put32(ipc+16, 0x4f434653); put32(ipc+24, query || convert || clone || init || open_device || close_device || gpu_info || map_info || as_info || channel_info ? 0 : 0xf601); put32(ipc+28, token);
                        if (open_device) put32(ipc+32, device_fd);
                        if (query) put32(ipc+32, 0x1000);
                        if (convert) { put32(ipc+32, 1); probe->nv_domain = true; }
                    }
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0; cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                /* vi:u (IApplicationRootService): same display-service objects as vi:s; root GetDisplayService
                   is command 0 (1 = WithProxyNameExchange). Answered only if the program's NPDM grants it. */
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu, 0) == 0x11 &&
                    tls32(cpu, 8) == 0x753a6976 && tls32(cpu, 12) == 0) {
                    put32(ipc, 0x11); put32(ipc+4, 0x80000001u); put32(ipc+8, 0x20); put32(ipc+12, vi_handle);
                    probe->vi_user_root = true;
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0; printf("[HLE] Opened vi:u service (application root)\n");
                    cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && handle == probe->sm_handle && tls32(cpu, 0) == 0x11 &&
                    tls32(cpu, 8) == 0x733a6976 && tls32(cpu, 12) == 0 && program_allows(probe, "vi:s")) {
                    put32(ipc, 0x11); put32(ipc+4, 0x80000001u); put32(ipc+8, 0x20); put32(ipc+12, vi_handle);
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0; printf("[HLE] Opened vi:s service for tracing\n");
                    cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && (handle == vi_handle || handle == display_handle || handle == binder_handle || handle == system_display_handle)) {
                    u32 command = UINT32_MAX, token = 0, sfci = 0, type = tls32(cpu, 0) & 0xffff;
                    for (u32 off = 8; off <= 224; off += 4) if (tls32(cpu, off) == 0x49434653u) {
                        command = tls32(cpu, off+8); token = tls32(cpu, off+12); sfci = off; break;
                    }
                    bool control = type == 5 || type == 7;
                    bool query = control && command == 3, convert = control && command == 0;
                    bool domain = probe->vi_domain && !control;
                    u32 object = domain && sfci >= 16 ? tls32(cpu, sfci-12) : (handle == binder_handle ? 0x364 : handle == system_display_handle ? 0x365 : handle == display_handle ? 2 : 1);
                    bool open_service = !control && ((object == 1 && (probe->vi_user_root ? command <= 1 : (command == 1 || command == 3))) ||
                                         (object == 2 && command >= 100 && command <= 103));
                    bool open_display = !control && object == 2 && (command == 1010 || command == 1011);
                    bool resolution = !control && object == 2 && command == 1102;
                    bool layer = !control && object == 2 && command == 2020 && vi_open_layer(cpu);
                    /* ListDisplays (1000): fill the out buffer with one DisplayInfo (0x60 bytes:
                       name[0x40], has_limited_layers u8, pad, max_layers u64, width u64, height u64)
                       and return count = 1 (same reply shape as OpenDisplay's u64). */
                    if (!control && object == 2 && command == 1000) {
                        NvStaticBuffer out;
                        if (ipc_mapped_output(cpu, 0, &out) && out.size >= 0x60) {
                            u8 info[0x60] = {0};
                            memcpy(info, "Default", 7);
                            info[0x40] = 1;
                            put64(info+0x48, 1); put64(info+0x50, 1280); put64(info+0x58, 720);
                            if (guest_copy(cpu, out.address, info, sizeof(info), true)) {
                                open_display = true;
                                printf("[HLE] vi ListDisplays -> 1 display (Default 1280x720)\n");
                            }
                        } else {
                            printf("[HLE] vi ListDisplays: no usable output buffer\n");
                        }
                    }
                    /* ISystemDisplayService ListDisplayModes (3000) / GetDisplayMode (3200).
                       DisplayMode is 0x10 bytes: u32 width, u32 height, f32 refresh, u32 unknown. */
                    u8 display_mode_bytes[0x10] = {0};
                    put32(display_mode_bytes, 1280); put32(display_mode_bytes+4, 720);
                    put32(display_mode_bytes+8, 0x42700000); /* 60.0f */
                    if (!control && object == 0x365 && command == 3000) {
                        NvStaticBuffer out;
                        if (ipc_mapped_output(cpu, 0, &out) && out.size >= sizeof(display_mode_bytes) &&
                            guest_copy(cpu, out.address, display_mode_bytes, sizeof(display_mode_bytes), true)) {
                            open_display = true; /* reply: u64 count = 1 */
                            printf("[HLE] vi ListDisplayModes -> 1 mode (1280x720@60)\n");
                        } else {
                            printf("[HLE] vi ListDisplayModes: no usable output buffer\n");
                        }
                    }
                    bool close_display = !control && object == 2 && command == 1020; /* CloseDisplay(u64): empty reply */
                    bool display_mode = !control && object == 0x365 && command == 3200;
                    if (display_mode) resolution = true; /* same 4-word payload size as GetDisplayResolution */
                    bool binder_event = !control && object == 0x364 && command == 2 && !domain;
                    if (binder_event && !probe->binder_reader) {
                        probe->event_pending = true; probe->event_vi = true; probe->event_binder = true; probe->event_nv = false; probe->event_pc = cpu->pc;
                        probe->event_thread = cpu->tpidrro_el0; probe->event_token = token;
                        probe->event_pstate = cpu->pstate;
                        memcpy(probe->event_regs, cpu->x, sizeof(probe->event_regs));
                        memcpy(probe->event_vectors, cpu->v, sizeof(probe->event_vectors));
                        cpu->x[0] = 0; cpu->x[1] = 0;
                        probe->injected_svc = 0x45; probe->event_gate_bypassed = false;
                        printf("[HLE] Creating binder buffer event (not yet signaled)\n");
                        cpu_inject_svc(cpu, 0x45); return true;
                    }
                    bool binder_refs = !control && object == 0x364 && command == 1;
                    if (binder_refs) {
                        s32 amount = (s32)tls32(cpu, sfci+20); u32 kind = tls32(cpu, sfci+24);
                        if (kind == 0) probe->binder_weak_refs += amount;
                        else if (kind == 1) probe->binder_strong_refs += amount;
                        printf("[HLE] binder refcount kind=%u change=%d\n", kind, amount);
                    }
                    if (trace_ipc_calls() && !control && object == 0x364 && (command == 0 || command == 3))
                        printf("[HLE] binder transaction id=%u code=%u\n", tls32(cpu,sfci+16), tls32(cpu,sfci+20));
                    u32 binder_code = tls32(cpu, sfci+20);
                    /* A synchronous renderer can submit faster than the guest display
                       cadence and starve runnable scene-loading threads. Wait inside
                       Horizon so it can schedule the other threads between frames. */
                    if (!control && object == 0x364 && (command == 0 || command == 3) &&
                        binder_code == 3 && probe->buffer_queue_connected && !probe->guest_sleep_pc &&
                        probe->binder_next_frame_tick) {
                        u64 deadline = probe->binder_next_frame_tick;
                        probe->binder_next_frame_tick = 0;
                        /* Missed refresh deadlines roll to the next refresh, so
                           runnable scene loaders always get a scheduling window. */
                        const u64 period = 19200000 / 60;
                        if (deadline <= cpu->system_counter)
                            deadline += (1 + (cpu->system_counter-deadline)/period)*period;
                        sleep_guest_until(probe,cpu,deadline - cpu->system_counter);
                        return true;
                    }
                    bool binder_connected = !control && object == 0x364 && (command == 0 || command == 3) &&
                        (binder_code == 1 || binder_code == 3 || binder_code == 7 || binder_code == 8 || binder_code == 9 || binder_code == 10 || binder_code == 14) && binder_transaction(probe, cpu, tls32(cpu, sfci+16), binder_code);
                    bool vsync = !control && object == 2 && command == 5202;
                    if (vsync && !probe->vsync_reader && !domain) {
                        probe->event_pending = true; probe->event_vi = true; probe->event_binder = false; probe->event_nv = false; probe->event_pc = cpu->pc;
                        probe->event_thread = cpu->tpidrro_el0; probe->event_token = token;
                        probe->event_pstate = cpu->pstate;
                        memcpy(probe->event_regs, cpu->x, sizeof(probe->event_regs));
                        memcpy(probe->event_vectors, cpu->v, sizeof(probe->event_vectors));
                        cpu->x[0] = 0; cpu->x[1] = 0;
                        probe->injected_svc = 0x45; probe->event_gate_bypassed = false;
                        printf("[HLE] Creating display vsync event (not yet signaled)\n");
                        cpu_inject_svc(cpu, 0x45); return true;
                    }
                    printf("[HLE] vi:s object %u type %u command %u%s\n", object, type, command,
                           query || convert || open_service || open_display || resolution || layer || binder_refs || binder_connected || close_display ? " (provisional)" : " unhandled");
                    if (domain) {
                        put32(ipc+4, open_service ? 13 : resolution ? 16 : (open_display || layer) ? 14 : 12);
                        put32(ipc+16, open_service ? 1 : 0); put32(ipc+32, 0x4f434653);
                        put32(ipc+40, open_service || open_display || resolution || layer || binder_refs || binder_connected || close_display ? 0 : 0xf601); put32(ipc+44, token);
                        if (open_service) put32(ipc+48, object == 1 ? 2 : 0x300+command);
                        if (open_display) put64(ipc+48, 1);
                        if (layer) put64(ipc+48, 0x3c);
                        if (resolution) { put64(ipc+48, 1280); put64(ipc+56, 720); }
                        if (display_mode) memcpy(ipc+48, display_mode_bytes, sizeof(display_mode_bytes));
                    } else {
                        put32(ipc+4, open_service ? 0x80000008u : resolution ? 12 : (open_display || layer) ? 10 : query || convert ? 9 : 8);
                        if (open_service) { put32(ipc+8, 0x20); put32(ipc+12, object == 1 ? display_handle : command == 100 ? binder_handle : system_display_handle); }
                        put32(ipc+16, 0x4f434653);
                        put32(ipc+24, query || convert || open_service || open_display || resolution || layer || binder_refs || binder_connected || close_display ? 0 : 0xf601); put32(ipc+28, token);
                        if (query) put32(ipc+32, 0x1000);
                        if (convert) { put32(ipc+32, 1); probe->vi_domain = true; }
                        if (open_display) put64(ipc+32, 1);
                        if (layer) put64(ipc+32, 0x3c);
                        if (resolution) { put64(ipc+32, 1280); put64(ipc+40, 720); }
                        if (display_mode) memcpy(ipc+32, display_mode_bytes, sizeof(display_mode_bytes));
                    }
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0; cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && handle == applet_handle) {
                    const u32 starter_accessor = 0x180;
                    const u32 application_proxy = 0x200;
                    u32 command = UINT32_MAX, token = 0, sfci_offset = 0, type = tls32(cpu, 0) & 0xffff;
                    for (u32 off = 8; off <= 224; off += 4) {
                        if (tls32(cpu, off) == 0x49434653u) {
                            command = tls32(cpu, off+8); token = tls32(cpu, off+12); sfci_offset = off; break;
                        }
                    }
                    bool control = type == 5 || type == 7;
                    bool query = control && command == 3;
                    bool convert = control && command == 0;
                    bool domain = probe->applet_domain && !control;
                    u32 object = domain && sfci_offset >= 16 ? tls32(cpu, sfci_offset - 12) : 1;
                    /* IApplicationProxy (0x200, used by Starter) exposes the same applet sub-interfaces
                       as the system-applet proxy. Normalize its children (0x201.. ISelfController,
                       IWindowController, ...) onto the shared 0x10x ids below, and move its
                       ICommonStateGetter to 0x210 so it does not collide with the proxy object 0x200. */
                    u32 raw_object = object;
                    if (object >= 0x201 && object <= 0x20f) object = 0x100 + (object - application_proxy);
                    else if (object == 0x210) object = 0x100;
                    if (domain && type != 2) {
                        /* Domain close has no SFCI or buffer descriptors. */
                        bool close = sfci_offset == 0 && (tls32(cpu,16) & 0xff) == 2;
                        u32 target = close ? tls32(cpu,20) : object;
                        if (library_applet_step(probe,cpu,target,command,sfci_offset,token,close)) return true;
                        if (applet_storage_step(probe,cpu,target,command,sfci_offset,token,close)) return true;
                    }
                    const u32 lock_base = 0x181;
                    const unsigned lock_count = sizeof(probe->applet_locks) / sizeof(probe->applet_locks[0]);
                    bool open_lock = domain &&
                        ((object == 0x100 && command >= 30 && command <= 32) ||
                         (object == 0x114 && (command == 30 || command == 31)));
                    /* The HomeButton accessor (30) is the default lock slot. */
                    u32 lock_index = open_lock ? (command == 30 ? 0 : tls32(cpu,sfci_offset+16)) :
                                     object - lock_base;
                    if (domain && lock_index < lock_count && (open_lock || (command >= 1 && command <= 4))) {
                        AppletLock *lock = &probe->applet_locks[lock_index];
                        if (getenv("SWITCHOS_TRACE_SETTINGS"))
                            printf("[SETTINGS-AM] object=%x lock=%u cmd=%u held=%u in=%x\n",object,lock_index,command,lock->held,tls32(cpu,sfci_offset+16));
                        bool get_event = !open_lock && command == 3;
                        if (get_event && !lock->reader && !probe->event_pending) {
                            probe->signal_new_applet_event = !lock->held;
                            ipc_event_svc(probe,cpu,0x45,token,true,&lock->reader,&lock->writer);
                            return true;
                        }
                        bool try_lock = !open_lock && command == 1;
                        bool acquired = try_lock && !lock->held;
                        bool return_handle = try_lock && (tls32(cpu,sfci_offset+16) & 1);
                        if (return_handle && !lock->reader && !probe->event_pending) {
                            probe->event_retry = true;
                            ipc_event_svc(probe,cpu,0x45,token,true,&lock->reader,&lock->writer);
                            return true;
                        }
                        if (acquired) lock->held = true;
                        if (!open_lock && command == 2) {
                            lock->held = false;
                            if (lock->writer && !probe->event_pending) {
                                ipc_event_svc(probe,cpu,0x11,token,true,NULL,&lock->writer);
                                return true;
                            }
                        }
                        bool boolean = try_lock || (!open_lock && command == 4);
                        bool with_handle = (get_event || return_handle) && lock->reader;
                        put32(ipc+4,(with_handle ? 0x80000000u : 0) | (12 + (open_lock || boolean)));
                        if (with_handle) {
                            put32(ipc+8,2);
                            put32(ipc+12,lock->reader);
                        }
                        put32(ipc+16,open_lock);
                        put32(ipc+32,0x4f434653);
                        put32(ipc+44,token);
                        if (open_lock) put32(ipc+48,lock_base+lock_index);
                        else if (boolean) ipc[48] = try_lock ? acquired : lock->held;
                        if (!write_tls(cpu,ipc)) return false;
                        trace_finish(cpu,probe);
                        return true;
                    }
                    if (domain && object == 0x101 && command == 9) {
                        /* The foreground process can launch its next library applet immediately. */
                        if (!probe->launchable_reader && !probe->event_pending) {
                            ipc_event_svc(probe,cpu,0x45,token,true,&probe->launchable_reader,&probe->launchable_writer);
                            return true;
                        }
                        put32(ipc+4,0x8000000c);
                        put32(ipc+8,2);
                        put32(ipc+12,probe->launchable_reader);
                        put32(ipc+32,0x4f434653);
                        put32(ipc+44,token);
                        if (!write_tls(cpu,ipc)) return false;
                        trace_finish(cpu,probe);
                        return true;
                    }
                    if (domain && object == 0x101 && command == 230) {
                        /* Starter reads two consecutive byte flags. No flags
                           are configured in the emulated self controller. */
                        put32(ipc+4, 13);
                        put32(ipc+32, 0x4f434653);
                        put32(ipc+44, token);
                        if (!write_tls(cpu, ipc)) return false;
                        printf("[HLE] appletAE self controller command 230: default flags\n");
                        trace_finish(cpu, probe);
                        return true;
                    }
                    bool lock_exit = domain && object == 0x101 &&
                        ((command == 1 && probe->applet_exit_locks < UINT32_MAX) ||
                         (command == 2 && probe->applet_exit_locks > 0));
                    if (lock_exit) {
                        if (command == 1) probe->applet_exit_locks++;
                        else probe->applet_exit_locks--;
                    }
                    /* The host owns display presentation, sleep and input routing. */
                    bool set_display = domain && object == 0x101 &&
                        (command == 50 || command == 51 || command == 60 || command == 72);
                    if (set_display && command == 50)
                        probe->handles_display_request = (tls32(cpu, sfci_offset + 16) & 0xff) != 0;
                    bool managed_layers = domain && object == 0x101 && command == 44;
                    if (domain && object == 0x114 && (command == 11 || command == 12)) {
                        /* HOME is the only foreground applet in this boot. */
                        put32(ipc+4,12);
                        put32(ipc+32,0x4f434653);
                        put32(ipc+44,token);
                        if (!write_tls(cpu,ipc)) return false;
                        trace_finish(cpu,probe);
                        return true;
                    }
                    bool foreground = domain && object == 0x114 && command == 10;
                    if (foreground) probe->foreground_requested = true;
                    /* qlaunch uses IApplicationCreator object 0x116 to create
                       Starter, then starts this IApplicationAccessor. */
                    bool create_system_application = domain && object == 0x116 && command == 10;
                    if (create_system_application) {
                        probe->starter_title_id = (u64)tls32(cpu, sfci_offset + 16) |
                                                  (u64)tls32(cpu, sfci_offset + 20) << 32;
                        probe->starter_requested = true;
                        printf("[HLE] qlaunch requested system application 0x%016llx\n",
                               (unsigned long long)probe->starter_title_id);
                    }
                    bool start_system_application = domain && object == starter_accessor && command == 10;
                    if (start_system_application) {
                        probe->starter_started = true;
                        printf("[HLE] qlaunch started system application 0x%016llx\n",
                               (unsigned long long)probe->starter_title_id);
                    }
                    /* IApplicationAccessor::RequestForApplicationToGetForeground.
                       qlaunch makes this immediately after Start. The actual
                       foreground switch is performed by the host launcher once
                       the Starter process is ready. */
                    bool starter_foreground = domain && object == starter_accessor && command == 101;
                    bool sleep_lock = domain && object == 0x100 && command >= 10 && command <= 12;
                    bool sleep_event = domain && object == 0x100 && command == 13;
                    if (sleep_lock) {
                        probe->sleep_lock_held = command != 11;
                        if (probe->sleep_lock_writer && !probe->event_pending) {
                            ipc_event_svc(probe,cpu,probe->sleep_lock_held ? 0x11 : 0x12,token,true,
                                          NULL,&probe->sleep_lock_writer);
                            return true;
                        }
                    }
                    if (sleep_event && !probe->sleep_lock_reader && !probe->event_pending) {
                        ipc_event_svc(probe,cpu,0x45,token,true,&probe->sleep_lock_reader,&probe->sleep_lock_writer);
                        return true;
                    }
                    sleep_event = sleep_event && probe->sleep_lock_reader;
                    if (domain && object == 0x100 && command == 1) {
                        bool message = probe->home_message_pending;
                        probe->home_message_pending = probe->home_message_signaled = false;
                        if (message && probe->applet_message_writer && !probe->event_pending) {
                            probe->home_message_reply = true;
                            ipc_event_svc(probe,cpu,0x12,token,true,NULL,&probe->applet_message_writer);
                            return true;
                        }
                        put32(ipc+4,message ? 13 : 12);
                        put32(ipc+32,0x4f434653);
                        put32(ipc+40,message ? 0 : 0x680); /* No messages. */
                        put32(ipc+44,token);
                        if (message) put32(ipc+48,APPLET_MESSAGE_HOME_PRESSED);
                        if (!write_tls(cpu,ipc)) return false;
                        trace_finish(cpu,probe);
                        return true;
                    }
                    bool message_event = domain && object == 0x100 && command == 0;
                    if (message_event && !probe->applet_message_reader && !probe->event_pending) {
                        ipc_event_svc(probe,cpu,0x45,token,true,
                                      &probe->applet_message_reader,&probe->applet_message_writer);
                        return true;
                    }
                    message_event = message_event && probe->applet_message_reader;
                    bool channel_event = domain && object == 0x114 && command == 21;
                    if (channel_event && !probe->event_reader && !probe->event_pending) {
                        ipc_event_svc(probe,cpu,0x45,token,true,&probe->event_reader,&probe->event_writer);
                        return true;
                    }
                    bool resource_id = domain && object == 0x102 && command == 1;
                    /* IWindowController::GetAppletResourceUserId for the
                       SystemApplication proxy. In this host-created process
                       the kernel process ID is the stable resource-user ID. */
                    bool starter_resource_id = domain && object == application_proxy + 2 && command == 1;
                    /* Unknown firmware-20 command: provisional zero, as in Eden's stub. */
                    bool common_350 = domain && object == 0x117 && command == 350;
                    /* Firmware 21 added this setter with one u64 and an empty reply.
                       Record the request until its effect on applet state is known. */
                    /* 5 OperationMode, 6 PerformanceMode, 8 BootMode (0 = normal), 9 CurrentFocusState */
                    bool get_mode = domain && object == 0x100 &&
                        (command == 5 || command == 6 || command == 8 || command == 9 || command == 200);
                    bool common_610 = domain && object == 0x100 && command == 610;
                    bool common_611 = domain && object == 0x100 && command == 611;
                    if (common_611)
                        printf("[HLE] Provisional common-state command 611 argument=%u\n",
                               tls32(cpu, sfci_offset+16) & 0xff);
                    if (common_610)
                        printf("[HLE] Provisional common-state command 610 argument=0x%08x%08x\n",
                               tls32(cpu, sfci_offset+20), tls32(cpu, sfci_offset+16));
                    bool cpu_boost = domain && object == 0x100 && (command == 66 || command == 100);
                    if (cpu_boost) {
                        probe->cpu_boost_mode = tls32(cpu, sfci_offset+16);
                        printf("[HLE] Requested CPU boost mode %u (host speed unchanged)\n", probe->cpu_boost_mode);
                    }
                    bool open_proxy = domain && ((object == 1 && (command == 100 || command == 110 || command == 350 || command == 450 || command == 460)) ||
                                                 (object == 2 && (command <= 4 || command == 10 || command == 11 || (command >= 20 && command <= 23) || command == 1000)) ||
                                                 (object == application_proxy && (command <= 4 || command == 10 || command == 11 || command == 20 || command == 1000)));
                    printf("[HLE] appletAE object %u type %u command %u%s\n", object, type, command,
                           query || convert || open_proxy || create_system_application || start_system_application || starter_foreground || resource_id || starter_resource_id || common_350 || channel_event || foreground || set_display || managed_layers || cpu_boost || common_610 || common_611 || get_mode || message_event || sleep_lock || sleep_event || lock_exit ? "" : " unhandled");
                    if (domain) {
                        bool output_object = open_proxy || create_system_application;
                        put32(ipc+4, channel_event || message_event || sleep_event ? 0x8000000cu : output_object ? 13 : managed_layers ? 16 : resource_id || starter_resource_id ? 14 : common_350 || get_mode || message_event || sleep_lock || sleep_event || lock_exit ? 13 : 12);
                        if (channel_event || message_event || sleep_event) {
                            put32(ipc+8,2);
                            put32(ipc+12,sleep_event ? probe->sleep_lock_reader : message_event ? probe->applet_message_reader : probe->event_reader);
                        }
                        put32(ipc+16, output_object ? 1 : 0);
                        put32(ipc+32, 0x4f434653);
                        put32(ipc+40, output_object || start_system_application || starter_foreground || resource_id || starter_resource_id || common_350 || channel_event || foreground || set_display || managed_layers || cpu_boost || common_610 || common_611 || get_mode || message_event || sleep_lock || sleep_event || lock_exit ? 0 : 0xf601); put32(ipc+44, token);
                        if (resource_id) put64(ipc+48, probe->process_id);
                        if (starter_resource_id) put64(ipc+48, probe->process_id);
                        /* Handheld mode, normal performance and a focused Home Menu. */
                        if (get_mode && command == 9) put32(ipc+48, 1);
                        if (managed_layers) { put64(ipc+48, 1); put64(ipc+56, 2); }
                        if (open_proxy) {
                            u32 child = object == 2 ? 0x100 + command : command == 450 ? 3 : command == 460 ? 4 : 2;
                            if (object == 1 && command == 350) child = application_proxy;
                            if (raw_object == application_proxy) child = command == 0 ? 0x210 : 0x100 + command;
                            put32(ipc+48, child);
                        }
                        if (create_system_application) put32(ipc+48, starter_accessor);
                    } else {
                        put32(ipc+4, query || convert ? 9 : 8); put32(ipc+16, 0x4f434653);
                        put32(ipc+24, query || convert ? 0 : 0xf601); put32(ipc+28, token);
                        if (query) put32(ipc+32, 0x1000);
                        if (convert) { put32(ipc+32, 1); probe->applet_domain = true; }
                    }
                    if (domain && get32(ipc+40) == 0xf601) {
                        /* Verified domain helpers: events (0x800ac58) and zero getters (u8 0x8055c88, u32 0x800d028/0x800c094, u64 0x800cb68). */
                        static u32 ae_key[24], ae_reader[24], ae_writer[24]; static u32 ae_count;
                        u64 hret = (cpu->x[29] && !(cpu->x[29] & 7)) ? mem_read64(&g_bus, mmu_translate(cpu, cpu->x[29] + 8)) : 0;
                        u32 words = hret == 0x8055c88 || hret == 0x800d028 || hret == 0x800c094 ? 1 : hret == 0x800cb68 ? 2 : 0;
                        if (hret == 0x800ac58) {
                            u32 key = object << 16 | command, e = 0;
                            while (e < ae_count && ae_key[e] != key) e++;
                            if (e == ae_count && ae_count < 24) { ae_key[e] = key; ae_count++; }
                            if (e < 24 && !ae_reader[e] && !probe->event_pending) {
                                printf("[HLE]   AUTO: appletAE object 0x%x command %u -> event\n", object, command);
                                ipc_event_svc(probe, cpu, 0x45, token, true, &ae_reader[e], &ae_writer[e]);
                                return true;
                            }
                            if (e < 24 && ae_reader[e]) {
                                memset(ipc, 0, sizeof(ipc));
                                put32(ipc+4, 0x8000000cu); put32(ipc+8, 2); put32(ipc+12, ae_reader[e]);
                                put32(ipc+32, 0x4f434653); put32(ipc+44, token);
                            }
                        } else if (words) {
                            memset(ipc, 0, sizeof(ipc));
                            put32(ipc+4, 12 + words); put32(ipc+32, 0x4f434653); put32(ipc+44, token);
                            printf("[HLE]   AUTO: appletAE object 0x%x command %u via helper 0x%llx -> zero (%u word%s)\n",
                                   object, command, (unsigned long long)hret, words, words > 1 ? "s" : "");
                        } else trace_print_stack(cpu);
                    }
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0;
                    cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x21 && (handle == lm_handle || handle == logger_handle)) {
                    u32 command = UINT32_MAX, token = 0;
                    for (u32 off = 8; off <= 224; off += 4) {
                        if (tls32(cpu, off) == 0x49434653u) {
                            command = tls32(cpu, off+8); token = tls32(cpu, off+12); break;
                        }
                    }
                    u32 request_type = tls32(cpu, 0) & 0xffff;
                    bool query_buffer = (request_type == 5 || request_type == 7) && command == 3;
                    bool convert_domain = handle == lm_handle && (request_type == 5 || request_type == 7) && command == 0;
                    u32 object_id = probe->lm_domain && handle == lm_handle ? tls32(cpu, 20) : 1;
                    bool domain_request = probe->lm_domain && handle == lm_handle && (request_type == 4 || request_type == 6);
                    bool known = query_buffer || convert_domain || (domain_request && object_id == 2 && command <= 3) || ((request_type == 4 || request_type == 6) && handle == lm_handle && command == 0) ||
                                 ((request_type == 4 || request_type == 6) && handle == logger_handle && command <= 3);
                    printf("[HLE] %s type %u command %u%s\n", handle == lm_handle ? "lm" : "logger", request_type, command,
                           known ? "" : " unhandled");
                    bool open_logger = handle == lm_handle && object_id == 1 && (request_type == 4 || request_type == 6) && command == 0;
                    if (domain_request) {
                        put32(ipc+4, open_logger ? 13 : 12);
                        put32(ipc+16, open_logger ? 1 : 0);
                        put32(ipc+32, 0x4f434653); put32(ipc+40, known ? 0 : 0xf601); put32(ipc+44, token);
                        if (open_logger) put32(ipc+48, 2);
                    } else {
                        put32(ipc+4, open_logger ? 0x80000008u : (query_buffer || convert_domain) ? 9 : 8);
                        if (open_logger) { put32(ipc+8, 0x20); put32(ipc+12, logger_handle); }
                        put32(ipc+16, 0x4f434653); put32(ipc+24, known ? 0 : 0xf601); put32(ipc+28, token);
                        if (query_buffer) put32(ipc+32, 0x1000);
                        if (convert_domain) { put32(ipc+32, 1); probe->lm_domain = true; }
                    }
                    if (!write_tls(cpu, ipc)) return false;
                    probe->ipc_return_pc = 0;
                    cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
                if (svc == 0x16 && (handle == lm_handle || handle == logger_handle || handle == applet_handle || handle == time_handle || handle == fs_handle || handle == nv_handle || handle == vi_handle || handle == display_handle || handle == binder_handle || handle == system_display_handle || handle == nssu_handle || handle == nsvm_handle || handle == nsam_handle || handle == setsys_handle || handle == set_handle || handle == font_handle || handle == fatal_handle || handle == hid_system || handle == audio_manager || handle == audio_device || handle == audio_renderer || handle == output_manager || handle == audio_output || handle == nfc_manager || handle == nfc_interface || handle == lbl_handle || handle == ldn_manager || handle == ldn_monitor || handle == lp2p_manager || handle == lp2p_monitor || handle == 0xffff1020u || handle == 0xffff1021u)) {
                    cpu->x[0] = 0; cpu->pc += 4; cpu->cycle_count++; return true;
                }
            }
            /* SleepThread is often called in a long wait loop; service and
               other SVC traces remain visible without flooding the log. */
            if ((insn & 0xffe0001f) == 0xd4000001 && ((insn >> 5) & 0xffff) != 0xb && trace_ipc_calls())
                printf("[PROGRAM] SVC 0x%x PC=0x%llx x0=0x%llx x1=0x%llx\n",
                       (insn >> 5) & 0xffff, (unsigned long long)cpu->pc,
                       (unsigned long long)cpu->x[0], (unsigned long long)cpu->x[1]);
        }
    }
    /* These boot-time calls belong to the emulator's host process manager.
       Authorize them only while its injected call runs in Loader. */
    u32 loader_svc = probe->state == LOADER_PROBE_START ? 0x7a :
                     probe->state == LOADER_PROBE_CREATE_LIMIT ? 0x7d :
                     probe->state == LOADER_PROBE_SET_LIMIT ? 0x7e : 0;
    if (loader_svc && !probe->gate_bypassed &&
        (cpu->pstate & 0xf) == 5 && cpu->ttbr0_el1 == probe->ttbr &&
        (cpu->esr_el1 & 0xffff) == loader_svc && (cpu->pstate & PSTATE_Z) &&
        insn == 0x540003e0 &&
        mem_read32(&g_bus, mmu_translate(cpu, cpu->pc - 4)) == 0xf240015f &&
        mem_read32(&g_bus, mmu_translate(cpu, cpu->pc - 8)) == 0x9aca252a) {
        cpu->pstate &= ~PSTATE_Z;
        cpu_step(cpu);
        cpu->pstate |= PSTATE_Z;
        probe->gate_bypassed = true;
        printf("[LOADER] Authorized host process-manager SVC 0x%x\n",loader_svc);
        return true;
    }
    if (probe->state == LOADER_PROBE_WAIT && at_loader_entry(probe, cpu)) {
        probe->ttbr = cpu->ttbr0_el1;
        probe->resume_pc = cpu->pc;
        probe->resume_sp = cpu->sp;
        probe->thread_id = cpu->tpidrro_el0;
        memcpy(probe->registers, cpu->x, sizeof(probe->registers));
        memcpy(probe->vectors, cpu->v, sizeof(probe->vectors));
        probe->pstate = cpu->pstate;
        cpu->x[0] = 0;
        cpu->x[1] = 9; /* GetInfo: current process resource-limit handle */
        cpu->x[2] = 0;
        cpu->x[3] = 0;
        if (probe->launch_process && probe->program.title_id == HOME_MENU_TITLE_ID) {
            probe->state = LOADER_PROBE_CREATE_LIMIT;
            probe->gate_bypassed = false;
            start_svc(cpu, 0x7d);
        } else {
            printf("[LOADER] Calling GetInfo in guest Loader context, core %u\n", cpu->core_id);
            probe->state = LOADER_PROBE_GET_INFO;
            start_svc(cpu, 0x29);
        }
        return true;
    }
    if ((probe->state < LOADER_PROBE_GET_INFO || probe->state > LOADER_PROBE_CLOSE) ||
        (cpu->pstate & 0xf) != 0 || cpu->ttbr0_el1 != probe->ttbr ||
        cpu->pc != probe->resume_pc || cpu->tpidrro_el0 != probe->thread_id)
        return false;

    if (cpu->sp != probe->resume_sp) {
        fprintf(stderr, "[LOADER] Guest exception during injected SVC (reason 0x%llx); stopping probe\n", (unsigned long long)cpu->x[0]);
        probe->state = LOADER_PROBE_DONE;
        return false;
    }
    if (probe->state == LOADER_PROBE_CREATE_LIMIT || probe->state == LOADER_PROBE_SET_LIMIT) {
        /* The Home Menu uses the applet memory pool and needs its own budget.
           The default kernel resource-limit handle is shared by boot sysmodules. */
        static const u64 applet_limits[] = {512ULL*1024*1024, 256, 384, 64, 512};
        if (!cpu->x[0]) {
            if (probe->state == LOADER_PROBE_CREATE_LIMIT) probe->resource_handle = (u32)cpu->x[1];
            if (probe->resource_index < sizeof(applet_limits)/sizeof(applet_limits[0])) {
                cpu->x[0] = probe->resource_handle;
                cpu->x[1] = probe->resource_index;
                cpu->x[2] = applet_limits[probe->resource_index++];
                probe->state = LOADER_PROBE_SET_LIMIT;
                probe->gate_bypassed = false;
                start_svc(cpu,0x7e);
                return true;
            }
            if (prepare_create(probe,cpu)) {
                probe->state = LOADER_PROBE_CREATE;
                start_svc(cpu,0x79);
                return true;
            }
        }
        fprintf(stderr,"[LOADER] Home Menu resource-limit setup failed at %u: 0x%llx\n",
                probe->resource_index,(unsigned long long)cpu->x[0]);
        if (probe->resource_handle) {
            cpu->x[0] = probe->resource_handle;
            probe->state = LOADER_PROBE_CLOSE;
            start_svc(cpu,0x16);
            return true;
        }
        probe->state = LOADER_PROBE_DONE;
        return false;
    }
    if (probe->state == LOADER_PROBE_GET_INFO) {
        printf("[LOADER] GetInfo(resource limit): result=0x%llx handle=0x%llx\n",
               (unsigned long long)cpu->x[0], (unsigned long long)cpu->x[1]);
        if (!cpu->x[0] && cpu->x[1] && cpu->x[1] <= UINT32_MAX) {
            probe->resource_handle = (u32)cpu->x[1];
            if (probe->create_process && prepare_create(probe, cpu)) {
                printf("[LOADER] Calling CreateProcess for %s with %zu capability descriptors\n",
                       probe->program.name, probe->program.capability_count);
                probe->state = LOADER_PROBE_CREATE;
                start_svc(cpu, 0x79);
                return true;
            }
            if (probe->create_process) fprintf(stderr, "[LOADER] Could not prepare guest stack\n");
            cpu->x[0] = probe->resource_handle;
            probe->state = LOADER_PROBE_CLOSE;
            start_svc(cpu, 0x16);
            return true;
        }
    } else if (probe->state == LOADER_PROBE_CREATE) {
        printf("[LOADER] CreateProcess: result=0x%llx handle=0x%x\n",
               (unsigned long long)cpu->x[0], (u32)cpu->x[1]);
        restore_scratch(probe, cpu);
        if (!cpu->x[0] && (u32)cpu->x[1]) {
            probe->process_handle = (u32)cpu->x[1];
            cpu->x[0] = 0; cpu->x[1] = probe->process_handle;
            probe->state = LOADER_PROBE_GET_PID;
            start_svc(cpu, 0x24);
            return true;
        }
        cpu->x[0] = probe->resource_handle;
        probe->state = LOADER_PROBE_CLOSE;
        start_svc(cpu, 0x16);
        return true;
    } else if (probe->state == LOADER_PROBE_GET_PID) {
        printf("[LOADER] GetProcessId: result=0x%llx pid=0x%llx\n",
               (unsigned long long)cpu->x[0], (unsigned long long)cpu->x[1]);
        if (cpu->x[0]) goto close_process;
        probe->process_id = cpu->x[1];
        if (probe->launch_process && begin_registration(probe, cpu)) {
            printf("[LOADER] Connecting to sm: to register process\n");
            probe->state = LOADER_PROBE_REG_CONNECT; start_svc(cpu, 0x1f); return true;
        }
        end_registration(probe, cpu);
        goto close_process;
    } else if (probe->state == LOADER_PROBE_REG_CONNECT) {
        printf("[LOADER] Connect sm: result=0x%llx\n", (unsigned long long)cpu->x[0]);
        if (cpu->x[0]) goto registration_failed;
        probe->reg_sm = (u32)cpu->x[1];
        u8 ipc[256] = {0}; put32(ipc, 0x10); put32(ipc+4, 0x80000000); put32(ipc+8, 1);
        if (!write_tls(cpu, ipc)) goto registration_failed;
        cpu->x[0] = probe->reg_sm; probe->state = LOADER_PROBE_REG_INIT; start_svc(cpu, 0x21); return true;
    } else if (probe->state == LOADER_PROBE_REG_INIT) {
        u32 result = tls32(cpu, tipc_data_offset(cpu));
        printf("[LOADER] sm:RegisterClient svc=0x%llx result=0x%x\n", (unsigned long long)cpu->x[0], result);
        if (cpu->x[0] || result) goto registration_failed;
        u8 ipc[256] = {0}; put32(ipc, 0x11); put32(ipc+4, 2); memcpy(ipc+8, "sm:m", 4);
        if (!write_tls(cpu, ipc)) goto registration_failed;
        cpu->x[0] = probe->reg_sm; probe->state = LOADER_PROBE_REG_GET_MANAGER; start_svc(cpu, 0x21); return true;
    } else if (probe->state == LOADER_PROBE_REG_GET_MANAGER) {
        u32 result = tls32(cpu, tipc_data_offset(cpu));
        printf("[LOADER] sm:GetService(sm:m) svc=0x%llx result=0x%x\n", (unsigned long long)cpu->x[0], result);
        if (cpu->x[0] || result || !(tls32(cpu, 4) & 0x80000000u) || ((tls32(cpu, 8) >> 5) & 15) != 1) goto registration_failed;
        probe->reg_manager = tls32(cpu, 12);
        u8 ipc[256] = {0}; put32(ipc, 0x200010); put32(ipc+4, 2);
        size_t a = probe->program.service_access_limit_size, b = probe->program.service_access_size;
        put_buffer(ipc+8, probe->reg_stack+64, a); put_buffer(ipc+20, probe->reg_stack+64+a, b);
        put64(ipc+32, probe->process_id);
        if (!write_tls(cpu, ipc)) goto registration_failed;
        cpu->x[0] = probe->reg_manager; probe->state = LOADER_PROBE_REG_PROCESS; start_svc(cpu, 0x21); return true;
    } else if (probe->state == LOADER_PROBE_REG_PROCESS) {
        u32 result = tls32(cpu, tipc_data_offset(cpu));
        printf("[LOADER] sm:m RegisterProcess svc=0x%llx result=0x%x\n", (unsigned long long)cpu->x[0], result);
        if (cpu->x[0] || result) goto registration_failed;
        probe->registered = true;
        cpu->x[0] = probe->reg_manager; probe->state = LOADER_PROBE_REG_CLOSE_MANAGER; start_svc(cpu, 0x16); return true;
    } else if (probe->state == LOADER_PROBE_REG_CLOSE_MANAGER) {
        cpu->x[0] = probe->reg_sm; probe->state = LOADER_PROBE_REG_CLOSE_SM; start_svc(cpu, 0x16); return true;
    } else if (probe->state == LOADER_PROBE_REG_CLOSE_SM) {
        end_registration(probe, cpu);
        if (!probe->registered) goto close_process;
        cpu->x[0] = 0; cpu->x[1] = 12; cpu->x[2] = 0xffff8001; cpu->x[3] = 0;
        probe->state = LOADER_PROBE_ALIAS; start_svc(cpu, 0x29); return true;
    } else if (probe->state == LOADER_PROBE_ALIAS) {
        printf("[LOADER] ASLR region address: result=0x%llx address=0x%llx\n",
               (unsigned long long)cpu->x[0], (unsigned long long)cpu->x[1]);
        if (!cpu->x[0]) {
            probe->alias_address = cpu->x[1] + 0x200000;
            cpu->x[0] = 0; cpu->x[1] = 13; cpu->x[2] = 0xffff8001; cpu->x[3] = 0;
            probe->state = LOADER_PROBE_ALIAS_SIZE;
            start_svc(cpu, 0x29); return true;
        }
        goto close_process;
    } else if (probe->state == LOADER_PROBE_ALIAS_SIZE) {
        printf("[LOADER] ASLR region size: result=0x%llx size=0x%llx\n",
               (unsigned long long)cpu->x[0], (unsigned long long)cpu->x[1]);
        if (cpu->x[0] || cpu->x[1] < 0x200000 || probe->code_size > cpu->x[1] - 0x200000)
            goto close_process;
        cpu->x[0] = probe->alias_address; cpu->x[1] = probe->process_handle;
        cpu->x[2] = 0x8000000; cpu->x[3] = probe->code_size;
        probe->state = LOADER_PROBE_MAP; start_svc(cpu, 0x74); return true;
    } else if (probe->state == LOADER_PROBE_MAP) {
        printf("[LOADER] MapProcessMemory: result=0x%llx\n", (unsigned long long)cpu->x[0]);
        if (cpu->x[0]) goto close_process;
        bool mapped = true;
        for (u64 off = 0; off < probe->code_size; off += 0x1000) {
            u8 *page = mem_get_ptr(&g_bus, mmu_translate(cpu, probe->alias_address + off));
            if (!page) { mapped = false; break; }
            memset(page, 0, 0x1000);
        }
        for (unsigned i = 0; i < 3 && mapped; ++i) {
            ProgramSegment *seg = &probe->program.segments[i];
            for (u32 off = 0; off < seg->size;) {
                u64 addr = probe->alias_address + seg->offset + off;
                size_t n = 0x1000 - (addr & 0xfff);
                if (n > seg->size - off) n = seg->size - off;
                u8 *dst = mem_get_ptr(&g_bus, mmu_translate(cpu, addr));
                if (!dst) { mapped = false; break; }
                memcpy(dst, seg->data + off, n); off += (u32)n;
            }
        }
        if (!mapped) fprintf(stderr, "[LOADER] Could not translate mapped code memory\n");
        probe->permission_index = mapped ? 0 : 3;
        cpu->x[0] = probe->alias_address; cpu->x[1] = probe->process_handle;
        cpu->x[2] = 0x8000000; cpu->x[3] = probe->code_size;
        probe->state = LOADER_PROBE_UNMAP; start_svc(cpu, 0x75); return true;
    } else if (probe->state == LOADER_PROBE_UNMAP || probe->state == LOADER_PROBE_PERMISSION) {
        printf("[LOADER] %s: result=0x%llx\n", probe->state == LOADER_PROBE_UNMAP ? "UnmapProcessMemory" : "SetProcessMemoryPermission", (unsigned long long)cpu->x[0]);
        if (cpu->x[0]) goto close_process;
        if (probe->permission_index >= 3) {
            printf("[LOADER] Calling StartProcess for %s\n", probe->program.name);
            cpu->x[0] = probe->process_handle; cpu->x[1] = probe->program.priority;
            cpu->x[2] = probe->program.core; cpu->x[3] = probe->program.stack_size;
            probe->state = LOADER_PROBE_START; probe->gate_bypassed = false; start_svc(cpu, 0x7a); return true;
        }
        unsigned i = probe->permission_index++;
        ProgramSegment *seg = &probe->program.segments[i];
        u64 size = seg->size + (i == 2 ? (u64)probe->program.bss_size : 0);
        if (i == 2 && probe->home_heap_base) size = probe->code_size - seg->offset;
        cpu->x[0] = probe->process_handle; cpu->x[1] = 0x8000000ULL + seg->offset;
        cpu->x[2] = (size + 0xfff) & ~0xfffULL; cpu->x[3] = i == 0 ? 5 : i == 1 ? 1 : 3;
        probe->state = LOADER_PROBE_PERMISSION; start_svc(cpu, 0x73); return true;
    } else if (probe->state == LOADER_PROBE_START) {
        printf("[LOADER] StartProcess: result=0x%llx\n", (unsigned long long)cpu->x[0]);
        goto close_process;
    } else if (probe->state == LOADER_PROBE_CLOSE_PROCESS) {
        printf("[LOADER] Close process handle: result=0x%llx\n", (unsigned long long)cpu->x[0]);
        cpu->x[0] = probe->resource_handle;
        probe->state = LOADER_PROBE_CLOSE;
        start_svc(cpu, 0x16);
        return true;
    } else {
        printf("[LOADER] CloseHandle: result=0x%llx\n", (unsigned long long)cpu->x[0]);
    }
    memcpy(cpu->x, probe->registers, sizeof(probe->registers));
    memcpy(cpu->v, probe->vectors, sizeof(probe->vectors));
    cpu->pstate = probe->pstate;
    probe->state = LOADER_PROBE_DONE;
    return false;

registration_failed:
    fprintf(stderr, "[LOADER] Service-manager registration failed; qlaunch will not be started\n");
    if (probe->reg_manager) {
        cpu->x[0] = probe->reg_manager; probe->state = LOADER_PROBE_REG_CLOSE_MANAGER;
        start_svc(cpu, 0x16); return true;
    }
    if (probe->reg_sm) {
        cpu->x[0] = probe->reg_sm; probe->state = LOADER_PROBE_REG_CLOSE_SM;
        start_svc(cpu, 0x16); return true;
    }
    end_registration(probe, cpu);
close_process:
    cpu->x[0] = probe->process_handle;
    probe->state = LOADER_PROBE_CLOSE_PROCESS;
    start_svc(cpu, 0x16);
    return true;
}

void loader_probe_free(LoaderProbe *probe) {
    setup_profiles_free(&probe->setup_profiles);
    setup_zones_close(probe->time_zones);
    while (probe->library_applets) setup_invocation_release(&probe->library_applets);
    while (probe->channel_head) applet_storage_release(&probe->channel_head);
    while (probe->applet_storages) applet_storage_release(&probe->applet_storages);
    free(probe->eula_versions);
    free(probe->gpu_execution);
    probe->gpu_execution = NULL;
    free(probe->gpu_fifo);
    probe->gpu_fifo = NULL;
    free(probe->font_data); probe->font_data = NULL; probe->font_size = 0;
    free(probe->font_extended_data); probe->font_extended_data = NULL; probe->font_extended_size = 0;
    for (u32 fi=0; fi<probe->extra_font_count; ++fi) { free(probe->extra_fonts[fi].data); probe->extra_fonts[fi].data = NULL; }
    probe->extra_font_count = 0;
    kip_free(&probe->loader);
    if (probe->romfs) fclose(probe->romfs);
    for (u32 i = 0; i < probe->data_storage_count; ++i)
        if (probe->data_storage[i].fp) fclose(probe->data_storage[i].fp);
    program_free(&probe->program);
    memset(probe, 0, sizeof(*probe));
}
