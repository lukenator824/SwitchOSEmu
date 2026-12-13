#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "metal_gpu.h"
#include "surface.h"
#include "maxwell.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

/* A guest color target (RGBA8, format 0xd5) mirrored in a Metal texture. */
@interface SOTarget : NSObject {
@public
    MetalTarget desc;
    u64 bytes;          /* guest byte range covered by the surface */
    u8 *shadow;         /* guest bytes as of the last upload/download */
    u8 *linear;         /* packed rows, width*height*4 */
    u64 hash;
    bool dirty;         /* texture is newer than guest memory */
    u64 last_use;
}
@property (strong) id<MTLTexture> texture;
@end
@implementation SOTarget
- (void)dealloc { free(shadow); free(linear); }
@end

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLCommandBuffer> pending;
static NSMutableArray<SOTarget *> *targets;
static NSMutableDictionary<NSNumber *, id<MTLTexture>> *textures;
static NSMutableArray<NSNumber *> *texture_order;
static NSMutableDictionary<NSNumber *, id<MTLLibrary>> *libraries;
static NSMutableDictionary<NSNumber *, id<MTLRenderPipelineState>> *pipelines;
static NSMutableDictionary<NSNumber *, id<MTLSamplerState>> *samplers;
static id<MTLLibrary> flat_library;
static NSMutableSet<NSNumber *> *failed_shaders;
static bool enabled, float_filtering;
static atomic_int dirty_targets;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static MaxwellMemory raw_memory;
static void *raw_context;
static u64 use_clock, gpu_draws, cpu_draws;

static NSString *const flat_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct O { float4 pos [[position]]; };\n"
     "vertex O flat_vs(uint id [[vertex_id]], const device float *vb [[buffer(0)]],\n"
     "                 constant float2 &size [[buffer(1)]]) {\n"
     "    const device float *v = vb + id * 35;\n"
     "    O o; o.pos = float4(v[0] / size.x * 2.0f - 1.0f, 1.0f - v[1] / size.y * 2.0f, 0.0f, 1.0f);\n"
     "    return o;\n"
     "}\n"
     "fragment float4 flat_fs(constant float4 &color [[buffer(0)]]) { return color; }\n";

bool metal_gpu_init(void) {
    if (getenv("SWITCHOS_NO_METAL")) return false;
    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice();
        if (!device || !device.hasUnifiedMemory) {
            fprintf(stderr, "[METAL] No unified-memory Metal device; using the CPU rasterizer\n");
            device = nil;
            return false;
        }
        queue = [device newCommandQueue];
        targets = [NSMutableArray array];
        textures = [NSMutableDictionary dictionary];
        texture_order = [NSMutableArray array];
        libraries = [NSMutableDictionary dictionary];
        pipelines = [NSMutableDictionary dictionary];
        samplers = [NSMutableDictionary dictionary];
        failed_shaders = [NSMutableSet set];
        if ([device respondsToSelector:@selector(supports32BitFloatFiltering)])
            float_filtering = device.supports32BitFloatFiltering;
        MTLCompileOptions *options = [MTLCompileOptions new];
        NSError *error = nil;
        flat_library = [device newLibraryWithSource:flat_source options:options error:&error];
        if (!flat_library) {
            fprintf(stderr, "[METAL] Built-in shader failed: %s\n", error.localizedDescription.UTF8String);
            return false;
        }
        enabled = true;
        printf("[METAL] GPU backend on %s\n", device.name.UTF8String);
    }
    return true;
}

bool metal_gpu_enabled(void) { return enabled; }

void metal_gpu_bind_memory(MaxwellMemory memory, void *context) {
    raw_memory = memory;
    raw_context = context;
}

void metal_gpu_stats(u64 *gpu, u64 *cpu) { *gpu = gpu_draws; *cpu = cpu_draws; }
void metal_gpu_count_cpu_draw(void) { ++cpu_draws; }

static u64 target_bytes(const MetalTarget *t) {
    if (!t->tiled) return (u64)t->pitch * t->height;
    u32 rows = 8u << t->block_height;
    return (u64)t->pitch * (((u64)t->height + rows - 1) & ~(u64)(rows - 1));
}

