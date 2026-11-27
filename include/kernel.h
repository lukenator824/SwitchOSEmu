#ifndef SWITCHOS_KERNEL_H
#define SWITCHOS_KERNEL_H

#include "types.h"
#include "arm64.h"
#include "memory.h"
#include "kip.h"
#include "content.h"

#define KERNEL_BASE        0xFFFFFF8000000000ULL
#define KERNEL_LOAD_VADDR  0xFFFFFF8000060000ULL
#define KERNEL_LOAD_PADDR  0x80060000ULL
#define KERNEL_STACK_TOP   0x80100000ULL

#define PROCESS_BASE       0x08000000ULL

typedef struct {
    u8  *kernel_bin;
    u32  kernel_size;
    u8  *ini1_bin;
    u32  ini1_size;
    KipImage boot_kip;
    ContentIndex content;
    bool kernel_loaded;
    bool boot_kip_loaded;
    u8  *boot_logo_bntx;
    u32  boot_logo_size;
    u64  svc_count;
    u64  mmio_count;
} HorizonState;

int  horizon_init(HorizonState *state);
int  horizon_load_kernel(HorizonState *state, const char *kernel_path);
int  horizon_load_ini1(HorizonState *state, const char *ini1_path);
int  horizon_load_package2(HorizonState *state, const char *pk2_dir);
void horizon_handle_svc(HorizonState *state, Arm64Cpu *cpu, u32 svc_id);
const u8 *horizon_find_boot_logo(HorizonState *state, u32 *out_size);

#endif
