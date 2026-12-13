#include "maxwell.h"
#include "surface.h"
#include "metal_gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Maxwell method numbers are word addresses on the FIFO. */
#define METHOD(byte) ((byte) / 4)

typedef struct {
    MaxwellChannel *channel;
    MaxwellMemory memory;
    void *context;
} Execution;

/* With Metal on, color targets can be newer on the GPU than in guest memory.
   Every engine access goes through this wrapper, which writes back any
   GPU-modified target the range touches before the access happens. */
typedef struct { MaxwellMemory memory; void *context; } MemoryWrap;

static bool synced_memory(void *context, u64 address, u8 *data, size_t size, bool write) {
    MemoryWrap *wrap = context;
    if (!metal_gpu_sync(address, size)) return false;
    if (write) maxwell_draw_note_write(address, size);
    return wrap->memory(wrap->context, address, data, size, write);
}

static bool fail(MaxwellChannel *c, u32 sub, u32 method, const char *error) {
    c->error = error;
    c->error_method = method * 4;
    c->error_class = c->classes[sub];
    return false;
}

static bool store_words(Execution *e, u64 address, const u32 *words, unsigned count) {
    u8 bytes[16];
    for (unsigned i = 0; i < count; ++i)
        for (unsigned b = 0; b < 4; ++b)
            bytes[i * 4 + b] = (u8)(words[i] >> (8 * b));
    return e->memory && e->memory(e->context, address, bytes, count * 4, true);
}

/* Full single-layer clears of RGBA8 and BGRA8 targets. Uniform pixels have
   the same byte pattern throughout a GOB and a pitch-linear row. */
static bool clear_color(Execution *e, u32 sub, u32 value) {
    const u32 *reg = e->channel->registers[sub];
    unsigned target = (value >> 6) & 15;
    u32 control = reg[METHOD(0x10f8)];
    if (target >= 8 || (value & ~0x3fcu) || (value & 0x3c) != 0x3c ||
        (control & 0x1010))
        return false;
    const u32 *rt = reg + METHOD(0x800) + target * 16;
    u32 width = rt[2] & 0xfffffff, height = rt[3] & 0x1ffff;
    u32 format = rt[4] & 255, tile = rt[5];
    if ((format != 0xd5 && format != 0xcf) || !width || !height ||
        (tile & ~0x10f0u) || (rt[6] & 0xffff) != 1) return false;
    bool linear = tile & 0x1000;
    u32 block_height_log2 = (tile >> 4) & 15;
    if (block_height_log2 > 5) return false;
    u64 pitch = linear ? width : ((u64)width*4 + 63) & ~63ULL;
    u32 block_rows = 8u << block_height_log2;
    u64 rows = linear ? height : ((u64)height + block_rows - 1) & ~(u64)(block_rows - 1);
    u64 bytes = pitch * rows;
    if ((pitch & 3) || !bytes || bytes > 128*1024*1024ULL) return false;
    u8 rgba[4];
    for (unsigned i = 0; i < 4; ++i) {
        float component;
        memcpy(&component,reg+METHOD(0x0d80)+i,4);
        rgba[i] = !(component > 0) ? 0 : component >= 1 ? 255 : (u8)(component*255 + 0.5f);
    }
    if (format == 0xcf) {
        u8 red = rgba[0];
        rgba[0] = rgba[2];
        rgba[2] = red;
    }
    u8 block[4096];
    for (size_t i = 0; i < sizeof(block); i += 4) memcpy(block+i,rgba,4);
    u64 address = (u64)(rt[0] & 255) << 32 | rt[1];
    if (address + bytes > (1ULL << 40)) return false;
    if (format == 0xd5 && metal_gpu_enabled()) {
        /* Same shape the draw path uses; clears a GPU-resident target in place. */
        MetalTarget metal_target = {address, linear ? width / 4 : width, height, (u32)pitch, block_height_log2, !linear};
        bool scissored = (control & 0x100) && (reg[METHOD(0x0e00)] & 1);
        u32 horizontal = reg[METHOD(0x0e04)], vertical = reg[METHOD(0x0e08)];
        if (metal_gpu_clear(&metal_target, rgba, scissored, horizontal & 0xffff, vertical & 0xffff,
                            horizontal >> 16, vertical >> 16))
            return true;
    }
    if ((control & 0x100) && (reg[METHOD(0x0e00)] & 1)) {
        u32 horizontal = reg[METHOD(0x0e04)], vertical = reg[METHOD(0x0e08)];
        u32 x0 = horizontal & 0xffff, x1 = horizontal >> 16;
        u32 y0 = vertical & 0xffff, y1 = vertical >> 16;
        u32 columns = linear ? width / 4 : width;
        if (x1 > columns) x1 = columns;
        if (y1 > height) y1 = height;
        for (u32 y = y0; y < y1; ++y) {
            for (u32 x = x0 * 4; x < x1 * 4;) {
                u64 offset = linear ? y * pitch + x :
                    surface_block_linear_offset(x, y, (u32)pitch, block_height_log2);
                u32 chunk = linear ? sizeof(block) : 16 - (x & 15);
                if (chunk > x1 * 4 - x) chunk = x1 * 4 - x;
                if (!e->memory || !e->memory(e->context, address + offset, block, chunk, true))
                    return false;
                x += chunk;
            }
        }
        return true;
    }
    for (u64 offset = 0; offset < bytes;) {
        size_t chunk = bytes-offset < sizeof(block) ? (size_t)(bytes-offset) : sizeof(block);
        if (!e->memory || !e->memory(e->context,address+offset,block,chunk,true)) return false;
        offset += chunk;
    }
    return true;
}

