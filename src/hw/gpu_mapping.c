#include "gpu_mapping.h"

bool gpu_mapping_lengths(u64 allocation, u64 offset, u64 requested, bool fixed,
                         u64 *span, u64 *backed) {
    if (!span || !backed || offset >= allocation) return false;
    u64 available = allocation - offset;
    if (!requested) requested = available;
    if (requested <= available) {
        *span = requested;
        *backed = requested;
        return true;
    }
    /* qlaunch reserves fixed 64 KiB GPU pages for smaller allocations. Record
       their padding explicitly; no GPU translation may treat it as RAM. */
    if (!fixed || offset || available > UINT64_MAX - 0xffff ||
        requested != ((available + 0xffff) & ~(u64)0xffff)) return false;
    *span = requested;
    *backed = available;
    return true;
}
