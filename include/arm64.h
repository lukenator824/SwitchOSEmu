#ifndef SWITCHOS_ARM64_H
#define SWITCHOS_ARM64_H

#include "types.h"

/* Software TLB: caches VA-page -> PA-page translations so the interpreter does
   not walk the guest page tables on every instruction fetch and memory access.
   Flushed wholesale via a generation counter on TLBI and MMU enable/disable. */
#define ARM64_TLB_SIZE 2048
typedef struct { u64 page, ttbr, pa; u32 gen; bool valid; } Arm64TlbEntry;

typedef struct {
    u64 x[31];
    u8 v[32][16];
    u64 sp;
    u64 pc;
    u32 pstate;
    u32 fpsr;
    u64 sp_el0;
    u64 sp_el1;
    u64 elr_el1;
    u64 esr_el1;
    u32 spsr_el1;
    u64 vbar_el1;
    u64 ttbr0_el1;
    u64 ttbr1_el1;
    u64 tcr_el1;
    u64 mair_el1;
    u64 sctlr_el1;
    u64 tpidr_el1;
    u64 tpidr_el0;
    u64 tpidrro_el0;
    u32 csselr_el1;
    u64 par_el1;      /* result of AT (address translation) instructions */
    u64 cycle_count;
    u64 system_counter;
    u64 cntp_cval;
    u32 cntp_ctl;
    u64 exclusive_address, exclusive_value;
    unsigned exclusive_bytes;
    bool mmu_enabled;
    bool halted;
    u32 core_id;      /* 0..3, reported via MPIDR_EL1 affinity0 */
    bool active;      /* false = core parked/not yet started */
    Arm64TlbEntry tlb[ARM64_TLB_SIZE];
} Arm64Cpu;

void arm64_tlb_flush_all(void);

u64 mmu_translate(Arm64Cpu *cpu, u64 va);

#define PSTATE_N (1u << 31)
#define PSTATE_Z (1u << 30)
#define PSTATE_C (1u << 29)
#define PSTATE_V (1u << 28)

void cpu_init(Arm64Cpu *cpu);
void cpu_reset(Arm64Cpu *cpu, u64 entry_addr);
int  cpu_step(Arm64Cpu *cpu);
int  cpu_step_instruction(Arm64Cpu *cpu, u32 insn);
int  cpu_run(Arm64Cpu *cpu, u64 max_cycles);
void cpu_inject_svc(Arm64Cpu *cpu, u32 immediate);
void cpu_take_irq(Arm64Cpu *cpu);
bool cpu_physical_timer_pending(const Arm64Cpu *cpu);

#endif
