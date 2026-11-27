#include "gpu_mapping.h"
int main(void) {
    u64 span, backed;
    if (!gpu_mapping_lengths(0x2000, 0, 0x10000, true, &span, &backed) || span != 0x10000 || backed != 0x2000) return 1;
    if (gpu_mapping_lengths(0x2000, 0, 0x10000, false, &span, &backed)) return 2;
    if (gpu_mapping_lengths(0x2000, 0x1000, 0x10000, true, &span, &backed)) return 3;
    if (gpu_mapping_lengths(0x2000, 0, 0x20000, true, &span, &backed)) return 4;
    if (!gpu_mapping_lengths(0x5000, 0x1000, 0, false, &span, &backed) || span != 0x4000 || backed != 0x4000) return 5;
    if (gpu_mapping_lengths(0x2000, 0x2000, 0, false, &span, &backed)) return 6;
    return 0;
}