static bool engine_method(Execution *e, u32 sub, u32 method, u32 value) {
    MaxwellChannel *c = e->channel;
    u32 *reg = c->registers[sub];
    if (method >= 4096) return fail(c, sub, method, "method address overflow");
    if (method == 0) {
        c->classes[sub] = value & 0xffff;
        return true;
    }
    u32 cls = c->classes[sub];
    if (cls == 0xb197) {
        switch (method) {
        case METHOD(0x114):
            if (value >= 4096) return fail(c, sub, method, "macro instruction address");
            c->code_position = value;
            break;
        case METHOD(0x118):
            if (c->code_position >= 4096) return fail(c, sub, method, "macro instruction RAM full");
            c->macro_code[c->code_position++] = value;
            break;
        case METHOD(0x11c):
            if (value >= 128) return fail(c, sub, method, "macro binding index");
            c->entry_position = value;
            break;
        case METHOD(0x120):
            if (c->entry_position >= 128 || value >= 4096)
                return fail(c, sub, method, "macro entry address");
            c->macro_bound[c->entry_position] = true;
            c->macro_entries[c->entry_position++] = value;
            break;
        case METHOD(0x2c8):
            if ((value & 0xfff) != 1) return fail(c, sub, method, "unallocated syncpoint");
            ++c->syncpoint;
            break;
        case METHOD(0x1b0c): {
            u64 address = (u64)(reg[METHOD(0x1b00)] & 0xff) << 32 | reg[METHOD(0x1b04)];
            unsigned operation = value & 3, counter = (value >> 23) & 31;
            if ((operation != 0 && operation != 2) || (operation == 2 && counter != 0)) {
                fprintf(stderr,"[GPU] semaphore control=%08x\n",value);
                return fail(c, sub, method, "unsupported semaphore operation or report counter");
            }
            const u32 report[] = {operation == 0 ? reg[METHOD(0x1b08)] : 0, 0,
                                  (u32)c->timestamp, (u32)(c->timestamp >> 32)};
            if (!store_words(e, address, report, (value & (1u << 28)) ? 1 : 4))
                return fail(c, sub, method, "unmapped semaphore");
            break;
        }
        case METHOD(0x19d0):
            if (!clear_color(e, sub, value)) {
                const u32 *rt = reg + METHOD(0x800) + ((value >> 6) & 15) * 16;
                ++c->draw_stats.clears_failed;
                fprintf(stderr, "[GPU] clear=%08x control=%08x target=%08x:%08x size=%08x,%08x format=%08x layout=%08x layers=%08x\n",
                        value, reg[METHOD(0x10f8)], rt[0], rt[1], rt[2], rt[3], rt[4], rt[5], rt[6]);
                return fail(c, sub, method, "unsupported clear or unmapped color target");
            }
            ++c->draw_stats.clears_ok;
            break;
        case METHOD(0x1618):
            if (value & (1u << 26)) ++c->instance[sub];
            else if (!(value & (1u << 27))) c->instance[sub] = 0;
            break;
        case METHOD(0x0d78): case METHOD(0x17e0): {
            bool indexed = method == METHOD(0x17e0);
            ++c->draw_stats.submitted;
            const char *error = maxwell_draw_triangles(reg,value,indexed,c->instance[sub],c->constants[sub],
                                                        e->memory,e->context,&c->shader_fault,c->parallel_raster);
            if (error && (reg[METHOD(0x2100)] & 1)) {
                /* A geometry-stage draw that can't be rendered yet must never abort
                   the whole frame — skip just this draw so the rest of the UI still
                   renders. (Matches the pre-geometry behaviour; no regression.) */
                ++c->draw_stats.skipped_geometry;
                if (getenv("SWITCHOS_GPU_STATS") || getenv("SWITCHOS_TRACE_SHADER_OUTPUT"))
                    fprintf(stderr,"[GPU] Geometry draw fell back to skip at 0x%x: %s (fault=%016llx)\n",
                            reg[METHOD(0x2104)], error, (unsigned long long)c->shader_fault);
                break;
            }
            if (error) {
                ++c->draw_stats.failed;
                fprintf(stderr, "[GPU] error=\"%s\" shader_fault=%016llx geom=%u\n",
                        error, (unsigned long long)c->shader_fault, (reg[METHOD(0x2100)] & 1) != 0);
                fprintf(stderr, "[GPU] draw count=%u topology=%08x index=%08x:%08x limit=%08x:%08x type=%x first=%u base=%x state=%x,%x,%x,%x,%x,%x,%x\n",
                        value, reg[METHOD(0x1618)], reg[METHOD(0x17c8)], reg[METHOD(0x17cc)],
                        reg[METHOD(0x17d0)], reg[METHOD(0x17d4)], reg[METHOD(0x17d8)],
                        reg[METHOD(0x17dc)], reg[METHOD(0x1434)], reg[METHOD(0x12cc)], reg[METHOD(0x0e00)],
                        reg[METHOD(0x12ec)], reg[METHOD(0x1360)], reg[METHOD(0x1380)],
                        reg[METHOD(0x1918)], reg[METHOD(0x1308)]);
                fprintf(stderr, "[GPU] vertex attribute=%08x program=%08x/%08x,%08x/%08x fragment=%08x/%08x\n",
                        reg[METHOD(0x1160)], reg[METHOD(0x2000)], reg[METHOD(0x2004)], reg[METHOD(0x2040)], reg[METHOD(0x2044)],
                        reg[METHOD(0x2140)], reg[METHOD(0x2144)]);
                for (unsigned slot = 0; slot < 6; ++slot) {
                    const u32 *program = reg + METHOD(0x2000 + 64 * slot);
                    fprintf(stderr, "[GPU] shader slot %u config=%08x offset=%08x regs=%08x\n",
                            slot, program[0], program[1], program[3]);
                }
                return fail(c,sub,method,error);
            }
            ++c->draw_stats.completed;
            break;
        }
        case METHOD(0x15e8): case METHOD(0x17e4):
            return fail(c, sub, method, "3D draw requires rasterization and shader execution");
        default:
            if (method >= METHOD(0x2410) && method <= METHOD(0x2490) &&
                (method - METHOD(0x2410)) % 8 == 0) {
                unsigned group = (method - METHOD(0x2410)) / 8;
                unsigned slot = (value >> 4) & 31;
                MaxwellConstantBuffer *buffer = &c->constants[sub][group][slot];
                buffer->address = (u64)(reg[METHOD(0x2384)] & 255) << 32 | reg[METHOD(0x2388)];
                buffer->size = value & 1 ? reg[METHOD(0x2380)] : 0;
            }
            if (method >= METHOD(0x2390) && method <= METHOD(0x23cc)) {
                u64 address = (u64)(reg[METHOD(0x2384)] & 0xff) << 32 | reg[METHOD(0x2388)];
                u32 offset = reg[METHOD(0x238c)];
                u32 size = reg[METHOD(0x2380)];
                if (offset > size || size - offset < 4 || !store_words(e, address + offset, &value, 1))
                    return fail(c, sub, method, "unmapped constant buffer");
                reg[METHOD(0x238c)] += 4;
            }
            break;
        }
    } else if ((cls == 0xb1c0 && method == METHOD(0x02b4)) ||
               (cls == 0xb0b5 && method == METHOD(0x0300)) ||
               (cls == 0xa140 && method == METHOD(0x006c)) ||
               (cls == 0x902d && (method == METHOD(0x08b4) || method == METHOD(0x0860)))) {
        return fail(c, sub, method, "engine operation is unsupported");
    }
    reg[method] = value;
    return true;
}

