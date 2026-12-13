#ifndef SWITCHOS_MAXWELL_H
#define SWITCHOS_MAXWELL_H

#include "types.h"

typedef bool (*MaxwellMemory)(void *context, u64 address, u8 *data, size_t size, bool write);

typedef struct { u64 address; u32 size; } MaxwellConstantBuffer;

typedef struct {
    u32 classes[8];
    u32 registers[8][4096];
    MaxwellConstantBuffer constants[8][5][32];
    u32 macro_code[4096], macro_entries[128];
    bool macro_bound[128];
    u32 code_position, entry_position;
    u32 macro_args[8192], macro_arg_count, macro_method, macro_channel;
    u32 method, subchannel, remaining, step, next_step;
    u32 syncpoint;
    u64 timestamp;
    bool parallel_raster; /* The memory callback permits concurrent reads. */
    const char *error;
    u32 error_method, error_class;
    u64 shader_fault;
    u32 instance[8];
    /* Draw-call accounting for rendering diagnostics (Codex item #1). */
    struct { u64 submitted, completed, skipped_geometry, failed, clears_ok, clears_failed; } draw_stats;
} MaxwellChannel;

const char *maxwell_draw_triangles(const u32 *registers, u32 vertex_count, bool indexed, u32 instance,
                                   const MaxwellConstantBuffer constants[5][32],
                                   MaxwellMemory memory, void *context, u64 *shader_fault, bool parallel);

/* Texture change detection is memoized within a submission; these keep it exact. */
void maxwell_draw_note_write(u64 address, u64 size);
void maxwell_draw_new_submission(void);

bool maxwell_execute(MaxwellChannel *channel, const u32 *words, size_t count,
                     MaxwellMemory memory, void *context);
bool maxwell_finish(MaxwellChannel *channel, MaxwellMemory memory, void *context);

#endif
