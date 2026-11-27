#ifndef SWITCHOS_GPU_MAPPING_H
#define SWITCHOS_GPU_MAPPING_H
#include "types.h"
/* Resolve a mapping's reserved span and the bytes actually backed by nvmap.
   Padding is never backed memory and must not be accessed as guest RAM. */
bool gpu_mapping_lengths(u64 allocation, u64 offset, u64 requested, bool fixed,
                         u64 *span, u64 *backed);
#endif