/* Draws to the same target share one open render pass until something needs
   the results (a different target, a CPU read, an upload into a target). */
static id<MTLCommandBuffer> open_commands;
static id<MTLRenderCommandEncoder> open_encoder;
static SOTarget *open_target;

static void close_open(void) {
    if (!open_encoder) return;
    [open_encoder endEncoding];
    [open_commands commit];
    pending = open_commands;
    open_encoder = nil;
    open_commands = nil;
    open_target = nil;
}

static id<MTLRenderCommandEncoder> encoder_for(SOTarget *t) {
    if (open_target == t && open_encoder) return open_encoder;
    close_open();
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = t.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    open_commands = [queue commandBuffer];
    open_encoder = [open_commands renderCommandEncoderWithDescriptor:pass];
    open_target = t;
    [open_encoder setViewport:(MTLViewport){0, 0, t->desc.width, t->desc.height, 0, 1}];
    return open_encoder;
}

static void wait_pending(void) {
    close_open();
    if (!pending) return;
    [pending waitUntilCompleted];
    if (pending.status == MTLCommandBufferStatusError)
        fprintf(stderr, "[METAL] Command buffer failed: %s\n", pending.error.localizedDescription.UTF8String);
    pending = nil;
}

/* GPU -> guest memory. Caller holds the lock. */
static bool download(SOTarget *t) {
    if (!t->dirty) return true;
    if (!raw_memory) return false;
    wait_pending();
    MetalTarget *d = &t->desc;
    [t.texture getBytes:t->linear bytesPerRow:d->width * 4
             fromRegion:MTLRegionMake2D(0, 0, d->width, d->height) mipmapLevel:0];
    if (!surface_encode_rgba8(t->linear, d->width, d->height, d->pitch, d->tiled, d->block_height,
                              t->shadow, t->bytes) ||
        !raw_memory(raw_context, d->address, t->shadow, t->bytes, true)) {
        fprintf(stderr, "[METAL] Write-back of target %llx failed\n", (unsigned long long)d->address);
        return false;
    }
    t->hash = metal_hash(t->shadow, t->bytes, 0);
    maxwell_draw_note_write(d->address, t->bytes);
    t->dirty = false;
    atomic_fetch_sub(&dirty_targets, 1);
    return true;
}

static void mark_dirty(SOTarget *t) {
    if (!t->dirty) {
        t->dirty = true;
        atomic_fetch_add(&dirty_targets, 1);
    }
}

static bool overlaps(const SOTarget *t, u64 address, u64 size) {
    return address < t->desc.address + t->bytes && t->desc.address < address + size;
}

bool metal_gpu_sync(u64 address, u64 size) {
    if (!enabled || atomic_load(&dirty_targets) == 0) return true;
    bool ok = true;
    pthread_mutex_lock(&lock);
    for (SOTarget *t in targets)
        if (t->dirty && overlaps(t, address, size)) ok &= download(t);
    pthread_mutex_unlock(&lock);
    return ok;
}

/* End of a submission: start the GPU on everything recorded, without waiting.
   Results reach guest memory when something reads them (metal_gpu_sync) or
   when a frame is presented (metal_gpu_flush). */
void metal_gpu_submit(void) {
    if (!enabled) return;
    pthread_mutex_lock(&lock);
    @autoreleasepool { close_open(); }
    pthread_mutex_unlock(&lock);
}

bool metal_gpu_flush(void) {
    if (!enabled) return true;
    bool ok = true;
    pthread_mutex_lock(&lock);
    for (SOTarget *t in targets) ok &= download(t);
    pthread_mutex_unlock(&lock);
    return ok;
}

static bool same_target(const MetalTarget *a, const MetalTarget *b) {
    return a->address == b->address && a->width == b->width && a->height == b->height &&
           a->pitch == b->pitch && a->tiled == b->tiled && a->block_height == b->block_height;
}

