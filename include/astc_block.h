#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
bool astc_decode_block(const uint8_t block[16], uint8_t rgba[16][4]);
#ifdef __cplusplus
}
#endif
