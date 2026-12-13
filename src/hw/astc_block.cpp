#include "astc_block.h"
#include "astcenc.h"

namespace {
struct BlockDecoder {
    astcenc_context *context = nullptr;

    BlockDecoder() {
        astcenc_config config;
        if (astcenc_config_init(ASTCENC_PRF_LDR, 4, 4, 1, ASTCENC_PRE_FASTEST,
                                ASTCENC_FLG_DECOMPRESS_ONLY, &config) == ASTCENC_SUCCESS)
            astcenc_context_alloc(&config, 1, &context);
    }

    ~BlockDecoder() {
        if (context) astcenc_context_free(context);
    }
};
}

bool astc_decode_block(const uint8_t block[16], uint8_t rgba[16][4]) {
    thread_local BlockDecoder decoder;
    void *slice = rgba;
    astcenc_image image{4, 4, 1, ASTCENC_TYPE_U8, &slice};
    const astcenc_swizzle channels{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    return decoder.context && astcenc_decompress_image(decoder.context, block, 16, &image,
                                                        &channels, 0) == ASTCENC_SUCCESS;
}