/* Macro Method Engine encoding follows the Fermi/Maxwell ISA documented by envytools. */
static bool execute_macro(Execution *e) {
    MaxwellChannel *c = e->channel;
    unsigned sub = c->macro_channel, method = c->macro_method;
    unsigned index = (method - METHOD(0x3800)) / 2;
    if (index >= 128 || !c->macro_bound[index]) return fail(c, sub, method, "unbound GPU macro");
    u32 regs[8] = {0, c->macro_args[0]};
    u32 parameter = 1, output = 0, increment = 0;
    bool carry = false, exit_delay = false;
    s32 pc = (s32)c->macro_entries[index], branch_delay = -1;
    for (unsigned budget = 0; budget < 65536 && pc >= 0 && pc < (s32)c->code_position; ++budget) {
        s32 current = pc++;
        u32 word = c->macro_code[current];
        const u32 op = word & 7, dest = (word >> 8) & 7;
        u32 a = regs[(word >> 11) & 7], b = regs[(word >> 14) & 7], result;
        s32 imm = (s32)word >> 14;
        bool stop = exit_delay, in_delay = stop || branch_delay >= 0;
        if (branch_delay >= 0) { pc = branch_delay; branch_delay = -1; }
        if (op == 7) {
            if (in_delay) return fail(c, sub, method, "macro branch in delay slot");
            if ((a != 0) == ((word & 16) != 0)) {
                s32 target = current + imm;
                if (target < 0) return fail(c, sub, method, "macro branch target");
                if (word & 32) pc = target;
                else branch_delay = target;
                continue;
            }
        } else {
            if (op == 0) {
                u64 wide;
                switch ((word >> 17) & 31) {
                case 0: case 1:
                    wide = (u64)a + b + (((word >> 17) & 1) && carry);
                    carry = wide >> 32;
                    result = (u32)wide;
                    break;
                case 2: case 3:
                    wide = (u64)b + (((word >> 17) & 1) && !carry);
                    carry = a >= wide;
                    result = a - (u32)wide;
                    break;
                case 8: result = a ^ b; break;
                case 9: result = a | b; break;
                case 10: result = a & b; break;
                case 11: result = a & ~b; break;
                case 12: result = ~(a & b); break;
                default: return fail(c, sub, method, "macro ALU opcode");
                }
            } else if (op >= 2 && op <= 4) {
                u32 mask = (1u << ((word >> 22) & 31)) - 1;
                u32 from = op == 3 ? a : (word >> 17) & 31;
                u32 to = op == 4 ? a : word >> 27;
                u32 extracted = from < 32 ? (b >> from) & mask : 0;
                result = to < 32 ? extracted << to : 0;
                if (op == 2) result |= a & ~(mask << to);
            } else if (op == 1 || op == 5) {
                result = a + (u32)imm;
                if (op == 5) result = c->registers[sub][result & 4095];
            } else {
                return fail(c, sub, method, "macro instruction opcode");
            }
            const u32 action = (word >> 4) & 7;
            u32 fetched = 0;
            if (action == 0 || action == 3 || action == 5 || action == 6) {
                if (parameter >= c->macro_arg_count) return fail(c, sub, method, "missing macro argument");
                fetched = c->macro_args[parameter++];
            }
            if (dest) regs[dest] = action == 0 || action == 3 || action == 5 ? fetched : result;
            if (action == 2 || action >= 5) {
                output = result & 4095;
                increment = (result >> 12) & 63;
            }
            if (action == 3 || action == 4 || action == 6 || action == 7) {
                u32 sent = action == 6 ? fetched : action == 7 ? (result >> 12) & 63 : result;
                if (output >= METHOD(0x3800)) return fail(c, sub, method, "recursive macro method");
                if (!engine_method(e, sub, output, sent)) return false;
                output = (output + increment) & 4095;
            }
        }
        if (stop) {
            if (parameter != c->macro_arg_count) return fail(c, sub, method, "unused macro arguments");
            return true;
        }
        exit_delay = (word & 128) != 0;
    }
    return fail(c, sub, method, "GPU macro did not terminate");
}

