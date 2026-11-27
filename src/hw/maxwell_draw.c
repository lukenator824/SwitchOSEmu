#include "maxwell.h"
#include "surface.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif

#define METHOD(byte) ((byte) / 4)
#define SHADER_WORD_LIMIT 2048
#define VARYING_COMPONENTS 32
#define VARYING_BASE 0x80

typedef struct {
    u64 words[SHADER_WORD_LIMIT];
    u32 literal[SHADER_WORD_LIMIT];
    bool literal_valid[SHADER_WORD_LIMIT];
    bool executed[SHADER_WORD_LIMIT];
    bool min_selected[SHADER_WORD_LIMIT];
    bool varying_control, may_discard;
    unsigned count;
} Shader;

typedef struct {
    float x, y;
    float inv_w;
    u32 varying[VARYING_COMPONENTS];
    unsigned varying_mask;
} ScreenVertex;

typedef struct {
    float coord[4];
    ScreenVertex vertex;
} ClipVertex;

typedef struct {
    float inv_w;
    float varying_over_w[VARYING_COMPONENTS];
    unsigned varying_mask;
} FragmentInput;

typedef struct {
    u64 address;
    u32 width, height, pitch, layers;
    u64 layer_stride;
    unsigned format, bytes, block_height, source[4], wrap[2];
    bool linear_layout, linear_filter, normalized, srgb;
    bool constant;
    float rgba[4], border[4];
} Texture;

typedef struct {
    u32 offset;
    Texture texture;
} TextureBinding;

typedef struct {
    TextureBinding bindings[8];
    unsigned count;
    struct {
        const Texture *texture;
        u32 x, y, layer;
        float rgba[16][4];
    } texel_cache[128];
} TextureSet;