/* Guest memory -> texture when the guest bytes changed since the last sync. */
static bool refresh(SOTarget *t) {
    if (t->dirty) return true;
    u8 *current = malloc(t->bytes);
    if (!current) return false;
    if (!raw_memory(raw_context, t->desc.address, current, t->bytes, false)) { free(current); return false; }
    u64 hash = metal_hash(current, t->bytes, 0);
    if (hash == t->hash && t.texture) { free(current); return true; }
    free(t->shadow);
    t->shadow = current;
    t->hash = hash;
    MetalTarget *d = &t->desc;
    if (!surface_decode_rgba8(t->shadow, t->bytes, d->width, d->height, d->pitch, d->tiled,
                              d->block_height, t->linear, (size_t)d->width * d->height * 4))
        return false;
    wait_pending();
    [t.texture replaceRegion:MTLRegionMake2D(0, 0, d->width, d->height) mipmapLevel:0
                   withBytes:t->linear bytesPerRow:d->width * 4];
    return true;
}

/* Caller holds the lock. create=false only returns resident targets. */
static SOTarget *acquire(const MetalTarget *desc, bool create) {
    SOTarget *found = nil;
    u64 bytes = target_bytes(desc);
    for (SOTarget *t in targets) {
        if (same_target(&t->desc, desc)) { found = t; continue; }
        /* A differently shaped view of the same memory must see our writes. */
        if (t->dirty && overlaps(t, desc->address, bytes) && !download(t)) return nil;
    }
    if (!found) {
        if (!create || !desc->width || !desc->height || desc->width > 16384 || desc->height > 16384)
            return nil;
        found = [SOTarget new];
        found->desc = *desc;
        found->bytes = bytes;
        found->linear = malloc((size_t)desc->width * desc->height * 4);
        if (!found->linear) return nil;
        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:desc->width height:desc->height mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        found.texture = [device newTextureWithDescriptor:td];
        if (!found.texture) return nil;
        /* Keep the cache bounded: evict the least recently used clean target. */
        if (targets.count >= 32) {
            SOTarget *victim = nil;
            for (SOTarget *t in targets)
                if (!t->dirty && (!victim || t->last_use < victim->last_use)) victim = t;
            if (victim) [targets removeObject:victim];
        }
        [targets addObject:found];
    }
    found->last_use = ++use_clock;
    if (!refresh(found)) return nil;
    return found;
}

bool metal_gpu_has_shader(u64 key) {
    if (!enabled) return false;
    pthread_mutex_lock(&lock);
    bool found = libraries[@(key)] != nil;
    pthread_mutex_unlock(&lock);
    return found;
}

bool metal_gpu_range_dirty(u64 address, u64 size) {
    if (!enabled || atomic_load(&dirty_targets) == 0) return false;
    bool dirty = false;
    pthread_mutex_lock(&lock);
    for (SOTarget *t in targets)
        if (t->dirty && overlaps(t, address, size)) dirty = true;
    pthread_mutex_unlock(&lock);
    return dirty;
}

bool metal_gpu_has_texture(u64 key) {
    return textures[@(key)] != nil;
}

bool metal_gpu_can_border(const float b[4]) {
    bool zero_rgb = b[0] == 0 && b[1] == 0 && b[2] == 0;
    bool one_rgb = b[0] == 1 && b[1] == 1 && b[2] == 1;
    return (zero_rgb && (b[3] == 0 || b[3] == 1)) || (one_rgb && b[3] == 1);
}

static id<MTLTexture> texture_for(const MetalTexture *mt) {
    id<MTLTexture> texture = textures[@(mt->key)];
    if (texture) return texture;
    if (!mt->data) return nil;
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = mt->array ? MTLTextureType2DArray : MTLTextureType2D;
    td.pixelFormat = mt->float32 ? MTLPixelFormatRGBA32Float : MTLPixelFormatRGBA8Unorm;
    td.width = mt->width;
    td.height = mt->height;
    td.arrayLength = mt->array ? mt->layers : 1;
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    texture = [device newTextureWithDescriptor:td];
    if (!texture) return nil;
    size_t texel = mt->float32 ? 16 : 4, row = (size_t)mt->width * texel, layer = row * mt->height;
    for (u32 i = 0; i < (mt->array ? mt->layers : 1); ++i)
        [texture replaceRegion:MTLRegionMake2D(0, 0, mt->width, mt->height) mipmapLevel:0 slice:i
                     withBytes:(const u8 *)mt->data + layer * i bytesPerRow:row bytesPerImage:layer];
    textures[@(mt->key)] = texture;
    [texture_order addObject:@(mt->key)];
    while (texture_order.count > 512) {
        [textures removeObjectForKey:texture_order[0]];
        [texture_order removeObjectAtIndex:0];
    }
    return texture;
}