static bool finish_macro(Execution *e) {
    if (!e->channel->macro_arg_count) return true;
    bool ok = execute_macro(e);
    e->channel->macro_arg_count = 0;
    return ok;
}

static bool dispatch(Execution *e, u32 sub, u32 method, u32 value) {
    MaxwellChannel *c = e->channel;
    bool macro = c->classes[sub] == 0xb197 && method >= METHOD(0x3800);
    bool argument = macro && (method & 1);
    if (!argument && !finish_macro(e)) return false;
    if (!macro) return engine_method(e, sub, method, value);
    if (!argument) {
        c->macro_method = method;
        c->macro_channel = sub;
    } else if (!c->macro_arg_count || sub != c->macro_channel || method != c->macro_method + 1) {
        return fail(c, sub, method, "unexpected macro argument");
    }
    if (c->macro_arg_count == sizeof(c->macro_args) / sizeof(c->macro_args[0]))
        return fail(c, sub, method, "too many macro arguments");
    c->macro_args[c->macro_arg_count++] = value;
    return true;
}

bool maxwell_execute(MaxwellChannel *c, const u32 *words, size_t count,
                     MaxwellMemory memory, void *context) {
    MemoryWrap wrap = {memory, context};
    bool metal = metal_gpu_enabled();
    if (metal) metal_gpu_bind_memory(memory, context);
    Execution e = {c, metal ? synced_memory : memory, metal ? (void *)&wrap : context};
    for (size_t i = 0; i < count; ++i) {
        u32 word = words[i];
        if (c->remaining) {
            if (!dispatch(&e, c->subchannel, c->method, word)) return false;
            c->remaining--;
            c->method += c->step;
            c->step = c->next_step;
            continue;
        }
        if (!word) continue;
        c->method = word & 4095;
        c->subchannel = (word >> 13) & 7;
        u32 value = (word >> 16) & 8191;
        switch (word >> 29) {
        case 1: case 3: case 5:
            c->remaining = value;
            c->step = word >> 29 != 3;
            c->next_step = word >> 29 == 1;
            break;
        case 4:
            if (!dispatch(&e, c->subchannel, c->method, value)) return false;
            break;
        default:
            return fail(c, c->subchannel, c->method, "unsupported FIFO packet");
        }
    }
    return true;
}

bool maxwell_finish(MaxwellChannel *c, MaxwellMemory memory, void *context) {
    MemoryWrap wrap = {memory, context};
    bool metal = metal_gpu_enabled();
    if (metal) metal_gpu_bind_memory(memory, context);
    Execution e = {c, metal ? synced_memory : memory, metal ? (void *)&wrap : context};
    if (c->remaining) return fail(c, c->subchannel, c->method, "truncated FIFO packet");
    if (!finish_macro(&e)) return false;
    /* End of a guest submission: guest memory must hold every rendered pixel,
       and the guest CPU may change textures before the next one. */
    if (metal) {
        static int eager = -1;
        if (eager < 0) eager = getenv("SWITCHOS_METAL_EAGER") != NULL;
        bool flushed = eager ? metal_gpu_flush() : (metal_gpu_submit(), true);
        metal_gpu_bind_memory(NULL, NULL);  /* the context ends with this submission */
        if (!flushed) return fail(c, 0, 0, "Metal write-back failed");
    }
    maxwell_draw_new_submission();
    return true;
}