static float as_float(u32 bits) {
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static u32 float_bits(float value) {
    u32 bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static double clip_distance(const ClipVertex *v, unsigned plane) {
    if (plane == 6) return (double)v->coord[3] - 0x1p-126;
    double axis = v->coord[plane/2];
    return v->coord[3] + (plane & 1 ? -axis : axis);
}

static ClipVertex clip_intersection(ClipVertex a, ClipVertex b, double da, double db, unsigned plane) {
    double t = da / (da-db);
    ClipVertex point = {0};
    for (unsigned i = 0; i < 4; ++i)
        point.coord[i] = (float)((double)a.coord[i]*(1-t) + (double)b.coord[i]*t);
    if (plane == 6) point.coord[3] = 0x1p-126f;
    else point.coord[plane/2] = plane & 1 ? point.coord[3] : -point.coord[3];
    point.vertex.varying_mask = a.vertex.varying_mask & b.vertex.varying_mask;
    for (unsigned mask = point.vertex.varying_mask; mask; mask &= mask-1) {
        unsigned i = (unsigned)__builtin_ctz(mask);
        float left = as_float(a.vertex.varying[i]), right = as_float(b.vertex.varying[i]);
        point.vertex.varying[i] = float_bits((float)(left + ((double)right-left)*t));
    }
    return point;
}

typedef struct { float sx, sy, tx, ty; } Viewport;

static ScreenVertex to_screen(const ClipVertex *v, Viewport viewport) {
    ScreenVertex result = v->vertex;
    float w = v->coord[3];
    result.x = v->coord[0]/w*viewport.sx + viewport.tx;
    result.y = v->coord[1]/w*viewport.sy + viewport.ty;
    result.inv_w = 1.0f/w;
    return result;
}

enum { CLIPPED_VERTICES = 10 };

static unsigned clip_triangle(const ClipVertex triangle[3], Viewport viewport,
                              ScreenVertex output[CLIPPED_VERTICES]) {
    ClipVertex polygon[2][CLIPPED_VERTICES];
    memcpy(polygon[0],triangle,3*sizeof(*triangle));
    unsigned count = 3;
    /* Clip before the perspective divide, interpolating shader outputs at
       each generated vertex. Each half-space adds at most one vertex. */
    for (unsigned plane = 0; plane < 7 && count; ++plane) {
        ClipVertex *in = polygon[plane & 1], *out = polygon[(plane+1) & 1];
        unsigned written = 0;
        const ClipVertex *previous = &in[count-1];
        double da = clip_distance(previous,plane);
        for (unsigned i = 0; i < count; ++i) {
            const ClipVertex *current = &in[i];
            double db = clip_distance(current,plane);
            if ((da < 0 && db > 0) || (da > 0 && db < 0))
                out[written++] = clip_intersection(*previous,*current,da,db,plane);
            if (db >= 0) out[written++] = *current;
            previous = current;
            da = db;
        }
        count = written;
    }
    for (unsigned i = 0; i < count; ++i)
        output[i] = to_screen(&polygon[1][i],viewport);
    return count;
}

static u64 gpu_address(u32 high, u32 low) {
    return (u64)(high & 255) << 32 | low;
}

static bool load_shader(Shader *shader, MaxwellMemory memory, void *context, u64 address) {
    /* A graphics SPH occupies 80 bytes. The first word of each four-word
       instruction bundle describes scheduling, which is implicit on the CPU. */
    shader->count = 0;
    shader->may_discard = false;
    memset(shader->literal_valid,0,sizeof(shader->literal_valid));
    for (unsigned word = 0; word < SHADER_WORD_LIMIT; ++word) {
        if ((word & 3) == 0) {
            shader->words[shader->count++] = 0;
            continue;
        }
        u64 op;
        if (!memory(context,address+80+word*8,(u8 *)&op,sizeof(op),false)) return false;
        shader->words[shader->count++] = op;
        if ((op & 0xfff0000000000000ULL) == 0xe330000000000000ULL) shader->may_discard = true;
        if (op == 0xe30000000007000fULL) return true;
    }
    return false;
}

static bool read_constant_word(const MaxwellConstantBuffer *buffer, u32 offset, u32 *value,
                               MaxwellMemory memory, void *context) {
    u8 bytes[4];
    if (offset > buffer->size || buffer->size - offset < sizeof(bytes) ||
        !memory(context, buffer->address + offset, bytes, sizeof(bytes), false))
        return false;
    *value = (u32)bytes[0] | (u32)bytes[1] << 8 | (u32)bytes[2] << 16 | (u32)bytes[3] << 24;
    return true;
}

static bool read_constant(Shader *shader, unsigned pc, const MaxwellConstantBuffer *constants,
                          u64 op, u32 *value, MaxwellMemory memory, void *context) {
    if (shader->literal_valid[pc]) {
        *value = shader->literal[pc];
        return true;
    }
    u32 offset = ((op >> 20) & 0x3fff) * 4;
    if ((offset & 0x8000) ||
        !read_constant_word(&constants[(op >> 34) & 31],offset,value,memory,context))
        return false;
    shader->literal[pc] = *value;
    shader->literal_valid[pc] = true;
    return true;
}

static float flush_subnormal(float value) {
    u32 bits = float_bits(value);
    return as_float((bits & 0x7fffffff) < 0x00800000 ? bits & 0x80000000 : bits);
}

static float round_product_toward_zero(float product, float a, float b) {
    if (!isfinite(a) || !isfinite(b) || fabs((double)product) <= fabs((double)a*(double)b))
        return product;
    /* The bit pattern immediately below a nonzero IEEE-754 product has
       the same sign and one less ULP of magnitude, including overflow. */
    return as_float(float_bits(product)-1);
}

static float decode_bc4(const u8 block[8], unsigned x, unsigned y) {
    u64 selectors = 0;
    for (unsigned i = 0; i < 6; ++i) selectors |= (u64)block[i+2] << (i*8);
    unsigned index = (selectors >> ((y*4+x)*3)) & 7;
    if (index < 2) return block[index] / 255.0f;
    if (block[0] > block[1]) return ((8-index)*block[0] + (index-1)*block[1]) / (7*255.0f);
    if (index >= 6) return index == 7 ? 1.0f : 0.0f;
    return ((6-index)*block[0] + (index-1)*block[1]) / (5*255.0f);
}

static void decode_texel(const Texture *texture, const u8 block[16], bool compressed,
                         unsigned x, unsigned y, float rgba[4]) {
    float source[8] = {0,0,0,0,0,1,0,1};
    if (compressed) {
        source[2] = decode_bc4(block,x&3,y&3);
        if (texture->format == 0x28) source[3] = decode_bc4(block+8,x&3,y&3);
    } else {
        unsigned components = texture->format == 0x07 ? 3 : texture->bytes;
        for (unsigned i = 0; i < components; ++i)
            source[i+2] = block[i] / 255.0f;
    }
    if (texture->srgb)
        for (unsigned i = 2; i < 5; ++i)
            source[i] = source[i] <= 0.04045f ? source[i]/12.92f :
                        powf((source[i]+0.055f)/1.055f,2.4f);
    for (unsigned i = 0; i < 4; ++i) rgba[i] = source[texture->source[i]];
}

static bool read_texels(const Texture *texture, u32 x, u32 y, u32 layer, float rgba[][4], unsigned count,
                        MaxwellMemory memory, void *context) {
    bool compressed = texture->format == 0x27 || texture->format == 0x28;
    u32 col = (compressed ? x/4 : x) * texture->bytes;
    u32 row = compressed ? y/4 : y;
    u64 offset = texture->linear_layout ? (u64)row*texture->pitch+col :
        surface_block_linear_offset(col,row,texture->pitch,texture->block_height);
    u8 block[16];
    if (!memory(context,texture->address+layer*texture->layer_stride+offset,block,texture->bytes,false)) return false;
    for (unsigned i = 0; i < count; ++i)
        decode_texel(texture,block,compressed,(x+i)&3,(y+i/4)&3,rgba[i]);
    return true;
}

typedef float Texel[4];

static const Texel *cached_texels(TextureSet *textures, unsigned binding, u32 x, u32 y, u32 layer,
                                  MaxwellMemory memory, void *context) {
    const Texture *texture = &textures->bindings[binding].texture;
    bool compressed = texture->format == 0x27 || texture->format == 0x28;
    u32 col = compressed ? x >> 2 : x, row = compressed ? y >> 2 : y;
    unsigned index = (col + row*29 + binding*41 + layer*61) %
        (sizeof(textures->texel_cache)/sizeof(textures->texel_cache[0]));
    if (textures->texel_cache[index].texture != texture ||
        textures->texel_cache[index].x != col || textures->texel_cache[index].y != row ||
        textures->texel_cache[index].layer != layer) {
        if (!read_texels(texture,compressed ? col*4 : col,compressed ? row*4 : row,layer,
                         textures->texel_cache[index].rgba,compressed ? 16 : 1,memory,context))
            return NULL;
        textures->texel_cache[index].texture = texture;
        textures->texel_cache[index].x = col;
        textures->texel_cache[index].y = row;
        textures->texel_cache[index].layer = layer;
    }
    return textures->texel_cache[index].rgba + (compressed ? (y & 3)*4 + (x & 3) : 0);
}

static bool load_texture(Texture *texture, u32 handle, const u32 *reg,
                         MaxwellMemory memory, void *context) {
    memset(texture,0,sizeof(*texture));
    if (handle == UINT32_MAX) {
        texture->constant = true;
        return true;
    }
    u32 tic_index = handle & 0xfffff;
    u32 tsc_index = reg[METHOD(0x1234)] & 1 ? tic_index : handle >> 20;
    const u32 *header = reg+METHOD(0x1574), *sampler = reg+METHOD(0x155c);
    u32 tic[8], tsc[8];
    if (tic_index > (header[2] & 0x3fffff) || tsc_index > (sampler[2] & 0xfffff) ||
        !memory(context,gpu_address(header[0],header[1])+32ULL*tic_index,(u8 *)tic,sizeof(tic),false) ||
        !memory(context,gpu_address(sampler[0],sampler[1])+32ULL*tsc_index,(u8 *)tsc,sizeof(tsc),false))
        return false;
    unsigned layout = (tic[2] >> 21) & 7, type = (tic[4] >> 23) & 15;
    bool array = type == 5;
    if ((type != 1 && type != 7 && !array) || (layout != 2 && layout != 3) ||
        (!array && (tic[5] & 0x3fff0000)) ||
        (array && (layout != 3 || (tic[3] >> 28) || (tic[2] & 0xe01f0000) || (tic[4] & 0x70000))) ||
        (tic[7] & 0xff) || ((tic[3] >> 28) && type != 7 && ((tsc[1] >> 6) & 3) != 1) ||
        (tsc[0] & 0x200) || (tsc[1] & 0xc00)) return false;
    texture->linear_layout = layout == 2;
    texture->address = gpu_address(tic[2],tic[1] & (layout == 2 ? ~31u : ~511u));
    texture->width = (tic[4] & 0xffff) + 1;
    texture->height = (tic[5] & 0xffff) + 1;
    texture->normalized = (tic[5] >> 31) != 0;
    texture->srgb = (tic[4] & 0x400000) != 0;
    texture->block_height = (tic[3] >> 3) & 7;
    if (!texture->linear_layout && ((tic[3] & 0x1fc7) || texture->block_height > 5)) return false;
    if (tic[0] & 0x80000000) return false;
    texture->format = tic[0] & 127;
    switch (texture->format) {
        case 0x07: case 0x08: texture->bytes = 4; break;
        case 0x18: texture->bytes = 2; break;
        case 0x1d: texture->bytes = 1; break;
        case 0x27: texture->bytes = 8; break;
        case 0x28: texture->bytes = 16; break;
        default:
            if (getenv("SWITCHOS_TRACE_SHADERS") || getenv("SWITCHOS_TRACE_TEXTURE"))
                fprintf(stderr, "[GPU] Unsupported texture format: 0x%02x\n", texture->format);
            return false;
    }
    for (unsigned i = 0; i < 4; ++i) {
        if (((tic[0] >> (7+i*3)) & 7) != 2) return false;
        unsigned swizzle = (tic[0] >> (19+i*3)) & 7;
        if (swizzle == 1 || swizzle == 6) return false;
        texture->source[i] = swizzle;
        texture->border[i] = as_float(tsc[4+i]);
    }
    u32 texels_per_row = texture->format >= 0x27 ? (texture->width+3)/4 : texture->width;
    u32 row_bytes = texels_per_row*texture->bytes;
    texture->pitch = texture->linear_layout ? (tic[3] & 0xffff) * 32 : (row_bytes+63) & ~63u;
    if (texture->pitch < row_bytes) return false;
    texture->layers = array ? ((tic[5] >> 16) & 0x3fff) + 1 : 1;
    if (array) {
        u32 rows = texture->format >= 0x27 ? (texture->height+3)/4 : texture->height;
        u32 block_rows = 8u << texture->block_height;
        texture->layer_stride = ((rows+block_rows-1) & ~(block_rows-1)) * (u64)texture->pitch;
    }
    unsigned mag = tsc[1] & 7, min = (tsc[1] >> 4) & 3;
    if (mag != min || (mag != 1 && mag != 2)) return false;
    texture->linear_filter = mag == 2;
    for (unsigned i = 0; i < 2; ++i) {
        texture->wrap[i] = (tsc[0] >> (i*3)) & 7;
        if (texture->wrap[i] > 3) return false;
    }
    if (texture->layers == 1 && texture->width == 1 && texture->height == 1 && texture->wrap[0] != 3 && texture->wrap[1] != 3) {
        if (!read_texels(texture,0,0,0,&texture->rgba,1,memory,context)) return false;
        texture->constant = true;
    }
    return true;
}

static bool wrap_texel(int *index, int size, unsigned mode) {
    if ((unsigned)*index < (unsigned)size) return true;
    if (mode < 2) {
        int period = mode == 1 ? size*2 : size;
        *index %= period;
        if (*index < 0) *index += period;
        if (*index >= size) *index = period - *index - 1;
    } else if (*index < 0 || *index >= size) {
        if (mode == 3) return false;
        *index = *index < 0 ? 0 : size-1;
    }
    return true;
}

static bool sample_texture(TextureSet *textures, u32 offset, float u, float v, u32 layer, float rgba[4],
                           bool *constant_sample,
                           const u32 *reg, const MaxwellConstantBuffer *constants,
                           MaxwellMemory memory, void *context) {
    unsigned binding = 0;
    while (binding < textures->count && textures->bindings[binding].offset != offset) ++binding;
    if (binding >= sizeof(textures->bindings)/sizeof(textures->bindings[0])) return false;
    Texture *texture = &textures->bindings[binding].texture;
    if (binding == textures->count) {
        unsigned slot = reg[METHOD(0x2608)] & 31;
        u32 handle;
        if (!read_constant_word(&constants[slot],offset,&handle,memory,context) ||
            !load_texture(texture,handle,reg,memory,context)) return false;
        textures->bindings[binding].offset = offset;
        ++textures->count;
    }
    if (constant_sample) *constant_sample = texture->constant;
    if (texture->constant) {
        memcpy(rgba,texture->rgba,sizeof(texture->rgba));
        return true;
    }
    if (!isfinite(u) || !isfinite(v)) return false;
    if (layer >= texture->layers) layer = texture->layers-1;
    float coords[2] = {u,v};
    const int size[] = {(int)texture->width,(int)texture->height};
    int base[2];
    float fraction[2];
    unsigned steps = texture->linear_filter ? 2 : 1;
    for (unsigned i = 0; i < 2; ++i) {
        float coord = texture->normalized ? coords[i] * size[i] : coords[i];
        if (!isfinite(coord)) return false;
        unsigned mode = texture->wrap[i];
        if (mode < 2) {
            float period = (float)(mode == 1 ? size[i]*2 : size[i]);
            if (!(coord >= 0 && coord < period)) coord = fmodf(coord,period);
        }
        else coord = fmaxf(-2.0f,fminf(coord,(float)size[i]+2));
        coord -= texture->linear_filter ? 0.5f : 0.0f;
        base[i] = (int)floorf(coord);
        fraction[i] = steps == 1 ? 0.0f : coord - base[i];
    }
    memset(rgba,0,4*sizeof(float));
    int x[2] = {base[0],base[0]+1}, y[2] = {base[1],base[1]+1};
    bool x_valid[2], y_valid[2];
    for (unsigned i = 0; i < steps; ++i) {
        x_valid[i] = wrap_texel(&x[i],size[0],texture->wrap[0]);
        y_valid[i] = wrap_texel(&y[i],size[1],texture->wrap[1]);
    }
    if (steps == 2 && texture->format >= 0x27 && x_valid[0] && y_valid[0] &&
        x_valid[1] && y_valid[1] && x[1] == x[0]+1 && y[1] == y[0]+1 &&
        (x[0] & 3) != 3 && (y[0] & 3) != 3) {
        const Texel *texel = cached_texels(textures,binding,x[0],y[0],layer,memory,context);
        if (!texel) return false;
        /* Those four taps are in a single cached 4x4 block. */
        float w0 = (1-fraction[0])*(1-fraction[1]), w1 = fraction[0]*(1-fraction[1]);
        float w2 = (1-fraction[0])*fraction[1], w3 = fraction[0]*fraction[1];
        for (unsigned c = 0; c < 4; ++c)
            rgba[c] = texel[0][c]*w0 + texel[1][c]*w1 + texel[4][c]*w2 + texel[5][c]*w3;
        return true;
    }
    for (unsigned j = 0; j < steps; ++j) {
        for (unsigned i = 0; i < steps; ++i) {
            const float *texel = texture->border;
            if (x_valid[i] && y_valid[j]) {
                const Texel *cached = cached_texels(textures,binding,x[i],y[j],layer,memory,context);
                if (!cached) return false;
                texel = *cached;
            }
            if (!texel) return false;
            float weight = (i ? fraction[0] : 1-fraction[0]) * (j ? fraction[1] : 1-fraction[1]);
            for (unsigned c = 0; c < 4; ++c) rgba[c] += texel[c]*weight;
        }
    }
    return true;
}

/* Geometry-shader execution context. The GS reads the input primitive's VS
   outputs (ISBERD -> vertex index, ALD indexed by it), writes output-vertex
   attributes (AST into attr[]), and emits vertices (OUT) forming a strip. */
typedef struct { float pos[4]; u32 var[VARYING_COMPONENTS]; unsigned mask; bool cut_before; } GeoVertex;
typedef struct {
    const float (*in_pos)[4];                 /* [input_count][4] clip-space position */
    const u32 (*in_var)[VARYING_COMPONENTS];  /* [input_count][varying] */
    const unsigned *in_mask;                  /* [input_count] varying masks */
    unsigned input_count;
    u32 attr[256];                            /* current output vertex, indexed by byte-offset/4 */
    unsigned written_mask;                    /* which varying components AST has written */
    GeoVertex *out;
    unsigned out_count, out_max;
    bool cut_pending;
} GeometryExec;

/* The fragment output is R0-R3. Vertex output includes the first user varying. */
static bool execute_shader(Shader *shader, const u32 vertex_input[4], u32 vertex_index, u32 instance,
                           u32 output[4], u64 *unsupported, const MaxwellConstantBuffer *constants,
                           MaxwellMemory memory, void *context, ScreenVertex *vertex,
                           const FragmentInput *fragment, const u32 *reg, TextureSet *textures,
                           bool *uniform_output, bool *discarded, GeometryExec *geo) {
    u32 r[256] = {0};
    bool predicates[8] = { [7] = true };
    bool carry = false, varying_carry = false;
    /* Track dependence on interpolation only during draw preflight. Fall back
       to per-fragment execution if varying data can change control flow. */
    bool varying[256], varying_predicate[8];
    if (uniform_output) {
        memset(varying, 0, sizeof(varying));
        memset(varying_predicate, 0, sizeof(varying_predicate));
        memset(shader->executed,0,sizeof(shader->executed));
        shader->varying_control = false;
        *uniform_output = true;
    }
    unsigned positions = 0;
    unsigned sync_targets[32], sync_depth = 0;
    unsigned break_targets[32], break_depth = 0;
    unsigned i = 0;
    for (unsigned steps = 0; i < shader->count && steps < SHADER_WORD_LIMIT * 4; ++steps) {
        if (!(i & 3)) {
            ++i;
            continue;
        }
        unsigned pc = i++;
        u64 op = shader->words[pc];
        *unsupported = op;
        unsigned dst = op & 255;
        unsigned a = (op >> 8) & 255;
        unsigned b = (op >> 20) & 255;
        unsigned pred = (op >> 16) & 15;
        u64 instruction = op & 0xfff0000000000000ULL;
        if (instruction == 0xe290000000000000ULL || instruction == 0xe2a0000000000000ULL) {
            if (op & 32) return false; /* Indirect target. */
            s32 displacement = (op >> 20) & 0xffffff;
            if (displacement & 0x800000) displacement -= 0x1000000;
            s64 target = (s64)i + displacement / 8;
            unsigned *depth = instruction == 0xe290000000000000ULL ? &sync_depth : &break_depth;
            unsigned *targets = instruction == 0xe290000000000000ULL ? sync_targets : break_targets;
            if (displacement % 8 || target < 0 || target >= shader->count || *depth >= 32) return false;
            targets[(*depth)++] = (unsigned)target;
            if (uniform_output) shader->varying_control = true;
            continue;
        }
        if (uniform_output && varying_predicate[pred & 7]) {
            shader->varying_control = true;
            *uniform_output = false;
        }
        if (predicates[pred & 7] == (pred >= 8)) continue;
        if (uniform_output) shader->executed[pc] = true;
        if ((op & 0xfffffffffff0ffffULL) == 0xf0f800000000000fULL) {
            if (!sync_depth) return false;
            i = sync_targets[--sync_depth];
            continue;
        }
        if ((op & 0xfffffffffff0ffffULL) == 0xe34000000000000fULL) {
            if (!break_depth) return false;
            i = break_targets[--break_depth];
            while (sync_depth && sync_targets[sync_depth-1] <= i) --sync_depth;
            continue;
        }
        if ((op & 0xfffffffffff00000ULL) == 0x5080000000800000ULL ||
            (op & 0xfffffffffff00000ULL) == 0x5080000000300000ULL ||
            (op & 0xfffffffffff00000ULL) == 0x5080000000200000ULL) {
            float x = as_float(r[a]);
            unsigned function = (op >> 20) & 15;
            float value = function == 8 ? sqrtf(x) : function == 3 ? log2f(x) : exp2f(x);
            if (dst != 255) r[dst] = float_bits(value);
            if (uniform_output && dst != 255) varying[dst] = varying[a];
            continue;
        }
        if ((op & 0xfffffffffff0ffffULL) == 0xe33000000000000fULL && discarded) {
            *discarded = true;
            memset(output,0,4*sizeof(*output));
            *unsupported = 0;
            return true;
        }
        if ((op & 0xfffffffffff0ffffULL) == 0xe30000000000000fULL) {
            if (!vertex_input) memcpy(output,r,4*sizeof(u32));
            if (uniform_output && (varying[0] || varying[1] || varying[2] || varying[3]))
                *uniform_output = false;
            bool complete = !vertex_input || positions == 15;
            if (complete) *unsupported = 0;
            return complete;
        }
        if ((op & 0xfff000000000ff00ULL) == 0x010000000000f000ULL) {
            if (dst != 255) r[dst] = (u32)(op >> 20);
            if (uniform_output && dst != 255) varying[dst] = false;
            continue;
        }
        if ((op & 0xfff807fff000ff00ULL) == 0x5c98078000000000ULL) {
            if (dst != 255) r[dst] = r[b];
            if (uniform_output && dst != 255) varying[dst] = varying[b];
            continue;
        }
        if ((op & 0xffffff800000ff00ULL) == 0x4c98078000000000ULL) {
            u32 value;
            if (!read_constant(shader,pc,constants,op,&value,memory,context)) return false;
            if (dst != 255) r[dst] = value;
            if (uniform_output && dst != 255) varying[dst] = false;
            continue;
        }
        if ((op & 0xff00000000000000ULL) == 0x1e00000000000000ULL) {
            if (op & 0x0050000000000000ULL) return false;
            float x = as_float(r[a]), y = as_float((u32)(op >> 20));
            bool ftz = (op & (1ULL << 53)) != 0;
            float result = ftz ? flush_subnormal(flush_subnormal(x)*flush_subnormal(y)) : x*y;
            if (op & (1ULL << 55)) result = fminf(1.0f,fmaxf(0.0f,result));
            if (dst != 255) r[dst] = float_bits(result);
            if (uniform_output && dst != 255) varying[dst] = varying[a];
            continue;
        }
        u64 opcode = op & 0xfff8000000000000ULL;
        u64 compare_opcode = op & 0xfff0000000000000ULL;
        bool fsetp_immediate = (op & 0xfef0000000000000ULL) == 0x36b0000000000000ULL;
        bool isetp_immediate = (op & 0xfef0000000000000ULL) == 0x3660000000000000ULL;
        bool compare_float = compare_opcode == 0x4bb0000000000000ULL ||
                             compare_opcode == 0x5bb0000000000000ULL || fsetp_immediate;
        bool compare_int = compare_opcode == 0x4b60000000000000ULL ||
                           compare_opcode == 0x5b60000000000000ULL || isetp_immediate;
        if (compare_float || compare_int) {
            bool register_rhs = (op >> 60) == 5;
            u32 rhs = r[b];
            if ((op >> 60) == 4 && !read_constant(shader,pc,constants,op,&rhs,memory,context)) return false;
            if (fsetp_immediate)
                rhs = ((u32)(op >> 20) & 0x7ffff) << 12 | ((u32)(op >> 25) & 0x80000000u);
            if (isetp_immediate) {
                rhs = (op >> 20) & 0x7ffff;
                if (op & (1ULL << 56)) rhs |= 0xfff80000;
            }
            bool cmp;
            if (compare_float) {
                float x = as_float(r[a]), y = as_float(rhs);
                if (op & (1ULL << 7)) x = fabsf(x);
                if (op & (1ULL << 44)) y = fabsf(y);
                if (op & (1ULL << 43)) x = -x;
                if (op & (1ULL << 6)) y = -y;
                if (op & (1ULL << 47)) { x = flush_subnormal(x); y = flush_subnormal(y); }
                unsigned relation = isnan(x) || isnan(y) ? 8 : x < y ? 1 : x == y ? 2 : 4;
                cmp = ((op >> 48) & relation) != 0;
            } else {
                if (op & (1ULL << 43)) return false; /* Carry chaining. */
                bool less = op & (1ULL << 48) ? (s32)r[a] < (s32)rhs : r[a] < rhs;
                unsigned relation = less ? 1 : r[a] == rhs ? 2 : 4;
                cmp = ((op >> 49) & relation) != 0;
            }
            unsigned combine = (op >> 45) & 3, source = (op >> 39) & 15;
            if (combine == 3) return false;
            bool input_pred = predicates[source & 7] != (source >= 8);
            unsigned p = (dst >> 3) & 7, q = dst & 7;
            if (p != 7) predicates[p] = combine == 0 ? cmp && input_pred :
                                        combine == 1 ? cmp || input_pred : cmp != input_pred;
            if (q != 7) predicates[q] = combine == 0 ? !cmp && input_pred :
                                        combine == 1 ? !cmp || input_pred : (!cmp) != input_pred;
            if (uniform_output) {
                bool depends = varying[a] || varying_predicate[source & 7] ||
                               (register_rhs && varying[b]);
                if (p != 7) varying_predicate[p] = depends;
                if (q != 7) varying_predicate[q] = depends;
            }
            continue;
        }
        bool branch = (op & 0xfffff0000000ffffULL) == 0xe24000000000000fULL;
        bool branch_register = (op & 0xfffff000000000ffULL) == 0xe25000000000000fULL;
        if (branch || branch_register) {
            if (uniform_output) shader->varying_control = true;
            if (uniform_output && branch_register && varying[a]) *uniform_output = false;
            s32 displacement = (op >> 20) & 0xffffff;
            if (displacement & 0x800000) displacement -= 0x1000000;
            s64 relative = displacement + (branch_register ? (s64)(s32)r[a] : 0);
            s64 target = i + relative / 8;
            if (relative % 8 || target < 0 || (u64)target >= shader->count)
                return false;
            i = (unsigned)target;
            continue;
        }
        if (opcode == 0x4c40000000000000ULL ||
            (op & 0xfef8000000000000ULL) == 0x3840000000000000ULL) {
            /* LOP without carry chaining or condition-code update. */
            if (op & ((1ULL << 43) | (1ULL << 47))) return false;
            u32 operand = (op >> 20) & 0x7ffff;
            if (opcode == 0x4c40000000000000ULL &&
                !read_constant(shader,pc,constants,op,&operand,memory,context)) return false;
            if ((op >> 60) == 3 && (op & (1ULL << 56))) operand |= 0xfff80000;
            u32 lhs = op & (1ULL << 39) ? ~r[a] : r[a];
            if (op & (1ULL << 40)) operand = ~operand;
            unsigned logic = (op >> 41) & 3;
            u32 value = logic == 0 ? lhs & operand : logic == 1 ? lhs | operand :
                        logic == 2 ? lhs ^ operand : operand;
            unsigned p = (op >> 48) & 7;
            unsigned condition = (op >> 44) & 3;
            if (p != 7 && condition)
                predicates[p] = condition == 1 || (condition == 2 ? value == 0 : value != 0);
            if (uniform_output) {
                bool depends = varying[a] && logic != 3;
                if (p != 7 && condition) varying_predicate[p] = condition != 1 && depends;
                if (dst != 255) varying[dst] = depends;
            }
            if (dst != 255) r[dst] = value;
            continue;
        }
        if (opcode == 0x4c10000000000000ULL || opcode == 0x5c10000000000000ULL ||
            (opcode & 0xfef8000000000000ULL) == 0x3810000000000000ULL) {
            if (op & (1ULL << 50)) return false; /* Saturating addition. */
            bool extend = (op & (1ULL << 43)) != 0;
            if ((op & 0x0003000000000000ULL) && (extend || (op & (1ULL << 47)))) return false;
            u32 lhs = r[a], rhs = r[b];
            if ((op >> 60) == 4 && !read_constant(shader,pc,constants,op,&rhs,memory,context)) return false;
            if ((op >> 60) == 3) {
                rhs = (op >> 20) & 0x7ffff;
                if (op & (1ULL << 56)) rhs |= 0xfff80000;
            }
            if (op & (1ULL << 49)) lhs = 0u-lhs;
            if (op & (1ULL << 48)) rhs = 0u-rhs;
            u64 sum = (u64)lhs + rhs + (extend && carry);
            if (dst != 255) r[dst] = (u32)sum;
            bool depends = uniform_output && (varying[a] || ((op >> 60) == 5 && varying[b]) ||
                                              (extend && varying_carry));
            if (op & (1ULL << 47)) {
                carry = sum > UINT32_MAX;
                varying_carry = depends;
            }
            if (uniform_output && dst != 255) varying[dst] = depends;
            continue;
        }
        if (opcode == 0xeed0000000000000ULL) {
            /* Global loads use the same mapped GPU address space as vertices and textures. */
            unsigned kind = (op >> 48) & 7;
            bool extended = (op & (1ULL << 45)) != 0;
            unsigned lanes = kind >= 4 && kind <= 6 ? 1u << (kind-4) : 0;
            if (!lanes || dst+lanes > 255 || (extended && a >= 254)) return false;
            u64 address = r[a];
            if (extended) address |= (u64)(r[a+1] & 255) << 32;
            s32 offset = (op >> 20) & 0xffffff;
            if (offset & 0x800000) offset -= 0x1000000;
            address += (s64)offset;
            if (!extended) address = (u32)address;
            if (!memory(context,address,(u8 *)&r[dst],lanes*4,false)) return false;
            if (uniform_output)
                for (unsigned lane = 0; lane < lanes; ++lane) varying[dst+lane] = true;
            continue;
        }
        /* Dependency barriers are satisfied by synchronous loads and stores. */
        if (opcode == 0xf0f0000000000000ULL) continue;
        if ((op & 0xfff0000000000000ULL) == 0x0400000000000000ULL) {
            if (dst != 255) r[dst] = r[a] & (u32)(op >> 20);
            if (uniform_output && dst != 255) varying[dst] = varying[a];
            continue;
        }
        if ((op & 0xfffeff8000000000ULL) == 0x3828000000000000ULL) {
            unsigned shift = (op >> 20) & 0x7ffff;
            bool signed_shift = (op & (1ULL << 48)) != 0;
            if (dst != 255)
                r[dst] = signed_shift ? (u32)((s32)r[a] >> (shift > 31 ? 31 : shift)) :
                         shift > 31 ? 0 : r[a] >> shift;
            if (uniform_output && dst != 255) varying[dst] = varying[a];
            continue;
        }
        if ((op & 0xfffff9fff000d300ULL) == 0x5cb8000000000200ULL) {
            unsigned size = (a >> 2) & 3, byte = (op >> 41) & 3;
            if (size == 3 || byte + (1u << size) > 4) return false;
            u32 value = r[b] >> (byte*8);
            unsigned bits = 8u << size;
            value &= UINT32_MAX >> (32-bits);
            if (a & 32) {
                u32 sign = 1u << (bits-1);
                value = (value ^ sign) - sign;
            }
            if (dst != 255) r[dst] = float_bits((a & 32) ? (float)(s32)value : (float)value);
            if (uniform_output && dst != 255) varying[dst] = varying[b];
            continue;
        }
        if ((op & 0xffffff8000000000ULL) == 0x3800000000000000ULL) {
            /* BFE.U32, immediate position and width. */
            unsigned position = b, length = (op >> 28) & 255;
            if (position >= 32) length = 0;
            else if (length > 32-position) length = 32-position;
            u32 value = length ? (r[a] >> position) & (UINT32_MAX >> (32-length)) : 0;
            if (dst != 255) r[dst] = value;
            if (uniform_output && dst != 255) varying[dst] = varying[a];
            continue;
        }
        if ((op & 0xfff0000000000000ULL) == 0x1c00000000000000ULL) {
            if (dst != 255) r[dst] = r[a] + (u32)(op >> 20);
            if (uniform_output && dst != 255) varying[dst] = varying[a];
            continue;
        }
        if ((op & 0xffffff8000000000ULL) == 0x3820038000000000ULL) {
            /* IMNMX.U32 minimum selected by PT. */
            u32 limit = (op >> 20) & 0x7ffff;
            if (dst != 255) r[dst] = r[a] < limit ? r[a] : limit;
            if (uniform_output && dst != 255) varying[dst] = varying[a];
            continue;
        }
        if ((op & 0xfffffffffff00000ULL) == 0x5080000000400000ULL) {
            if (dst != 255) r[dst] = float_bits(1.0f/as_float(r[a]));
            if (uniform_output && dst != 255) varying[dst] = varying[a];
            continue;
        }
        if ((op & 0xfffffffff000ff00ULL) == 0x5cb0100000000900ULL) {
            /* F2I.FTZ.U16.F32 rounds to nearest even and clamps to the destination range. */
            float value = nearbyintf(flush_subnormal(as_float(r[b])));
            if (dst != 255) r[dst] = !(value > 0) ? 0 : value >= 65535 ? 65535 : (u32)value;
            if (uniform_output && dst != 255) varying[dst] = varying[b];
            continue;
        }
        if ((op & 0xfffffffff000ff00ULL) == 0x5cb0118000001a00ULL) {
            /* F2I.FTZ.S32.F32.FLOOR. */
            float value = floorf(flush_subnormal(as_float(r[b])));
            if (!isfinite(value) || value < -0x1p31f || value >= 0x1p31f) return false;
            if (dst != 255) r[dst] = (u32)(s32)value;
            if (uniform_output && dst != 255) varying[dst] = varying[b];
            continue;
        }
        if (opcode == 0x5c18000000000000ULL || (opcode & 0xfef8000000000000ULL) == 0x3818000000000000ULL) {
            if (op & (1ULL << 47)) return false;
            bool immediate = (op >> 60) == 3;
            u32 lhs = r[a] << ((op >> 39) & 31);
            u32 rhs = immediate ? (u32)((op >> 20) & 0x7ffff) : r[b];
            if (immediate && (op & (1ULL << 56))) rhs |= 0xfff80000;
            if (op & (1ULL << 49)) lhs = 0u-lhs;
            if (op & (1ULL << 48)) rhs = 0u-rhs;
            if (dst != 255) r[dst] = lhs + rhs;
            if (uniform_output && dst != 255) varying[dst] = varying[a] || (!immediate && varying[b]);
            continue;
        }
        if ((op & 0xffffff8000000000ULL) == 0x3848000000000000ULL) {
            u32 shift = (op >> 20) & 0x7ffff;
            if (dst != 255) r[dst] = shift >= 32 ? 0 : r[a] << shift;
            if (uniform_output && dst != 255) varying[dst] = varying[a];
            continue;
        }
        if ((op & 0xfffff00000000000ULL) == 0xef95000000000000ULL ||
            (op & 0xfffff00000000000ULL) == 0xef94000000000000ULL) {
            /* LD.B32/B64 using a constant-buffer index and indirect byte offset. */
            unsigned lanes = 1 + ((op >> 48) & 1);
            unsigned base = (op >> 36) & 31;
            unsigned slot = (base + (r[a] >> 16)) & 31;
            u32 offset = (r[a] & 0xffff) + (u32)(s32)(s16)((op >> 20) & 0xffff);
            if (dst+lanes > 255) return false;
            for (unsigned lane = 0; lane < lanes; ++lane)
                if (!read_constant_word(&constants[slot],offset+4*lane,&r[dst+lane],memory,context))
                    return false;
            if (uniform_output) {
                bool depends = varying[a];
                for (unsigned lane = 0; lane < lanes; ++lane) varying[dst+lane] = depends;
            }
            continue;
        }
        if ((op & 0xfffff980000000ffULL) == 0x38f0000000000000ULL) {
            /* R2P with an immediate predicate mask and selected source byte. */
            unsigned value = r[a] >> (((op >> 41) & 3)*8);
            unsigned mask = (op >> 20) & 127;
            for (unsigned p = 0; p < 7; ++p) {
                if (!(mask & (1u << p))) continue;
                predicates[p] = (value & (1u << p)) != 0;
                if (uniform_output) varying_predicate[p] = varying[a];
            }
            continue;
        }
        bool multiply = opcode == 0x4c68000000000000ULL || opcode == 0x5c68000000000000ULL;
        bool add = opcode == 0x4c58000000000000ULL || opcode == 0x5c58000000000000ULL ||
                   (opcode & 0xfef8000000000000ULL) == 0x3858000000000000ULL;
        bool minmax = opcode == 0x5c60000000000000ULL || opcode == 0x4c60000000000000ULL ||
                      (opcode & 0xfef8000000000000ULL) == 0x3860000000000000ULL;
        bool register_fma = (op & 0xff80000000000000ULL) == 0x5980000000000000ULL;
        bool fma = (op & 0xff80000000000000ULL) == 0x4980000000000000ULL ||
                   (op & 0xff80000000000000ULL) == 0x5180000000000000ULL || register_fma;
        if (multiply || add || fma || minmax) {
            u64 modifiers = op & 0x007fff8000000000ULL;
            bool ftz;
            bool round_to_zero = false;
            u32 operand;
            float x = as_float(r[a]), y, z = 0;
            if (fma) {
                if (modifiers & 0x0058800000000000ULL) return false;
                if (register_fma) {
                    if (op & 0x0000007ff0000000ULL) return false;
                    operand = r[b];
                } else if (!read_constant(shader,pc,constants,op,&operand,memory,context)) {
                    return false;
                }
                y = as_float(operand);
                z = as_float(r[(op >> 39) & 255]);
                if (!register_fma && (op >> 60) == 5) {
                    float swap = y;
                    y = z;
                    z = swap;
                }
                if (op & (1ULL << 48)) y = -y;
                if (op & (1ULL << 49)) z = -z;
                ftz = (op & (1ULL << 53)) != 0;
            } else {
                unsigned rounding = minmax ? 0 : (op >> 39) & 3;
                if ((op & (1ULL << 47)) || (rounding != 0 && !(multiply && rounding == 3)))
                    return false;
                round_to_zero = rounding == 3;
                if ((op >> 60) == 4) {
                    if (!read_constant(shader,pc,constants,op,&operand,memory,context)) return false;
                } else if ((op >> 60) == 3) {
                    operand = ((u32)(op >> 20) & 0x7ffff) << 12 | ((u32)(op >> 25) & 0x80000000);
                } else {
                    if (op & 0x0000007ff0000000ULL) return false;
                    operand = r[b];
                }
                y = as_float(operand);
                ftz = (op & (1ULL << 44)) != 0;
                if (multiply) {
                    if (op & 0x00002e0000000000ULL) return false;
                    if (op & (1ULL << 48)) y = -y;
                } else {
                    if (op & (1ULL << 46)) x = fabsf(x);
                    if (op & (1ULL << 49)) y = fabsf(y);
                    if (op & (1ULL << 48)) x = -x;
                    if (op & (1ULL << 45)) y = -y;
                }
            }
            if (ftz) {
                x = flush_subnormal(x);
                y = flush_subnormal(y);
                z = flush_subnormal(z);
            }
            float value;
            if (minmax) {
                unsigned p = (op >> 39) & 15;
                bool min = predicates[p & 7] != (p >= 8);
                if (uniform_output) {
                    shader->min_selected[pc] = min;
                    if (varying_predicate[p & 7]) shader->varying_control = true;
                }
                value = min ? fminf(x,y) : fmaxf(x,y);
            } else {
                value = fma ? fmaf(x,y,z) : multiply ? x*y : x+y;
            }
            if (round_to_zero) value = round_product_toward_zero(value,x,y);
            if (ftz) value = flush_subnormal(value);
            if (op & (1ULL << 50)) value = fminf(1.0f,fmaxf(0.0f,value));
            if (dst != 255) r[dst] = float_bits(value);
            if (uniform_output && dst != 255) {
                bool b_is_register = fma ? register_fma : (op >> 60) == 5;
                varying[dst] = varying[a] || (b_is_register && varying[b]) ||
                    (fma && varying[(op >> 39) & 255]) ||
                    (minmax && varying_predicate[(op >> 39) & 7]);
            }
            continue;
        }
        if (!vertex_input &&
            ((op & 0xffffffc00fffff00ULL) == 0xe003ff800ff7ff00ULL ||
             (op & 0xffffffc0000fff00ULL) == 0xe043ff800007ff00ULL)) {
            /* Center-sampled IPA, either passing the interpolant or multiplying it by Rb. */
            if (!fragment) return false;
            unsigned attribute = (op >> 28) & 1023;
            float value = fragment->inv_w;
            if (attribute != 0x7c) {
                if (attribute < VARYING_BASE || attribute >= VARYING_BASE + VARYING_COMPONENTS*4 || (attribute & 3))
                    return false;
                unsigned component = (attribute - VARYING_BASE) / 4;
                if (!(fragment->varying_mask & (1u << component))) return false;
                value = fragment->varying_over_w[component];
            }
            if (op & (1ULL << 54)) value *= as_float(r[b]);
            if (dst != 255) r[dst] = float_bits(value);
            if (uniform_output && dst != 255) varying[dst] = true;
            continue;
        }
        u64 texture_opcode = op & 0xfffc000000000000ULL;
        bool array_sample = texture_opcode == 0xd8f0000000000000ULL;
        if (!vertex_input && (array_sample || texture_opcode == 0xd830000000000000ULL)) {
            /* 2D arrays take the layer before U in the first source register pair. */
            unsigned other = (op >> 28) & 255;
            u32 offset = ((op >> 36) & 0x1fff) * 4;
            float rgba[4];
            bool constant_sample;
            if (dst >= 254 || other >= 254 || (array_sample && a == 255) || !textures ||
                !sample_texture(textures,offset,as_float(r[a+array_sample]),as_float(r[b]),
                                array_sample ? r[a] & 0xffff : 0,rgba,
                                uniform_output ? &constant_sample : NULL,reg,constants,memory,context))
                return false;
            r[dst] = float_bits(rgba[0]);
            r[dst+1] = float_bits(rgba[1]);
            r[other] = float_bits(rgba[2]);
            r[other+1] = float_bits(rgba[3]);
            if (uniform_output) {
                varying[dst] = varying[dst+1] = !constant_sample;
                varying[other] = varying[other+1] = !constant_sample;
            }
            continue;
        }
        if (vertex_input && a == 255 && ((op >> 39) & 255) == 255 &&
            !(op & 0x0000000180000000ULL) &&
            (opcode == 0xefd8000000000000ULL || opcode == 0xeff0000000000000ULL)) {
            unsigned attribute = (op >> 20) & 1023;
            unsigned lanes = 1 + ((op >> 47) & 3);
            bool store = opcode == 0xeff0000000000000ULL;
            if (!store && (attribute == 0x2f8 || attribute == 0x2fc) &&
                attribute + lanes*4 <= 0x300 && dst + lanes <= 255) {
                r[dst] = attribute == 0x2fc ? vertex_index : instance;
                if (lanes == 2) r[dst+1] = vertex_index;
                continue;
            }
            bool varying = store && attribute >= VARYING_BASE && attribute < VARYING_BASE + VARYING_COMPONENTS*4;
            unsigned base = varying ? VARYING_BASE : store ? 0x70 : 0x80;
            if (attribute < base || (attribute - base) % 4 ||
                (attribute - base) / 4 + lanes > (varying ? VARYING_COMPONENTS : 4) ||
                dst + lanes > 255) return false;
            unsigned component = (attribute - base) / 4;
            for (unsigned j = 0; j < lanes; ++j) {
                if (varying) {
                    vertex->varying[component+j] = r[dst+j];
                    vertex->varying_mask |= 1u << (component+j);
                } else if (store) {
                    output[component+j] = r[dst+j];
                    positions |= 1u << (component+j);
                } else {
                    r[dst+j] = vertex_input[component+j];
                }
            }
            continue;
        }
        /* General MOV32I (dst = imm32), including the condition-code variants
           the earlier strict handler misses. Safe for every shader stage. */
        if ((op & 0xfff0000000000000ULL) == 0x0100000000000000ULL) {
            if (dst != 255) r[dst] = (u32)(op >> 20);
            continue;
        }
        if (geo) {
            u64 geo_op = op & 0xfff8000000000000ULL;
            if (geo_op == 0xefd0000000000000ULL) { /* ISBERD: identity -> input vertex index */
                unsigned srcA = (op >> 8) & 0xff;
                if (dst != 255) r[dst] = srcA == 255 ? 0 : r[srcA];
                continue;
            }
            if (geo_op == 0xefd8000000000000ULL) { /* ALD: load input-vertex attribute */
                unsigned attribute = (op >> 20) & 0x3ff;
                unsigned lanes = 1 + ((op >> 47) & 3);
                unsigned vreg = (op >> 39) & 0xff;
                unsigned vidx = vreg == 255 ? 0 : r[vreg];
                if (vidx >= geo->input_count) vidx = geo->input_count - 1;
                for (unsigned j = 0; j < lanes && dst+j < 255; ++j) {
                    unsigned o = attribute + 4*j;
                    u32 val = 0;
                    if (o >= 0x70 && o < 0x80) val = float_bits(geo->in_pos[vidx][(o-0x70)/4]);
                    else if (o >= VARYING_BASE && o < VARYING_BASE + VARYING_COMPONENTS*4) {
                        unsigned c = (o - VARYING_BASE)/4;
                        val = (geo->in_mask[vidx] & (1u << c)) ? geo->in_var[vidx][c] : 0;
                    }
                    r[dst+j] = val;
                }
                continue;
            }
            if (geo_op == 0xeff0000000000000ULL) { /* AST: store output-vertex attribute */
                unsigned attribute = (op >> 20) & 0x3ff;
                unsigned lanes = 1 + ((op >> 47) & 3);
                unsigned src = op & 0xff;
                for (unsigned j = 0; j < lanes; ++j) {
                    unsigned o = attribute + 4*j;
                    if (o/4 < 256) geo->attr[o/4] = r[src+j];
                    if (o >= VARYING_BASE && o < VARYING_BASE + VARYING_COMPONENTS*4)
                        geo->written_mask |= 1u << ((o - VARYING_BASE)/4);
                }
                continue;
            }
            if (geo_op == 0xfbe0000000000000ULL) { /* OUT.R: emit vertex / cut strip */
                bool emit = (op >> 55) & 1, cut = (op >> 56) & 1;
                if (emit && geo->out_count < geo->out_max) {
                    unsigned n = geo->out_count++;
                    for (unsigned c = 0; c < 4; ++c) geo->out[n].pos[c] = as_float(geo->attr[0x70/4 + c]);
                    geo->out[n].mask = geo->written_mask;
                    for (unsigned c = 0; c < VARYING_COMPONENTS; ++c) geo->out[n].var[c] = geo->attr[VARYING_BASE/4 + c];
                    geo->out[n].cut_before = geo->cut_pending;
                    geo->cut_pending = false;
                }
                if (cut) geo->cut_pending = true;
                continue;
            }
            if ((op & 0xfff8000000000000ULL) == 0xf0c8000000000000ULL) { /* S2R: special register */
                if (dst != 255) r[dst] = 0; /* InvocationId / primitive index = 0 (single invocation) */
                continue;
            }
            if ((op & 0xff00000000000000ULL) == 0x5f00000000000000ULL) { /* VMAD: integer multiply-add (full-word) */
                unsigned sa = (op >> 8) & 0xff, sb = (op >> 20) & 0xff, sc = (op >> 39) & 0xff;
                if (dst != 255) r[dst] = r[sa]*r[sb] + r[sc];
                continue;
            }
        }
        return false;
    }
    return false;
}

/* Decode the common fragment instructions once per draw. Conditional
   instructions are only lowered when preflight proved their predicates
   independent of pixel inputs. Other shaders use the full interpreter. */
typedef enum { F_CONST, F_MOV, F_IPA, F_RCP, F_TEXTURE, F_ADD, F_MUL, F_FMA, F_MIN, F_MAX } FragmentOpcode;
enum {
    F_REG_B = 1, F_REG_C = 2, F_FTZ = 4, F_SAT = 8, F_RZ = 16,
    F_NEG_A = 32, F_NEG_B = 64, F_NEG_C = 128, F_ABS_A = 256, F_ABS_B = 512
};
typedef struct {
    FragmentOpcode opcode;
    u16 flags;
    u8 dst, a, b, c;
    u32 literal;
} FragmentOp;
typedef struct {
    FragmentOp ops[64];
    unsigned count, registers;
} FragmentProgram;

static bool lower_fragment(const Shader *shader, FragmentProgram *program) {
    if (shader->varying_control || shader->may_discard) return false;
    program->count = 0;
    program->registers = 4;
    for (unsigned pc = 1; pc < shader->count; ++pc) {
        if (!shader->executed[pc]) continue;
        u64 code = shader->words[pc], opcode = code & 0xfff8000000000000ULL;
        if (code == 0xe30000000007000fULL) return true;
        FragmentOp op = {.dst = code & 255, .a = (code >> 8) & 255, .b = (code >> 20) & 255,
                         .c = (code >> 39) & 255};
        if ((code & 0xfff000000000ff00ULL) == 0x010000000000f000ULL) {
            op.opcode = F_CONST;
            op.literal = (u32)(code >> 20);
        } else if ((code & 0xffffff800000ff00ULL) == 0x4c98078000000000ULL) {
            op.opcode = F_CONST;
            op.literal = shader->literal[pc];
        } else if ((code & 0xfff807fff000ff00ULL) == 0x5c98078000000000ULL) {
            op.opcode = F_MOV;
            op.a = op.b;
        } else if ((code & 0xffffffc00fffff00ULL) == 0xe003ff800ff7ff00ULL ||
                   (code & 0xffffffc0000fff00ULL) == 0xe043ff800007ff00ULL) {
            op.opcode = F_IPA;
            op.literal = (code >> 28) & 1023;
            if (code & (1ULL << 54)) op.flags |= F_REG_B;
        } else if ((code & 0xfffffffffff00000ULL) == 0x5080000000400000ULL) {
            op.opcode = F_RCP;
        } else if ((code & 0xfffc000000000000ULL) == 0xd830000000000000ULL) {
            op.opcode = F_TEXTURE;
            op.c = (code >> 28) & 255;
            op.literal = ((code >> 36) & 0x1fff) * 4;
        } else if (op.dst == 255 && (opcode == 0x4c40000000000000ULL ||
                                   (code & 0xfef8000000000000ULL) == 0x3840000000000000ULL)) {
            continue; /* Predicate selection was already resolved by preflight. */
        } else {
            u64 fma = code & 0xff80000000000000ULL;
            if (fma == 0x4980000000000000ULL || fma == 0x5180000000000000ULL ||
                fma == 0x5980000000000000ULL) {
                op.opcode = F_FMA;
                op.literal = shader->literal_valid[pc] ? shader->literal[pc] : 0;
                op.flags = fma == 0x5980000000000000ULL ? F_REG_B | F_REG_C : F_REG_C;
                if (fma == 0x5180000000000000ULL) {
                    op.b = op.c;
                    op.flags = F_REG_B;
                }
                if (code & (1ULL << 53)) op.flags |= F_FTZ;
                if (code & (1ULL << 48)) op.flags |= F_NEG_B;
                if (code & (1ULL << 49)) op.flags |= F_NEG_C;
            } else if (opcode == 0x4c68000000000000ULL || opcode == 0x5c68000000000000ULL ||
                       opcode == 0x4c58000000000000ULL || opcode == 0x5c58000000000000ULL ||
                       opcode == 0x5c60000000000000ULL ||
                       (opcode & 0xfef8000000000000ULL) == 0x3858000000000000ULL) {
                if (opcode == 0x4c68000000000000ULL || opcode == 0x5c68000000000000ULL)
                    op.opcode = F_MUL;
                else if (opcode == 0x5c60000000000000ULL)
                    op.opcode = shader->min_selected[pc] ? F_MIN : F_MAX;
                else op.opcode = F_ADD;
                if ((code >> 60) == 4) op.literal = shader->literal[pc];
                else if ((code >> 60) == 3)
                    op.literal = ((u32)(code >> 20) & 0x7ffff) << 12 | ((u32)(code >> 25) & 0x80000000);
                else op.flags |= F_REG_B;
                if (code & (1ULL << 44)) op.flags |= F_FTZ;
                if (op.opcode == F_MUL) {
                    if (code & (1ULL << 48)) op.flags |= F_NEG_B;
                    if (((code >> 39) & 3) == 3) op.flags |= F_RZ;
                } else {
                    if (code & (1ULL << 46)) op.flags |= F_ABS_A;
                    if (code & (1ULL << 49)) op.flags |= F_ABS_B;
                    if (code & (1ULL << 48)) op.flags |= F_NEG_A;
                    if (code & (1ULL << 45)) op.flags |= F_NEG_B;
                }
            } else return false;
            if (code & (1ULL << 50)) op.flags |= F_SAT;
        }
        if (op.dst == 255) continue;
        unsigned regs[] = {op.dst, op.a, op.b, op.c};
        if (op.opcode == F_TEXTURE) {
            regs[0] += 1;
            regs[3] += 1;
        }
        for (unsigned i = 0; i < 4; ++i)
            if (regs[i] < 255 && regs[i] >= program->registers) program->registers = regs[i]+1;
        if (program->count == sizeof(program->ops)/sizeof(program->ops[0])) return false;
        program->ops[program->count++] = op;
    }
    return false;
}

static bool shade_fragment(const FragmentProgram *program, const FragmentInput *input, u32 output[4],
                           TextureSet *textures, const u32 *reg, const MaxwellConstantBuffer *constants,
                           MaxwellMemory memory, void *context) {
    float r[256];
    memset(r,0,program->registers*sizeof(*r));
    r[255] = 0;
    for (unsigned i = 0; i < program->count; ++i) {
        const FragmentOp *op = &program->ops[i];
        float value;
        switch (op->opcode) {
        case F_CONST: value = as_float(op->literal); break;
        case F_MOV: value = r[op->a]; break;
        case F_RCP: value = 1.0f/r[op->a]; break;
        case F_IPA:
            if (op->literal == 0x7c) value = input->inv_w;
            else {
                unsigned attr = (op->literal - VARYING_BASE)/4;
                if (!(input->varying_mask & (1u << attr))) return false;
                value = input->varying_over_w[attr];
            }
            if (op->flags & F_REG_B) value *= r[op->b];
            break;
        case F_TEXTURE: {
            float rgba[4];
            if (!sample_texture(textures,op->literal,r[op->a],r[op->b],0,rgba,NULL,
                                reg,constants,memory,context)) return false;
            r[op->dst] = rgba[0];
            r[op->dst+1] = rgba[1];
            r[op->c] = rgba[2];
            r[op->c+1] = rgba[3];
            continue;
        }
        default: {
            unsigned flags = op->flags;
            float a = r[op->a];
            float b = flags & F_REG_B ? r[op->b] : as_float(op->literal);
            float c = op->opcode == F_FMA ? (flags & F_REG_C ? r[op->c] : as_float(op->literal)) : 0;
            if (flags & F_ABS_A) a = fabsf(a);
            if (flags & F_ABS_B) b = fabsf(b);
            if (flags & F_NEG_A) a = -a;
            if (flags & F_NEG_B) b = -b;
            if (flags & F_NEG_C) c = -c;
            if (flags & F_FTZ) {
                a = flush_subnormal(a);
                b = flush_subnormal(b);
                c = flush_subnormal(c);
            }
            switch (op->opcode) {
            case F_FMA: value = fmaf(a,b,c); break;
            case F_MUL: value = a*b; break;
            case F_ADD: value = a+b; break;
            case F_MIN: value = fminf(a,b); break;
            default: value = fmaxf(a,b); break;
            }
            if (flags & F_RZ) value = round_product_toward_zero(value,a,b);
            if (flags & F_FTZ) value = flush_subnormal(value);
            if (flags & F_SAT) value = fminf(1.0f,fmaxf(0.0f,value));
            break;
        }
        }
        r[op->dst] = value;
    }
    memcpy(output,r,4*sizeof(*output));
    return true;
}


static float edge(ScreenVertex a, ScreenVertex b, float x, float y) {
    return (b.x-a.x)*(y-a.y) - (b.y-a.y)*(x-a.x);
}

static bool inside_edge(ScreenVertex a, ScreenVertex b, float x, float y) {
    float d = edge(a,b,x,y);
    return d > 0 || (d == 0 && (b.y < a.y || (b.y == a.y && b.x > a.x)));
}

static FragmentInput interpolate(const ScreenVertex p[3], const float weight[3]) {
    FragmentInput input = {.varying_mask = p[0].varying_mask & p[1].varying_mask & p[2].varying_mask};
    float scales[3];
    for (unsigned v = 0; v < 3; ++v) {
        scales[v] = weight[v] * p[v].inv_w;
        input.inv_w += scales[v];
    }
    for (unsigned mask = input.varying_mask; mask; mask &= mask-1) {
        unsigned j = (unsigned)__builtin_ctz(mask);
        for (unsigned v = 0; v < 3; ++v)
            input.varying_over_w[j] += scales[v] * as_float(p[v].varying[j]);
    }
    return input;
}

static void trace_texture(u64 op, const u32 *reg, const MaxwellConstantBuffer *constants,
                          MaxwellMemory memory, void *context) {
    if ((op & 0xf600000000000000ULL) != 0xd000000000000000ULL) return;
    unsigned slot = reg[METHOD(0x2608)] & 31;
    u32 offset = ((op >> 36) & 0x1fff) * 4, handle;
    fprintf(stderr, "[GPU-TEXTURE] TEXS cbuf=%u offset=%#x\n",slot,offset);
    if (!read_constant_word(&constants[slot],offset,&handle,memory,context)) return;
    u32 tic = handle & 0xfffff, tsc = handle >> 20;
    const u32 *header = reg + METHOD(0x1574), *sampler = reg + METHOD(0x155c);
    fprintf(stderr,"[GPU-TEXTURE] handle=%08x header=%02x:%08x max=%x sampler=%02x:%08x max=%x\n",
            handle,header[0],header[1],header[2],sampler[0],sampler[1],sampler[2]);
    u32 words[8];
    u64 address = gpu_address(header[0],header[1]) + (u64)tic*32;
    if (tic <= header[2] && memory(context,address,(u8 *)words,sizeof(words),false))
        fprintf(stderr,"[GPU-TEXTURE] TIC %08x %08x %08x %08x %08x %08x %08x %08x\n",
                words[0],words[1],words[2],words[3],words[4],words[5],words[6],words[7]);
    address = gpu_address(sampler[0],sampler[1]) + (u64)tsc*32;
    if (tsc <= sampler[2] && memory(context,address,(u8 *)words,sizeof(words),false))
        fprintf(stderr,"[GPU-TEXTURE] TSC %08x %08x %08x %08x %08x %08x %08x %08x\n",
                words[0],words[1],words[2],words[3],words[4],words[5],words[6],words[7]);
}

typedef struct {
    unsigned source[2], dest[2];
    bool enabled;
} Blend;

static unsigned blend_coefficient(u32 value) {
    switch (value) {
    case 0x4000: case 1: return 0;
    case 0x4001: case 2: return 1;
    case 0x4302: case 5: return 2;
    case 0x4303: case 6: return 3;
    case 0x4304: case 7: return 4;
    case 0x4305: case 8: return 5;
    default: return 6;
    }
}

static bool load_blend(Blend *blend, const u32 *reg) {
    blend->enabled = (reg[METHOD(0x1360)] & 1) != 0;
    if (!blend->enabled) return true;
    bool per_target = (reg[METHOD(0x12e4)] & 1) != 0;
    const u32 *state = reg + METHOD(per_target ? 0x1e00 : 0x133c);
    for (unsigned alpha = 0; alpha < 2; ++alpha) {
        unsigned op = alpha && (state[0] & 1) ? 4 : 1;
        unsigned dst = op == 4 && !per_target ? 7 : op + 2;
        if (state[op] != 1 && state[op] != 0x8006) return false;
        blend->source[alpha] = blend_coefficient(state[op+1]);
        blend->dest[alpha] = blend_coefficient(state[dst]);
        if (blend->source[alpha] >= 6 || blend->dest[alpha] >= 6) return false;
    }
    return true;
}

static void output_color(const u32 output[4], const Blend *blend, const u8 dest[4], u8 color[4]) {
    float source_alpha = fminf(1.0f,fmaxf(0.0f,as_float(output[3])));
    float dest_alpha = dest[3] / 255.0f;
    const float factors[] = {0, 1, source_alpha, 1-source_alpha, dest_alpha, 1-dest_alpha};
    for (unsigned i = 0; i < 4; ++i) {
        float component = as_float(output[i]);
        if (blend->enabled) {
            component = fminf(1.0f,fmaxf(0.0f,component));
            component = component*factors[blend->source[i == 3]] +
                        (dest[i]/255.0f)*factors[blend->dest[i == 3]];
        }
        color[i] = !(component > 0) ? 0 : component >= 1 ? 255 : (u8)(component*255 + 0.5f);
    }
}

/* A uniform source only needs destination reads when a live factor uses
   destination alpha or the blend equation retains destination color. */
static bool classify_flat_blend(const u32 output[4], const Blend *blend, bool *discard) {
    *discard = false;
    if (!blend->enabled) return true;
    float alpha = fminf(1.0f, fmaxf(0.0f, as_float(output[3])));
    const float factors[] = {0, 1, alpha, 1-alpha};
    bool replace = true, preserve = true;
    for (unsigned i = 0; i < 2; ++i) {
        unsigned src = blend->source[i], dst = blend->dest[i];
        if (src >= 4 || dst >= 4) return false;
        replace &= factors[dst] == 0;
        preserve &= factors[src] == 0 && factors[dst] == 1;
    }
    *discard = preserve;
    return replace;
}

static bool fullscreen_quad(const ScreenVertex vertices[6], u32 width, u32 height) {
    unsigned corners[2] = {0};
    for (unsigned i = 0; i < 6; ++i) {
        float x = vertices[i].x, y = vertices[i].y;
        if ((x != 0 && x != width) || (y != 0 && y != height)) return false;
        unsigned corner = 1u << ((x != 0) + 2*(y != 0));
        if (corners[i/3] & corner) return false;
        corners[i/3] |= corner;
    }
    unsigned shared = corners[0] & corners[1];
    return shared == 6 || shared == 9;
}

static bool flat_pixels(u64 address, unsigned bytes, const u8 *row, const u8 (*lookup)[256],
                        MaxwellMemory memory, void *context) {
    if (!lookup) return memory(context,address,(u8 *)row,bytes,true);
    u8 pixels[4096*4];
    if (!memory(context,address,pixels,bytes,false)) return false;
    for (unsigned i = 0; i < bytes; i += 4) {
        pixels[i+0] = lookup[0][pixels[i+0]];
        pixels[i+1] = lookup[1][pixels[i+1]];
        pixels[i+2] = lookup[2][pixels[i+2]];
        pixels[i+3] = lookup[3][pixels[i+3]];
    }
    return memory(context,address,pixels,bytes,true);
}

static bool write_flat_span(u32 left, u32 right, u32 y, u32 pitch, bool tiled,
                            u32 block_height, const u8 *row, const u8 (*lookup)[256],
                            u64 target, MaxwellMemory memory, void *context) {
    for (u32 x = left; x < right;) {
        u32 pixels = right - x;
        u64 offset;
        if (tiled) {
            offset = surface_block_linear_offset(x*4,y,pitch,block_height);
            u32 within_sector = 4 - (x & 3);
            if (pixels > within_sector) pixels = within_sector;
        } else {
            offset = (u64)y*pitch + x*4;
        }
        if (!flat_pixels(target+offset,pixels*4,row,lookup,memory,context)) return false;
        x += pixels;
    }
    return true;
}

typedef struct { u32 left, right; } RasterSpan;

static RasterSpan triangle_span(const ScreenVertex p[3], u32 left, u32 right, float y) {
    while (left < right &&
           !(inside_edge(p[0],p[1],left+0.5f,y) && inside_edge(p[1],p[2],left+0.5f,y) &&
             inside_edge(p[2],p[0],left+0.5f,y))) ++left;
    while (left < right &&
           !(inside_edge(p[0],p[1],right-0.5f,y) && inside_edge(p[1],p[2],right-0.5f,y) &&
             inside_edge(p[2],p[0],right-0.5f,y))) --right;
    return (RasterSpan){left,right};
}

#ifdef __APPLE__
enum { RASTER_JOBS = 8 };

typedef struct {
    const ScreenVertex *vertices;
    const Shader *fragment;
    const FragmentProgram *lowered;
    const TextureSet *textures;
    const Blend *blend;
    const u32 *reg;
    const MaxwellConstantBuffer *constants;
    MaxwellMemory memory;
    void *context;
    u64 target;
    u32 x0, x1, y0, rows, pitch, block_height;
    bool tiled;
    float area;
    u8 *pixels;
    RasterSpan *spans;
    bool failed[RASTER_JOBS];
    u64 faults[RASTER_JOBS];
} RasterWork;

static bool transfer_span(const RasterWork *work, u32 y, RasterSpan span, u8 *data, bool write) {
    for (u32 x = span.left; x < span.right;) {
        u64 offset = (u64)y*work->pitch + x*4;
        u32 count = span.right - x;
        if (work->tiled) {
            offset = surface_block_linear_offset(x*4,y,work->pitch,work->block_height);
            u32 within_sector = 4 - (x & 3);
            if (count > within_sector) count = within_sector;
        }
        if (!work->memory(work->context,work->target+offset,data,count*4,write)) return false;
        data += count*4;
        x += count;
    }
    return true;
}

static u8 *span_pixels(const RasterWork *work, u32 row) {
    return work->pixels + (size_t)row*(work->x1-work->x0)*4;
}

static FragmentInput pixel_input(const ScreenVertex p[3], float x, float y, float area) {
    const float weights[3] = {edge(p[1],p[2],x,y)/area, edge(p[2],p[0],x,y)/area, edge(p[0],p[1],x,y)/area};
    return interpolate(p,weights);
}


static void shade_rows(void *context, size_t job) {
    RasterWork *work = context;
    Shader fragment = *work->fragment;
    TextureSet textures = *work->textures;
    const ScreenVertex *p = work->vertices;
    /* Interleave short bands so a worker at the wide end of the triangle
       does not get twice the work of a worker at the narrow end. */
    enum { BAND_ROWS = 4 };
    for (u32 row = (u32)job*BAND_ROWS; row < work->rows;) {
        u32 next = row+1;
        if (next % BAND_ROWS == 0) next += (RASTER_JOBS-1)*BAND_ROWS;
        u32 y = work->y0 + row;
        float py = y + 0.5f;
        RasterSpan span = triangle_span(p,work->x0,work->x1,py);
        work->spans[row] = span;
        u8 *pixels = span_pixels(work,row);
        row = next;
        if (span.left == span.right) continue;
        if ((work->blend->enabled || fragment.may_discard) && !transfer_span(work,y,span,pixels,false)) {
            work->failed[job] = true;
            return;
        }
        const u8 black[4] = {0};
        for (u32 x = span.left; x < span.right; ++x, pixels += 4) {
            float px = x + 0.5f;
            FragmentInput input = pixel_input(p,px,py,work->area);
            u32 output[4];
            bool discarded = false;
            bool shaded = work->lowered ?
                shade_fragment(work->lowered,&input,output,&textures,work->reg,work->constants,
                               work->memory,work->context) :
                execute_shader(&fragment,NULL,0,0,output,&work->faults[job],work->constants,work->memory,
                               work->context,NULL,&input,work->reg,&textures,NULL,&discarded,NULL);
            if (!shaded) {
                work->failed[job] = true;
                return;
            }
            if (!discarded) output_color(output,work->blend,work->blend->enabled ? pixels : black,pixels);
        }
    }
}

/* Shade disjoint rows into host memory before publishing a triangle. GPU
   memory is read-only across workers, so blending and texture reads remain
   ordered with respect to earlier triangles in the command stream. */
static bool raster_parallel(RasterWork *work, u64 *shader_fault) {
    dispatch_apply_f(RASTER_JOBS,dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0),work,shade_rows);
    for (unsigned i = 0; i < RASTER_JOBS; ++i) {
        if (work->failed[i]) {
            *shader_fault = work->faults[i];
            return false;
        }
    }
    for (u32 row = 0; row < work->rows; ++row)
        if (!transfer_span(work,work->y0+row,work->spans[row],span_pixels(work,row),true)) return false;
    return true;
}
#endif

static bool rasterize(ScreenVertex p[3], u32 width, u32 height, u32 pitch,
                      bool tiled, u32 block_height, const u32 flat_output[4], u64 target,
                      const u32 *reg, MaxwellMemory memory, void *context, Shader *fragment,
                      const MaxwellConstantBuffer *constants, u64 *shader_fault, const Blend *blend,
                      TextureSet *textures, const u8 *flat_row, const u8 (*flat_lookup)[256], bool parallel,
                      const FragmentProgram *lowered) {
    float area = edge(p[0],p[1],p[2].x,p[2].y);
    if (area == 0) return true;
    if (area < 0) {
        ScreenVertex swap = p[1];
        p[1] = p[2];
        p[2] = swap;
        area = -area;
    }
    u32 x0 = (u32)fmaxf(0,fminf((float)width,floorf(fminf(p[0].x,fminf(p[1].x,p[2].x)))));
    u32 y0 = (u32)fmaxf(0,fminf((float)height,floorf(fminf(p[0].y,fminf(p[1].y,p[2].y)))));
    u32 x1 = (u32)fmaxf(0,fminf((float)width,ceilf(fmaxf(p[0].x,fmaxf(p[1].x,p[2].x)))));
    u32 y1 = (u32)fmaxf(0,fminf((float)height,ceilf(fmaxf(p[0].y,fmaxf(p[1].y,p[2].y)))));
    if (reg[METHOD(0x0e00)] & 1) {
        u32 horizontal = reg[METHOD(0x0e04)], vertical = reg[METHOD(0x0e08)];
        if (x0 < (horizontal & 0xffff)) x0 = horizontal & 0xffff;
        if (y0 < (vertical & 0xffff)) y0 = vertical & 0xffff;
        if (x1 > horizontal >> 16) x1 = horizontal >> 16;
        if (y1 > vertical >> 16) y1 = vertical >> 16;
    }
    if (flat_row || flat_lookup) {
        for (u32 y = y0; y < y1; ++y) {
            RasterSpan span = triangle_span(p,x0,x1,y+0.5f);
            if (!write_flat_span(span.left,span.right,y,pitch,tiled,block_height,flat_row,flat_lookup,target,memory,context))
                return false;
        }
        return true;
    }
#ifdef __APPLE__
    if (parallel && fragment && x0 < x1 && y0 < y1 &&
        (u64)(x1-x0)*(y1-y0) >= 12000 && (u64)(x1-x0)*(y1-y0) <= 4000000) {
        RasterSpan spans[4096];
        u8 *pixels = malloc((size_t)(x1-x0)*(y1-y0)*4);
        if (pixels) {
            RasterWork work = {
                .vertices = p, .fragment = fragment, .lowered = lowered, .textures = textures, .blend = blend,
                .reg = reg, .constants = constants, .memory = memory, .context = context,
                .target = target, .x0 = x0, .x1 = x1, .y0 = y0, .rows = y1-y0,
                .pitch = pitch, .block_height = block_height, .tiled = tiled, .area = area,
                .pixels = pixels, .spans = spans,
            };
            bool result = raster_parallel(&work,shader_fault);
            free(pixels);
            return result;
        }
    }
#else
    (void)parallel;
#endif
    for (u32 y = y0; y < y1; ++y)
        for (u32 x = x0; x < x1; ++x)
            if (inside_edge(p[0],p[1],x+0.5f,y+0.5f) &&
                inside_edge(p[1],p[2],x+0.5f,y+0.5f) &&
                inside_edge(p[2],p[0],x+0.5f,y+0.5f)) {
                u32 output[4];
                if (fragment) {
                    float px = x + 0.5f, py = y + 0.5f;
                    const float weights[3] = {edge(p[1],p[2],px,py)/area, edge(p[2],p[0],px,py)/area,
                                              edge(p[0],p[1],px,py)/area};
                    FragmentInput input = interpolate(p,weights);
                    bool discarded = false;
                    bool shaded = lowered ? shade_fragment(lowered,&input,output,textures,reg,constants,memory,context)
                                          : execute_shader(fragment,NULL,0,0,output,shader_fault,constants,memory,context,
                                                           NULL,&input,reg,textures,NULL,&discarded,NULL);
                    if (!shaded) return false;
                    if (discarded) continue;
                } else {
                    memcpy(output,flat_output,sizeof(output));
                }
                u64 offset = tiled ? surface_block_linear_offset(x*4,y,pitch,block_height)
                                   : (u64)y*pitch + x*4;
                u8 dest[4] = {0}, pixel[4];
                if (blend->enabled && !memory(context,target+offset,dest,4,false)) return false;
                output_color(output,blend,dest,pixel);
                if (!memory(context,target+offset,pixel,4,true)) return false;
            }
    return true;
}

const char *maxwell_draw_triangles(const u32 *reg, u32 count, bool indexed, u32 instance,
                                   const MaxwellConstantBuffer constants[5][32],
                                   MaxwellMemory memory, void *context, u64 *shader_fault, bool parallel) {
    *shader_fault = 0;
    if (!count) return NULL;
    u32 first = reg[METHOD(indexed ? 0x17dc : 0x0d74)];
    if (!memory || (reg[METHOD(0x1618)] & ~0x0c000000u) != 4 || count % 3 || count > 3072 ||
        first > UINT32_MAX-count || reg[METHOD(0x12cc)] ||
        reg[METHOD(0x12ec)] || reg[METHOD(0x1380)] ||
        reg[METHOD(0x1918)] || reg[METHOD(0x1308)] > 1)
        return "unsupported triangle draw state";
    u64 index_address = 0;
    unsigned index_bytes = 0;
    if (indexed) {
        u32 index_type = reg[METHOD(0x17d8)];
        if (index_type > 2 || (reg[METHOD(0x1644)] & 1))
            return "unsupported index format or primitive restart";
        index_bytes = 1u << index_type;
        index_address = gpu_address(reg[METHOD(0x17c8)], reg[METHOD(0x17cc)]);
        u64 index_limit = gpu_address(reg[METHOD(0x17d0)], reg[METHOD(0x17d4)]);
        index_address += (u64)first * index_bytes;
        if (index_address > index_limit || (u64)count * index_bytes > index_limit - index_address + 1)
            return "index range exceeds the index buffer";
    }

    const u32 *rt = reg + METHOD(0x0800);
    u32 width = rt[2], height = rt[3], tile = rt[5];
    bool tiled = !(tile & 0x1000);
    u32 block_height = (tile >> 4) & 15;
    if (rt[4] != 0xd5 || (tile & ~0x10f0u) || rt[6] != 1 || block_height > 5)
        return "unsupported triangle color target";
    u32 pitch = tiled ? (width*4 + 63) & ~63u : width;
    if (!tiled) width /= 4;
    if (!width || width > 4096 || !height || height > 4096 || (pitch & 3))
        return "invalid triangle color target";

    const u32 *vp = reg+METHOD(0x0a00);
    float sx = as_float(vp[0]), sy = as_float(vp[1]);
    float tx = as_float(vp[3]), ty = as_float(vp[4]);
    if (!isfinite(sx) || !isfinite(sy) || !isfinite(tx) || !isfinite(ty) || sx == 0 || sy == 0 ||
        fabsf(sx)+fabsf(tx) > 16384 || fabsf(sy)+fabsf(ty) > 16384)
        return "unsupported triangle viewport";

    unsigned attr = reg[METHOD(0x1160)];
    unsigned attribute_format = (attr >> 21) & 63;
    unsigned attribute_bytes = attribute_format == 1 ? 16 : attribute_format == 2 ? 12 :
                               attribute_format == 4 ? 8 : attribute_format == 0x12 ? 4 : 0;
    if ((attr & 64) || !attribute_bytes || ((attr >> 27) & 7) != 7)
        return "unsupported vertex stream attribute format";
    const u32 *stream = reg+METHOD(0x1c00)+(attr & 15)*4;
    u32 stride = stream[0] & 4095, offset = (attr >> 7) & 16383;
    if ((attr & 16) || !(stream[0] & 4096) || stride < attribute_bytes || offset > stride-attribute_bytes)
        return "invalid vertex stream";

    u64 code = gpu_address(reg[METHOD(0x1608)],reg[METHOD(0x160c)]);
    const u32 *vs = reg+METHOD(0x2040), *ps = reg+METHOD(0x2140);
    /* Vertex B runs even when the pipeline enable field is clear.
       Enabled Vertex A would require linking the two vertex programs. */
    if ((reg[METHOD(0x2000)] & 1) || (ps[0] & 0xf1) != 0x51)
        return "unsupported shader pipeline";
    /* Constant-buffer bind methods are indexed by shader stage. Vertex A
       and B share stage zero, and the pixel program uses stage four. */
    unsigned vertex_group = 0, fragment_group = 4;
    Shader vertex, fragment;
    if (!load_shader(&vertex,memory,context,code+vs[1])) return "unreadable or long vertex shader";
    if (!load_shader(&fragment,memory,context,code+ps[1])) return "unreadable or long fragment shader";
    if (getenv("SWITCHOS_TRACE_SHADERS")) {
        const Shader *programs[] = {&vertex, &fragment};
        for (unsigned stage = 0; stage < 2; ++stage)
            for (unsigned i = 0; i < programs[stage]->count; ++i) {
                if (!(i & 3)) continue;
                fprintf(stderr, "[GPU-SHADER] %s %u %016llx\n", stage ? "fragment" : "vertex", i,
                        (unsigned long long)programs[stage]->words[i]);
            }
    }
    u64 vertex_base = gpu_address(stream[1],stream[2]);
    u64 target = gpu_address(rt[0],rt[1]);
    /* Prepare all positions before writing any pixels. A shader fault must
       leave the current draw's color target untouched. */
    ScreenVertex vertices[3072], clipped[CLIPPED_VERTICES];
    ClipVertex clip_vertices[3072];
    bool needs_clip[3072/3] = {0}, invalid[3072/3] = {0}, any_clipped = false;
    Viewport viewport = {sx,sy,tx,ty};
    for (u32 i = 0; i < count; ++i) {
        u32 input[4] = {0, 0, 0, 0x3f800000}, position[4];
        u32 vertex_index = first + i;
        if (indexed) {
            u8 bytes[4] = {0};
            if (!memory(context, index_address + (u64)i * index_bytes, bytes, index_bytes, false))
                return "unmapped index input";
            u32 index = (u32)bytes[0] | (u32)bytes[1] << 8 | (u32)bytes[2] << 16 | (u32)bytes[3] << 24;
            s64 adjusted = (s64)index + (s32)reg[METHOD(0x1434)];
            if (adjusted < 0 || adjusted > UINT32_MAX)
                return "invalid base vertex";
            vertex_index = (u32)adjusted;
        }
        if (!memory(context,vertex_base+(u64)vertex_index*stride+offset,(u8 *)input,attribute_bytes,false))
            return "unmapped vertex input";
        vertices[i] = (ScreenVertex){0};
        if (!execute_shader(&vertex,input,vertex_index,instance,position,shader_fault,constants[vertex_group],memory,context,&vertices[i],NULL,reg,NULL,NULL,NULL,NULL))
            return "unsupported vertex shader instruction or unbound constant buffer";
        float x = as_float(position[0]), y = as_float(position[1]);
        float z = as_float(position[2]), w = as_float(position[3]);
        if (getenv("SWITCHOS_TRACE_VERTEX")) {
            static unsigned traced;
            if (traced < 24) {
                if (traced == 0) {
                    const MaxwellConstantBuffer *cb = &constants[vertex_group][3];
                    fprintf(stderr,"[GPU-VERTEX] c3 address=%llx size=%x\n",
                            (unsigned long long)cb->address,cb->size);
                    for (unsigned j = 0; j < 32; ++j) {
                        u32 word;
                        if (read_constant_word(cb,j*4,&word,memory,context))
                            fprintf(stderr,"[GPU-VERTEX] c3[%02x] %08x %g\n",j*4,word,as_float(word));
                    }
                }
                fprintf(stderr,"[GPU-VERTEX] draw=%x index=%u stream=%llx offset=%u stride=%u in=%g,%g,%g,%g clip=%g,%g,%g,%g\n",
                        vs[1],vertex_index,(unsigned long long)vertex_base,offset,stride,
                        as_float(input[0]),as_float(input[1]),as_float(input[2]),as_float(input[3]),x,y,z,w);
                ++traced;
            }
        }
        if (!isfinite(x) || !isfinite(y) || !isfinite(z) || !isfinite(w)) {
            invalid[i/3] = any_clipped = true;
            continue;
        }
        clip_vertices[i] = (ClipVertex){{x,y,z,w},vertices[i]};
        if (w < 0x1p-126f || fabsf(x) > w || fabsf(y) > w || fabsf(z) > w) {
            needs_clip[i/3] = any_clipped = true;
        } else {
            vertices[i] = to_screen(&clip_vertices[i],viewport);
        }
    }
    /* Geometry-shader stage: run the GS once per input triangle (ISBERD/ALD read
       the input vertices, AST/OUT emit a triangle strip), then replace the vertex
       set with the amplified triangle list for the normal clip+raster path. */
    if (reg[METHOD(0x2100)] & 1) {
        Shader gs;
        if (!load_shader(&gs,memory,context,code+reg[METHOD(0x2104)]))
            return "unreadable or long geometry shader";
        const unsigned in_per = 3; /* triangle input primitive */
        if (count % in_per) return NULL;
        enum { GS_MAX_OUT = 128 };
        ClipVertex *emit = malloc((size_t)3072*sizeof(ClipVertex));
        if (!emit) return NULL;
        unsigned emit_n = 0;
        for (unsigned p = 0; p*in_per < count && emit_n+3 <= 3072; ++p) {
            if (invalid[p]) continue;
            float ip[3][4]; u32 iv[3][VARYING_COMPONENTS]; unsigned im[3];
            for (unsigned v = 0; v < in_per; ++v) {
                const ClipVertex *cv = &clip_vertices[p*in_per+v];
                for (unsigned c = 0; c < 4; ++c) ip[v][c] = cv->coord[c];
                for (unsigned c = 0; c < VARYING_COMPONENTS; ++c) iv[v][c] = cv->vertex.varying[c];
                im[v] = cv->vertex.varying_mask;
            }
            GeoVertex ov[GS_MAX_OUT];
            GeometryExec geo = {.in_pos = ip, .in_var = iv, .in_mask = im, .input_count = in_per,
                                .out = ov, .out_max = GS_MAX_OUT};
            u32 dummy[4]; TextureSet gstex = {0}; u64 gfault = 0;
            if (!execute_shader(&gs,NULL,0,0,dummy,&gfault,constants[3],memory,context,NULL,NULL,reg,&gstex,NULL,NULL,&geo)) {
                *shader_fault = gfault; free(emit);
                return "unsupported geometry shader instruction";
            }
            unsigned strip_start = 0;
            for (unsigned k = 0; k < geo.out_count; ++k) {
                if (geo.out[k].cut_before) strip_start = k;
                unsigned within = k - strip_start;
                if (within < 2 || emit_n+3 > 3072) continue;
                unsigned tri[3] = {k-2,k-1,k};
                if (within & 1) { unsigned t = tri[0]; tri[0] = tri[1]; tri[1] = t; }
                for (unsigned t = 0; t < 3; ++t) {
                    ClipVertex cvtx = {0};
                    for (unsigned c = 0; c < 4; ++c) cvtx.coord[c] = geo.out[tri[t]].pos[c];
                    cvtx.vertex.varying_mask = geo.out[tri[t]].mask;
                    for (unsigned c = 0; c < VARYING_COMPONENTS; ++c) cvtx.vertex.varying[c] = geo.out[tri[t]].var[c];
                    emit[emit_n++] = cvtx;
                }
            }
        }
        /* Rewrite the working vertex set to the GS output (all re-clipped). */
        count = emit_n - emit_n % 3;
        for (unsigned i = 0; i < count; ++i) {
            clip_vertices[i] = emit[i];
            vertices[i] = emit[i].vertex;
        }
        free(emit);
        memset(needs_clip,0,sizeof(needs_clip));
        memset(invalid,0,sizeof(invalid));
        for (unsigned t = 0; t < count/3; ++t) needs_clip[t] = true;
        any_clipped = true;
        if (!count) return NULL;
    }
    const ScreenVertex *first_triangle = vertices;
    if (needs_clip[0] || invalid[0]) {
        first_triangle = NULL;
        for (u32 i = 0; i < count; i += 3) {
            if (invalid[i/3]) continue;
            if (!needs_clip[i/3]) {
                first_triangle = vertices+i;
                break;
            }
            if (clip_triangle(clip_vertices+i,viewport,clipped) >= 3) {
                first_triangle = clipped;
                break;
            }
        }
        if (!first_triangle) return NULL;
    }
    const float first_weights[3] = {1,0,0};
    FragmentInput input = interpolate(first_triangle,first_weights);
    u32 output[4];
    TextureSet textures = {0};
    bool uniform_output, discarded = false;
    if (!execute_shader(&fragment,NULL,0,0,output,shader_fault,constants[fragment_group],memory,context,NULL,&input,reg,&textures,&uniform_output,&discarded,NULL)) {
        if (getenv("SWITCHOS_TRACE_SHADERS")) {
            trace_texture(*shader_fault,reg,constants[fragment_group],memory,context);
            fprintf(stderr,"[GPU] blend registers %x %x %x %x %x %x %x %x\n",
                    reg[METHOD(0x133c)],reg[METHOD(0x1340)],reg[METHOD(0x1344)],reg[METHOD(0x1348)],
                    reg[METHOD(0x134c)],reg[METHOD(0x1350)],reg[METHOD(0x1358)],reg[METHOD(0x135c)]);
        }
        return "unsupported fragment shader instruction or unbound constant buffer";
    }
    /* DEBUG: SWITCHOS_NO_GPU_OPT forces the full per-pixel reference path
       (no uniform-color/fullscreen-quad shortcuts, no lowered fragment program,
       no multithreading) to isolate rendering-correctness bugs from the fast paths. */
    bool no_gpu_opt = getenv("SWITCHOS_NO_GPU_OPT") != NULL;
    if (no_gpu_opt) { uniform_output = false; parallel = false; }
    if (uniform_output && discarded) return NULL;
    Blend blend = {0};
    if (!load_blend(&blend,reg)) return "unsupported blend operation or coefficient";
    if (getenv("SWITCHOS_TRACE_SHADER_OUTPUT")) {
        fprintf(stderr,"[GPU-DRAW] target=%llx %ux%u count=%u program=%x/%x xy=%g,%g %g,%g %g,%g rgba=%g,%g,%g,%g blend=%u,%u,%u,%u\n",
                (unsigned long long)target,width,height,count,vs[1],ps[1],vertices[0].x,vertices[0].y,
                vertices[1].x,vertices[1].y,vertices[2].x,vertices[2].y,
                as_float(output[0]),as_float(output[1]),as_float(output[2]),as_float(output[3]),
                blend.source[0],blend.dest[0],blend.source[1],blend.dest[1]);
    }
    u8 flat_row[4096*4];
    const u8 *overwrite = NULL;
    u8 blend_lookup[4][256];
    const u8 (*lookup)[256] = NULL;
    if (uniform_output) {
        bool discard;
        if (classify_flat_blend(output,&blend,&discard)) {
            u8 color[4], dest[4] = {0};
            output_color(output,&blend,dest,color);
            for (u32 x = 0; x < width; ++x) memcpy(flat_row+x*4,color,4);
            overwrite = flat_row;
        } else if (discard) {
            return NULL;
        } else if (blend.source[0] < 4 && blend.source[1] < 4 &&
                   blend.dest[0] < 4 && blend.dest[1] < 4) {
            for (unsigned byte = 0; byte < 256; ++byte) {
                u8 dest[4] = {byte,byte,byte,byte}, result[4];
                output_color(output,&blend,dest,result);
                for (unsigned channel = 0; channel < 4; ++channel)
                    blend_lookup[channel][byte] = result[channel];
            }
            lookup = blend_lookup;
        }
        if (overwrite || lookup) {
            u32 horizontal = reg[METHOD(0x0e04)], vertical = reg[METHOD(0x0e08)];
            bool unclipped = !(reg[METHOD(0x0e00)] & 1) ||
                (!(horizontal & 0xffff) && !(vertical & 0xffff) &&
                 (horizontal >> 16) >= width && (vertical >> 16) >= height);
            if (count == 6 && unclipped && !any_clipped && fullscreen_quad(vertices,width,height) && width*4 == pitch) {
                u32 full_rows = tiled ? height & ~((8u << block_height)-1) : height;
                u64 bytes = (u64)full_rows*pitch;
                for (u64 offset = 0; offset < bytes;) {
                    size_t chunk = bytes-offset < width*4 ? (size_t)(bytes-offset) : width*4;
                    if (!flat_pixels(target+offset,(unsigned)chunk,overwrite,lookup,memory,context))
                        return "unmapped flat color target";
                    offset += chunk;
                }
                for (u32 y = full_rows; y < height; ++y)
                    if (!write_flat_span(0,width,y,pitch,tiled,block_height,overwrite,lookup,target,memory,context))
                        return "unmapped flat color target";
                return NULL;
            }
        }
    }
    FragmentProgram program;
    const FragmentProgram *lowered = !no_gpu_opt && parallel && !uniform_output && lower_fragment(&fragment,&program) ? &program : NULL;
    for (u32 i = 0; i < count; i += 3) {
        if (invalid[i/3]) continue;
        ScreenVertex *polygon = vertices+i;
        unsigned corners = 3;
        if (needs_clip[i/3]) {
            corners = clip_triangle(clip_vertices+i,viewport,clipped);
            polygon = clipped;
        }
        for (unsigned j = 1; j+1 < corners; ++j) {
            ScreenVertex triangle[3] = {polygon[0],polygon[j],polygon[j+1]};
            if (!rasterize(triangle,width,height,pitch,tiled,block_height,output,target,reg,memory,context,
                           uniform_output ? NULL : &fragment,constants[fragment_group],shader_fault,&blend,&textures,
                           overwrite,lookup,parallel,lowered))
                return *shader_fault ? "fragment shader execution failed" : "unmapped triangle color target";
        }
    }
    return NULL;
}