static id<MTLSamplerState> sampler_for(const MetalTexture *mt) {
    static const MTLSamplerAddressMode modes[] = {
        MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat,
        MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToBorderColor};
    unsigned border = mt->border[0] == 1 ? 2 : mt->border[3] == 1 ? 1 : 0;
    u64 key = mt->wrap[0] | mt->wrap[1] << 2 |
              (u64)mt->linear_min_filter << 4 | (u64)mt->linear_mag_filter << 5 | (u64)border << 6;
    id<MTLSamplerState> sampler = samplers[@(key)];
    if (sampler) return sampler;
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = mt->linear_min_filter ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.magFilter = mt->linear_mag_filter ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.sAddressMode = modes[mt->wrap[0] & 3];
    sd.tAddressMode = modes[mt->wrap[1] & 3];
    sd.borderColor = border == 2 ? MTLSamplerBorderColorOpaqueWhite :
                     border == 1 ? MTLSamplerBorderColorOpaqueBlack : MTLSamplerBorderColorTransparentBlack;
    sd.normalizedCoordinates = YES;
    sampler = [device newSamplerStateWithDescriptor:sd];
    samplers[@(key)] = sampler;
    return sampler;
}

static const MTLBlendFactor blend_factors[] = {
    MTLBlendFactorZero, MTLBlendFactorOne, MTLBlendFactorSourceAlpha,
    MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorDestinationAlpha,
    MTLBlendFactorOneMinusDestinationAlpha};

static id<MTLRenderPipelineState> pipeline_for(const MetalDraw *draw) {
    u64 key = draw->msl ? draw->shader_key : 0x5f1a7ULL;
    if (draw->blend)
        key = metal_hash(draw->blend_source, sizeof(draw->blend_source),
                         metal_hash(draw->blend_dest, sizeof(draw->blend_dest), key + 1));
    id<MTLRenderPipelineState> state = pipelines[@(key)];
    if (state) return state;
    id<MTLLibrary> library = flat_library;
    if (draw->msl) {
        library = libraries[@(draw->shader_key)];
        if (!library && [failed_shaders containsObject:@(draw->shader_key)]) return nil;
        if (!library) {
            MTLCompileOptions *options = [MTLCompileOptions new];
            if (@available(macOS 15.0, *)) options.mathMode = MTLMathModeSafe;
            else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                options.fastMathEnabled = NO;
#pragma clang diagnostic pop
            }
            NSError *error = nil;
            NSDate *start = [NSDate date];
            library = [device newLibraryWithSource:@(draw->msl) options:options error:&error];
            if (getenv("SWITCHOS_TRACE_METAL"))
                fprintf(stderr, "[METAL] compiled shader %016llx in %.0f ms (%zu bytes MSL)\n",
                        (unsigned long long)draw->shader_key, -start.timeIntervalSinceNow * 1000, strlen(draw->msl));
            if (!library) {
                [failed_shaders addObject:@(draw->shader_key)];
                fprintf(stderr, "[METAL] Shader compile failed: %.4000s\n", error.localizedDescription.UTF8String);
                if (getenv("SWITCHOS_DUMP_MSL")) {
                    FILE *f = fopen(getenv("SWITCHOS_DUMP_MSL"), "w");
                    if (f) { fputs(draw->msl, f); fclose(f); }
                }
                return nil;
            }
            libraries[@(draw->shader_key)] = library;
        }
    }
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [library newFunctionWithName:draw->msl ? @"vs" : @"flat_vs"];
    pd.fragmentFunction = [library newFunctionWithName:draw->msl ? @"fs" : @"flat_fs"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    if (draw->blend) {
        MTLRenderPipelineColorAttachmentDescriptor *c = pd.colorAttachments[0];
        c.blendingEnabled = YES;
        c.rgbBlendOperation = c.alphaBlendOperation = MTLBlendOperationAdd;
        c.sourceRGBBlendFactor = blend_factors[draw->blend_source[0]];
        c.destinationRGBBlendFactor = blend_factors[draw->blend_dest[0]];
        c.sourceAlphaBlendFactor = blend_factors[draw->blend_source[1]];
        c.destinationAlphaBlendFactor = blend_factors[draw->blend_dest[1]];
    }
    NSError *error = nil;
    state = [device newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!state) {
        fprintf(stderr, "[METAL] Pipeline failed: %s\n", error.localizedDescription.UTF8String);
        return nil;
    }
    pipelines[@(key)] = state;
    return state;
}

