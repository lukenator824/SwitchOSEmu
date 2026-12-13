#ifndef SWITCHOS_LOADER_PROBE_H
#define SWITCHOS_LOADER_PROBE_H

#include "arm64.h"
#include "kip.h"
#include "program.h"
#include "content.h"
#include "maxwell.h"
#include "setup_profile.h"
#include <stdio.h>

typedef struct {
    u64 tick, samples, fractional_ticks;
    u32 consumed, position;
    unsigned head, pending;
    bool playing;
} SilentAudioVoice;

typedef struct {
    u32 reader, writer;
    bool held;
} AppletLock;

/* An opt-in diagnostic of host-initiated SVCs in the real loader process. */
typedef struct {
    KipImage loader;
    u64 ttbr, resume_pc, resume_sp, thread_id;
    u64 program_ttbr;
    bool gate_bypassed;
    bool lm_domain, applet_domain, time_domain, fs_domain, nv_domain, vi_domain, foreground_requested, handles_display_request;
    bool event_pending, event_gate_bypassed, event_vi, event_binder, event_nv, event_font;
    u64 event_pc, event_thread;
    u64 event_regs[31];
    u8 event_vectors[32][16];
    u32 event_pstate, event_writer, event_reader, event_token;
    struct { u32 writer, reader, event_id; } gpu_events[5];
    u32 event_gpu_fd;
    u32 injected_svc, time_shared_handle, vsync_writer, vsync_reader, binder_writer, binder_reader, nv_writer, nv_reader;
    u64 time_map_pc, time_map_thread, time_map_addr;
    struct SetupTimeZones *time_zones;
    bool time_zones_loaded;
    char time_location[36];
    u64 font_map_pc, font_map_thread, font_map_addr;
    u32 font_shared_handle;
    bool event_hid, hid_resource_open, hid_service_open, npad_active;
    u32 hid_shared_handle;
    u64 hid_map_pc, hid_map_thread, hid_map_addr, hid_shared_addr, hid_sample, hid_tick;
    u32 npad_joy_hold_type;
    SetupProfiles setup_profiles;
    u8 profile_metadata[SETUP_MAX_PROFILES][0x80];
    bool profile_metadata_present[SETUP_MAX_PROFILES];
    u32 region_code;
    u64 language_code;
    u32 touch_width, touch_height, npad_style_set;
    u64 touch_sample, touch_last_tick;
    u64 npad_handheld_mode;
    u32 audio_rate, audio_samples, audio_mix_buffers;
    SilentAudioVoice audio_voices[256];
    u32 speaker_volume_bits;
    bool audio_started, output_started;
    u32 *ipc_event_reader, *ipc_event_writer;
    u32 psm_state_reader, psm_state_writer, psm_charge_reader, psm_charge_writer;
    u32 nssu_event_reader, nssu_event_writer;
    bool vi_user_root; /* vi opened through vi:u: root GetDisplayService is command 0 */
    u32 audren_event_reader, audren_event_writer;
    bool vsync_pump; /* a host-driven SignalEvent(vsync) is in flight; restore the hijacked thread on return */
    u64 vsync_last, audio_event_last, audio_start_tick, binder_event_last;
    bool event_retry; /* after creating an event, re-run the IPC instead of replying */
    u32 applet_message_reader, applet_message_writer;
    bool home_message_pending, home_message_signaled, home_message_reply;
    u32 sleep_lock_reader, sleep_lock_writer;
    u32 launchable_reader, launchable_writer;
    AppletLock applet_locks[4];
    u32 close_applet_writers[2], close_applet_writer_count;
    u32 cleared_channel_child;
    bool signal_new_applet_event;
    bool sleep_lock_held;
    bool starter_requested, starter_started;
    u64 starter_title_id;
    bool nfc_domain, nfc_initialized;
    u32 nfc_event_reader, nfc_event_writer;
    u32 applet_exit_locks;
    u32 output_event_reader, output_event_writer;
    struct { u64 tag, ready_tick; } output_released[32];
    u64 guest_sleep_pc, guest_sleep_thread, guest_sleep_regs[31];
    u8 guest_sleep_vectors[32][16];
    u32 guest_sleep_pstate;
    u32 output_released_count;
    bool touch_active, npad_system_policy;
    u8 *font_data;
    size_t font_size;
    u8 *font_extended_data;
    size_t font_extended_size;
    u32 font_extended_offset;
    /* Additional shared fonts (Simplified Chinese, Ext Simplified, Traditional, Korean),
       each carrying its SharedFontType and page-aligned offset within the font region. */
    struct { u8 *data; size_t size; u32 offset; u8 type; } extra_fonts[4];
    u32 extra_font_count;
    u64 ipc_return_pc, ipc_thread;
    u64 port_return_pc, port_thread;
    u32 sm_handle;
    char ipc_service[9];
    u64 registers[31];
    u8 vectors[32][16];
    u32 pstate;
    u32 resource_handle, resource_index;
    u32 process_handle;
    u64 process_id;
    u64 reg_stack;
    u8 reg_saved[2048], tls_saved[256];
    u32 reg_sm, reg_manager;
    bool reg_buffers_saved, registered;
    ProgramImage program;
    struct { u32 size; u64 address; u32 alignment, refs; u8 kind; bool allocated; } nvmap[2048];
    u32 nvmap_count;
    bool gpu_as_initialized;
    bool gpu_device_open;
    bool gpu_channel_bound, gpu_channel_nvmap_bound;
    u32 gpu_channel_class;
    u64 gpu_channel_user_data;
    u32 gpu_channel_timeout, gpu_channel_timeslice, gpu_zcull_mode;
    u64 gpu_zcull_address;
    u32 color_set, keyboard_layout;
    u32 sleep_settings[3];
    u8 device_nickname[0x80];
    struct SetupInvocation *library_applets;
    struct AppletStorageObject *applet_storages;
    struct AppletStorageObject *channel_head, *channel_tail;
    u32 next_storage_object;
    u8 *eula_versions;
    u32 eula_version_count;
    bool hid_input_pending;
    u8 initial_launch_settings[32];
    u32 applet_launch_flags;
    bool setup_end_requested;
    u32 brightness, applied_brightness;
    bool backlight_on, backlight_dimming, backlight_auto;
    MaxwellChannel *gpu_execution;
    u64 *gpu_fifo;
    u32 gpu_fifo_capacity;
    u32 gpu_notifier_nvmap;
    u64 gpu_notifier_offset;
    u64 gpu_va_next;
    struct { u64 address, size; } gpu_reservations[128];
    u32 gpu_reservation_count;
    struct { u64 gpu_address, guest_address, size, backed_size; u32 nvmap_id; } gpu_maps[4096];
    u32 gpu_map_count;
    s32 binder_strong_refs, binder_weak_refs;
    u64 binder_next_frame_tick;
    bool buffer_queue_connected;
    u32 buffer_queue_api;
    u32 cpu_boost_mode;
    u8 system_version[256];
    bool has_system_version;
    struct { bool present, dequeued; u32 nvmap_id, width, height, format, size; u8 graphic_buffer[1024]; } buffer_slots[16];
    FILE *romfs;
    u64 romfs_size;
    /* fsp-srv OpenDataStorageByDataId (cmd 202): serve arbitrary firmware archives.
       Resolved lazily through the content index and opened as extra domain objects. */
    const ContentIndex *content;
    const char *content_keys;
    const char *content_hactool;
    u32 next_object_id;
    u32 data_storage_count;
    struct { u64 data_id; FILE *fp; u64 size; u32 object_id; } data_storage[8];
    bool create_process;
    bool launch_process;
    u64 alias_address, code_size, home_heap_base;
    unsigned permission_index;
    u64 scratch;
    u8 scratch_saved[256];
    enum { LOADER_PROBE_DISABLED, LOADER_PROBE_WAIT, LOADER_PROBE_GET_INFO,
           LOADER_PROBE_CREATE_LIMIT, LOADER_PROBE_SET_LIMIT,
           LOADER_PROBE_CREATE, LOADER_PROBE_GET_PID, LOADER_PROBE_REG_CONNECT,
           LOADER_PROBE_REG_INIT, LOADER_PROBE_REG_GET_MANAGER, LOADER_PROBE_REG_PROCESS,
           LOADER_PROBE_REG_CLOSE_MANAGER, LOADER_PROBE_REG_CLOSE_SM, LOADER_PROBE_ALIAS, LOADER_PROBE_ALIAS_SIZE,
           LOADER_PROBE_MAP, LOADER_PROBE_UNMAP, LOADER_PROBE_PERMISSION,
           LOADER_PROBE_START, LOADER_PROBE_CLOSE_PROCESS,
           LOADER_PROBE_CLOSE, LOADER_PROBE_DONE } state;
} LoaderProbe;

int loader_probe_init(LoaderProbe *probe, const char *pk2_dir, const char *exefs, const char *romfs, const char *system_version, const char *font_path, const char *extended_font_path, bool launch);
bool loader_probe_step(LoaderProbe *probe, Arm64Cpu *cpu, u32 instruction);
void loader_probe_set_content(LoaderProbe *probe, const ContentIndex *content,
                              const char *keys, const char *hactool);
void loader_probe_free(LoaderProbe *probe);

#endif