static MTLScissorRect clamp_scissor(const MetalTarget *t, bool enabled_rect, u32 x0, u32 y0, u32 x1, u32 y1) {
    if (!enabled_rect) return (MTLScissorRect){0, 0, t->width, t->height};
    if (x1 > t->width) x1 = t->width;
    if (y1 > t->height) y1 = t->height;
    if (x0 > x1) x0 = x1;
    if (y0 > y1) y0 = y1;
    return (MTLScissorRect){x0, y0, x1 - x0, y1 - y0};
}

static bool draw_locked(const MetalTarget *desc, const MetalDraw *draw) {
    SOTarget *t = acquire(desc, true);
    if (!t) return false;
    id<MTLRenderPipelineState> state = pipeline_for(draw);
    if (!state) return false;
    MTLScissorRect scissor = clamp_scissor(desc, draw->scissor, draw->scissor_x0, draw->scissor_y0,
                                           draw->scissor_x1, draw->scissor_y1);
    if (!scissor.width || !scissor.height) return true;
    NSMutableArray *bound = [NSMutableArray array], *bound_samplers = [NSMutableArray array];
    float info[8][4] = {{0}};
    for (unsigned i = 0; i < draw->texture_count && i < 8; ++i) {
        const MetalTexture *mt = &draw->textures[i];
        id<MTLTexture> texture = texture_for(mt);
        id<MTLSamplerState> sampler = sampler_for(mt);
        if (!texture || !sampler) return false;
        [bound addObject:texture];
        [bound_samplers addObject:sampler];
        info[i][0] = mt->normalized ? 1.0f : 1.0f / mt->width;
        info[i][1] = mt->normalized ? 1.0f : 1.0f / mt->height;
        info[i][2] = (float)((mt->array ? mt->layers : 1) - 1);
    }
    size_t vertex_bytes = (size_t)draw->vertex_count * METAL_VERTEX_FLOATS * sizeof(float);
    id<MTLBuffer> vertices = nil;
    if (vertex_bytes > 4096) {
        vertices = [device newBufferWithBytes:draw->vertices length:vertex_bytes options:MTLResourceStorageModeShared];
        if (!vertices) return false;
    }
    id<MTLBuffer> constants = nil;
    if (draw->msl && draw->cbuf_bytes > 4096) {
        constants = [device newBufferWithBytes:draw->cbuf length:draw->cbuf_bytes options:MTLResourceStorageModeShared];
        if (!constants) return false;
    }
    id<MTLRenderCommandEncoder> encoder = encoder_for(t);
    [encoder setRenderPipelineState:state];
    [encoder setScissorRect:scissor];
    float size[2] = {(float)desc->width, (float)desc->height};
    if (vertices) [encoder setVertexBuffer:vertices offset:0 atIndex:0];
    else [encoder setVertexBytes:draw->vertices length:vertex_bytes atIndex:0];
    [encoder setVertexBytes:size length:sizeof(size) atIndex:1];
    if (draw->msl) {
        for (NSUInteger i = 0; i < bound.count; ++i) {
            [encoder setFragmentTexture:bound[i] atIndex:i];
            [encoder setFragmentSamplerState:bound_samplers[i] atIndex:i];
        }
        [encoder setFragmentBytes:info length:sizeof(info) atIndex:0];
        if (constants) [encoder setFragmentBuffer:constants offset:0 atIndex:1];
        else if (draw->cbuf && draw->cbuf_bytes) [encoder setFragmentBytes:draw->cbuf length:draw->cbuf_bytes atIndex:1];
        else { static const u32 zero[4]; [encoder setFragmentBytes:zero length:sizeof(zero) atIndex:1]; }
        [encoder setFragmentBytes:draw->cbuf_table length:sizeof(draw->cbuf_table) atIndex:2];
    } else {
        [encoder setFragmentBytes:draw->flat length:sizeof(draw->flat) atIndex:0];
    }
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:draw->vertex_count];
    mark_dirty(t);
    ++gpu_draws;
    return true;
}

bool metal_gpu_draw(const MetalTarget *desc, const MetalDraw *draw) {
    if (!enabled) return false;
    if (!draw->vertex_count) return true;
    bool ok;
    pthread_mutex_lock(&lock);
    @autoreleasepool { ok = draw_locked(desc, draw); }
    pthread_mutex_unlock(&lock);
    return ok;
}

static bool clear_locked(const MetalTarget *desc, const u8 rgba[4], bool scissor_enabled,
                         u32 x0, u32 y0, u32 x1, u32 y1) {
    SOTarget *t = acquire(desc, false);
    if (!t) return false;
    MTLScissorRect rect = clamp_scissor(desc, scissor_enabled, x0, y0, x1, y1);
    bool full = rect.x == 0 && rect.y == 0 && rect.width == desc->width && rect.height == desc->height;
    if (!full && (!rect.width || !rect.height)) return true;
    MetalDraw flat = {0};
    for (unsigned i = 0; i < 4; ++i) flat.flat[i] = rgba[i] / 255.0f;
    id<MTLRenderPipelineState> state = full ? nil : pipeline_for(&flat);
    if (!full && !state) return false;
    if (full && open_target != t) {
        close_open();
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = t.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(rgba[0] / 255.0, rgba[1] / 255.0,
                                                                rgba[2] / 255.0, rgba[3] / 255.0);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        open_commands = [queue commandBuffer];
        open_encoder = [open_commands renderCommandEncoderWithDescriptor:pass];
        open_target = t;
        [open_encoder setViewport:(MTLViewport){0, 0, desc->width, desc->height, 0, 1}];
    } else {
        if (!state && !(state = pipeline_for(&flat))) return false;
        id<MTLRenderCommandEncoder> encoder = encoder_for(t);
        float quad[6][METAL_VERTEX_FLOATS];
        memset(quad, 0, sizeof(quad));
        const float corners[6][2] = {{0,0},{1,0},{0,1},{1,0},{1,1},{0,1}};
        for (unsigned i = 0; i < 6; ++i) {
            quad[i][0] = corners[i][0] * desc->width;
            quad[i][1] = corners[i][1] * desc->height;
            quad[i][2] = 1;
        }
        float size[2] = {(float)desc->width, (float)desc->height};
        [encoder setRenderPipelineState:state];
        [encoder setScissorRect:rect];
        [encoder setVertexBytes:quad length:sizeof(quad) atIndex:0];
        [encoder setVertexBytes:size length:sizeof(size) atIndex:1];
        [encoder setFragmentBytes:flat.flat length:sizeof(flat.flat) atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    }
    mark_dirty(t);
    return true;
}

bool metal_gpu_clear(const MetalTarget *desc, const u8 rgba[4], bool scissor_enabled,
                     u32 x0, u32 y0, u32 x1, u32 y1) {
    if (!enabled) return false;
    bool ok;
    pthread_mutex_lock(&lock);
    @autoreleasepool { ok = clear_locked(desc, rgba, scissor_enabled, x0, y0, x1, y1); }
    pthread_mutex_unlock(&lock);
    return ok;
}
