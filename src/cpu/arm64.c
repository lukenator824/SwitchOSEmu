#include "arm64.h"
#include "memory.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

/* Stage-1 translation for the 4 KiB granule used by Horizon. The TTBRs
   and descriptors contain guest physical addresses on the Tegra memory bus. */
static u64 walk_page_tables(Arm64Cpu *cpu, u64 va, u64 *par, bool user, bool write) {
    if (!cpu->mmu_enabled) {
        if (par) *par = (va & 0x0000fffffffff000ULL) | (1ULL << 11);
        return va;
    }

    u64 tcr = cpu->tcr_el1;
    u64 ttbr;
    u32 tsz;
    bool upper = (va >> 63) != 0;

    if (upper) {
        ttbr = cpu->ttbr1_el1;
        tsz = (tcr >> 16) & 0x3F;  /* T1SZ */
    } else {
        ttbr = cpu->ttbr0_el1;
        tsz = tcr & 0x3F;          /* T0SZ */
    }

    if (tsz == 0) tsz = 25;

    u64 base_addr = ttbr & 0x0000FFFFFFFFF000ULL;
    int va_bits = 64 - tsz;

    /* Determine starting level for 4KB granule:
     * L0 handles bits [47:39] - start at L0 if va_bits > 39
     * L1 handles bits [38:30] - start at L1 if va_bits > 30
     * L2 handles bits [29:21] - start at L2 if va_bits > 21 */
    int start_level;
    if (va_bits > 39) start_level = 0;
    else if (va_bits > 30) start_level = 1;
    else if (va_bits > 21) start_level = 2;
    else start_level = 3;

    u64 table = base_addr;

    for (int level = start_level; level <= 3; level++) {
        int shift = (3 - level) * 9 + 12;
        u64 index = (va >> shift) & 0x1FF;
        u64 desc_addr = table + index * 8;
        u64 desc = mem_read64_fast(&g_bus, desc_addr);

        if (!(desc & 1) || (!(desc & 2) && (level == 0 || level == 3))) {
            if (par) {
                *par = 1 | ((4u + level) << 1);
                return va;
            }
            static int fault_prints = 0;
            if (fault_prints < 50) {
                fault_prints++;
                printf("[MMU] Translation fault: VA=0x%llx PC=0x%llx core=%u EL%u level=%d desc=0x%llx table=0x%llx idx=%llu\n",
                       (unsigned long long)va, (unsigned long long)cpu->pc,
                       cpu->core_id, (cpu->pstate >> 2) & 3, level,
                       (unsigned long long)desc, (unsigned long long)table,
                       (unsigned long long)index);
            }
            return va;
        }

        if (level == 3 || !(desc & 2)) {
            u64 offset_mask = (1ULL << shift) - 1;
            u64 pa = (desc & 0x0000fffffffff000ULL & ~offset_mask) | (va & offset_mask);
            if (par) {
                unsigned attr_index = (desc >> 2) & 7;
                u64 attr = (cpu->mair_el1 >> (8 * attr_index)) & 0xff;
                if (!(desc & (1u << 10)))
                    *par = 1 | ((8u + level) << 1);
                else if ((user && !(desc & (1u << 6))) || (write && (desc & (1u << 7))))
                    *par = 1 | ((12u + level) << 1);
                else
                    *par = (attr << 56) | (pa & 0x0000fffffffff000ULL) |
                           (1u << 11) | (((desc >> 8) & 3) << 7);
            }
            return pa;
        }

        /* Table descriptor — follow to next level */
        table = desc & 0x0000FFFFFFFFF000ULL;
    }

    return va;
}

/* Global TLB generation. Any TLBI or MMU enable/disable bumps it, which
   invalidates every cached entry on every core at once (conservative but
   correct for the inner-shareable TLBI broadcasts the guest kernel issues). */
static u32 g_tlb_gen = 1;
void arm64_tlb_flush_all(void) { g_tlb_gen++; }

u64 mmu_translate(Arm64Cpu *cpu, u64 va) {
    if (!cpu->mmu_enabled) return va;
    u64 page = va & ~0xFFFULL;
    u64 ttbr = (va >> 63) ? cpu->ttbr1_el1 : cpu->ttbr0_el1;
    Arm64TlbEntry *e = &cpu->tlb[(page >> 12) & (ARM64_TLB_SIZE - 1)];
    if (e->valid && e->gen == g_tlb_gen && e->page == page && e->ttbr == ttbr)
        return e->pa | (va & 0xFFFULL);
    u64 pa = walk_page_tables(cpu, va, NULL, false, false);
    e->valid = true; e->gen = g_tlb_gen; e->page = page; e->ttbr = ttbr;
    e->pa = pa & ~0xFFFULL;
    return pa;
}

static inline u64 reg_read(Arm64Cpu *cpu, int reg) {
    if (reg == 31) return cpu->sp;
    return cpu->x[reg];
}

static inline u64 reg_read_zr(Arm64Cpu *cpu, int reg) {
    if (reg == 31) return 0;
    return cpu->x[reg];
}

static inline u32 get_rd(u32 insn) { return insn & 0x1F; }
static inline u32 get_rn(u32 insn) { return (insn >> 5) & 0x1F; }
static inline u32 get_rm(u32 insn) { return (insn >> 16) & 0x1F; }

static void update_nz_64(Arm64Cpu *cpu, u64 result) {
    cpu->pstate &= ~(PSTATE_N | PSTATE_Z);
    if (result == 0)  cpu->pstate |= PSTATE_Z;
    if (result >> 63)  cpu->pstate |= PSTATE_N;
}

static void update_nz_32(Arm64Cpu *cpu, u32 result) {
    cpu->pstate &= ~(PSTATE_N | PSTATE_Z);
    if (result == 0)  cpu->pstate |= PSTATE_Z;
    if (result >> 31)  cpu->pstate |= PSTATE_N;
}

static bool cond_holds(Arm64Cpu *cpu, u32 cond) {
    bool n = (cpu->pstate & PSTATE_N) != 0;
    bool z = (cpu->pstate & PSTATE_Z) != 0;
    bool c = (cpu->pstate & PSTATE_C) != 0;
    bool v = (cpu->pstate & PSTATE_V) != 0;
    bool result;
    switch (cond >> 1) {
    case 0: result = z; break;
    case 1: result = c; break;
    case 2: result = n; break;
    case 3: result = v; break;
    case 4: result = c && !z; break;
    case 5: result = n == v; break;
    case 6: result = n == v && !z; break;
    case 7: result = true; break;
    default: result = false;
    }
    if ((cond & 1) && cond != 0xF)
        result = !result;
    return result;
}

static u64 shift_val(u64 val, u32 shift_type, u32 amount, bool sf) {
    if (amount == 0) return val;
    int bits = sf ? 64 : 32;
    if (!sf) val &= 0xFFFFFFFF;
    switch (shift_type) {
    case 0: return val << amount;
    case 1: return val >> amount;
    case 2: return sf ? (u64)((s64)val >> amount) : (u64)(u32)((s32)(u32)val >> amount);
    case 3:
        amount %= bits;
        if (sf) return (val >> amount) | (val << (64 - amount));
        else return (u64)(((u32)val >> amount) | ((u32)val << (32 - amount)));
    }
    return val;
}

/* ============= Data Processing - Immediate ============= */

static int exec_dp_imm(Arm64Cpu *cpu, u32 insn) {
    u32 op = (insn >> 23) & 0x7;
    bool sf = (insn >> 31) & 1;

    /* PC-rel addressing: ADR/ADRP */
    if (op == 0 || op == 1) {
        bool is_adrp = (insn >> 31) & 1;
        s64 immhi = (s64)((insn >> 5) & 0x7FFFF) << 2;
        s64 immlo = (s64)((insn >> 29) & 3);
        s64 imm = (immhi | immlo);
        if (imm & (1LL << 20)) imm |= ~((1LL << 21) - 1);
        u32 rd = get_rd(insn);
        u64 result;
        if (is_adrp) result = (cpu->pc & ~0xFFFULL) + (imm << 12);
        else          result = cpu->pc + imm;
        if (rd < 31) cpu->x[rd] = result;
        return 0;
    }

    /* ADD/SUB immediate */
    if (op == 2 || op == 3) {
        bool is_sub = (insn >> 30) & 1;
        bool set_flags = (insn >> 29) & 1;
        u32 sh = (insn >> 22) & 3;
        u64 imm12 = (insn >> 10) & 0xFFF;
        u32 rd = get_rd(insn);
        u32 rn = get_rn(insn);
        if (sh == 1) imm12 <<= 12;
        u64 src = (rn == 31 && !set_flags) ? cpu->sp : reg_read(cpu, rn);
        u64 result;
        if (is_sub) {
            result = src - imm12;
            if (set_flags) {
                if (sf) { update_nz_64(cpu, result); cpu->pstate = (cpu->pstate & ~PSTATE_C) | (src >= imm12 ? PSTATE_C : 0); }
                else    { u32 r32 = (u32)result; update_nz_32(cpu, r32); cpu->pstate = (cpu->pstate & ~PSTATE_C) | ((u32)src >= (u32)imm12 ? PSTATE_C : 0); result = r32; }
                cpu->pstate &= ~PSTATE_V;
            }
        } else {
            result = src + imm12;
            if (set_flags) {
                if (sf) { update_nz_64(cpu, result); cpu->pstate = (cpu->pstate & ~PSTATE_C) | (result < src ? PSTATE_C : 0); }
                else    { u32 r32 = (u32)result; update_nz_32(cpu, r32); cpu->pstate = (cpu->pstate & ~PSTATE_C) | (r32 < (u32)src ? PSTATE_C : 0); result = r32; }
                cpu->pstate &= ~PSTATE_V;
            }
        }
        if (!sf) result &= 0xFFFFFFFF;
        if (rd == 31 && !set_flags) cpu->sp = result;
        else if (rd < 31)            cpu->x[rd] = result;
        return 0;
    }

    /* Logical immediate */
    if (op == 4) {
        u32 opc = (insn >> 29) & 3;
        u32 rd = get_rd(insn);
        u32 rn = get_rn(insn);
        u32 immr = (insn >> 16) & 0x3F;
        u32 imms = (insn >> 10) & 0x3F;
        u32 N = (insn >> 22) & 1;
        int len = 0;
        if (N) { len = 6; }
        else { u32 not_imms = ~imms & 0x3F; for (int i = 5; i >= 1; i--) { if (not_imms & (1u << i)) { len = i; break; } } }
        if (len == 0) return -1;
        int esize = 1 << len;
        int levels = esize - 1;
        int s = imms & levels;
        int r = immr & levels;
        u64 welem = ((u64)1 << (s + 1)) - 1;
        if (r > 0) welem = (welem >> r) | (welem << (esize - r));
        if (esize < 64) welem &= ((u64)1 << esize) - 1;
        u64 imm = 0;
        for (int i = 0; i < 64; i += esize) imm |= welem << i;
        if (!sf) imm &= 0xFFFFFFFF;
        u64 src = reg_read_zr(cpu, rn);
        u64 result;
        switch (opc) {
        case 0: result = src & imm; break;
        case 1: result = src | imm; break;
        case 2: result = src ^ imm; break;
        case 3: result = src & imm;
                if (sf) update_nz_64(cpu, result); else update_nz_32(cpu, (u32)result);
                cpu->pstate &= ~(PSTATE_C | PSTATE_V); break;
        default: result = 0;
        }
        if (!sf) result &= 0xFFFFFFFF;
        if (rd == 31) {
            if (opc == 1) cpu->sp = result; /* ORR imm: Rd=31 → SP (MOV SP, imm) */
            /* ANDS (opc=3): Rd=31 is ZR (TST), AND/EOR: Rd=31 is ZR too */
        } else {
            cpu->x[rd] = result;
        }
        return 0;
    }

    /* MOVN/MOVZ/MOVK */
    if (op == 5) {
        u32 opc = (insn >> 29) & 3;
        u32 hw = (insn >> 21) & 3;
        u64 imm16 = (insn >> 5) & 0xFFFF;
        u32 rd = get_rd(insn);
        u64 val;
        switch (opc) {
        case 0: val = ~(imm16 << (hw * 16)); if (!sf) val &= 0xFFFFFFFF; break;
        case 2: val = imm16 << (hw * 16); break;
        case 3: val = cpu->x[rd]; val &= ~((u64)0xFFFF << (hw * 16)); val |= imm16 << (hw * 16); break;
        default: return -1;
        }
        if (rd < 31) cpu->x[rd] = val;
        return 0;
    }

    /* Bitfield: SBFM/BFM/UBFM */
    if (op == 6) {
        u32 opc = (insn >> 29) & 3;
        u32 rd = get_rd(insn);
        u32 rn = get_rn(insn);
        u32 immr = (insn >> 16) & 0x3F;
        u32 imms = (insn >> 10) & 0x3F;
        u64 src = reg_read(cpu, rn);
        int bits = sf ? 64 : 32;
        if (opc == 2) {
            u64 result;
            if (imms >= immr) result = (src >> immr) & (((u64)1 << (imms - immr + 1)) - 1);
            else result = (src & (((u64)1 << (imms + 1)) - 1)) << (bits - immr);
            if (!sf) result &= 0xFFFFFFFF;
            if (rd < 31) cpu->x[rd] = result;
        } else if (opc == 0) {
            u64 result;
            if (imms >= immr) {
                result = (src >> immr) & (((u64)1 << (imms - immr + 1)) - 1);
                if (result & ((u64)1 << (imms - immr)))
                    result |= ~(((u64)1 << (imms - immr + 1)) - 1);
            } else {
                result = (src & (((u64)1 << (imms + 1)) - 1)) << (bits - immr);
            }
            if (!sf) result = (u64)(s32)(u32)result;
            if (rd < 31) cpu->x[rd] = result;
        } else {
            u64 dst = (rd < 31) ? cpu->x[rd] : 0;
            u64 mask, bits_val;
            if (imms >= immr) {
                int width = imms - immr + 1;
                mask = (((u64)1 << width) - 1);
                bits_val = (src >> immr) & mask;
            } else {
                int width = imms + 1;
                int pos = bits - immr;
                mask = (((u64)1 << width) - 1) << pos;
                bits_val = (src & (((u64)1 << width) - 1)) << pos;
            }
            u64 result = (dst & ~mask) | (bits_val & mask);
            if (!sf) result &= 0xFFFFFFFF;
            if (rd < 31) cpu->x[rd] = result;
        }
        return 0;
    }

    /* EXTR */
    if (op == 7) {
        u32 rd = get_rd(insn);
        u32 rn = get_rn(insn);
        u32 rm = get_rm(insn);
        u32 imms = (insn >> 10) & 0x3F;
        u64 hi = reg_read(cpu, rn);
        u64 lo = reg_read(cpu, rm);
        u64 result;
        if (sf) {
            if (imms == 0) result = lo;
            else result = (hi << (64 - imms)) | (lo >> imms);
        } else {
            if (imms == 0) result = (u32)lo;
            else result = ((u32)hi << (32 - imms)) | ((u32)lo >> imms);
            result &= 0xFFFFFFFF;
        }
        if (rd < 31) cpu->x[rd] = result;
        return 0;
    }

    return -1;
}

/* ============= Data Processing - Register ============= */

static int exec_logical_shifted(Arm64Cpu *cpu, u32 insn) {
    bool sf = (insn >> 31) & 1;
    u32 opc = (insn >> 29) & 3;
    u32 shift_type = (insn >> 22) & 3;
    bool invert = (insn >> 21) & 1;
    u32 shift_amt = (insn >> 10) & 0x3F;
    u32 rd = get_rd(insn);
    u32 rn = get_rn(insn);
    u32 rm = get_rm(insn);
    u64 val_n = reg_read_zr(cpu, rn);
    u64 val_m = shift_val(reg_read_zr(cpu, rm), shift_type, shift_amt, sf);
    if (invert) val_m = ~val_m;
    u64 result;
    switch (opc) {
    case 0: result = val_n & val_m; break;        /* AND / BIC */
    case 1: result = val_n | val_m; break;        /* ORR / ORN */
    case 2: result = val_n ^ val_m; break;        /* EOR / EON */
    case 3: result = val_n & val_m;               /* ANDS / BICS */
            if (sf) update_nz_64(cpu, result);
            else    update_nz_32(cpu, (u32)result);
            cpu->pstate &= ~(PSTATE_C | PSTATE_V);
            break;
    default: result = 0;
    }
    if (!sf) result &= 0xFFFFFFFF;
    if (rd < 31) cpu->x[rd] = result;
    /* Note: for logical ops, rd=31 is XZR (discard), not SP */
    return 0;
}

static u64 extend_reg(u64 val, u32 option, u32 shift) {
    switch (option) {
        case 0: val = (u64)(u8)val;  break; // UXTB
        case 1: val = (u64)(u16)val; break; // UXTH
        case 2: val = (u64)(u32)val; break; // UXTW
        case 3: break;                       // UXTX
        case 4: val = (u64)(s64)(s8)val;  break; // SXTB
        case 5: val = (u64)(s64)(s16)val; break; // SXTH
        case 6: val = (u64)(s64)(s32)val; break; // SXTW
        case 7: break;                            // SXTX
    }
    return val << shift;
}

static int exec_addsub_shifted(Arm64Cpu *cpu, u32 insn) {
    bool sf = (insn >> 31) & 1;
    bool is_sub = (insn >> 30) & 1;
    bool set_flags = (insn >> 29) & 1;
    u32 rd = get_rd(insn);
    u32 rn = get_rn(insn);
    u32 rm = get_rm(insn);
    bool is_extended = (insn >> 21) & 1;

    u64 val_n, val_m;
    if (is_extended) {
        u32 option = (insn >> 13) & 7;
        u32 imm3 = (insn >> 10) & 7;
        val_n = (rn == 31) ? cpu->sp : cpu->x[rn];
        val_m = extend_reg((rm < 31) ? cpu->x[rm] : 0, option, imm3);
    } else {
        u32 shift_type = (insn >> 22) & 3;
        u32 shift_amt = (insn >> 10) & 0x3F;
        val_n = reg_read_zr(cpu, rn);
        val_m = shift_val(reg_read_zr(cpu, rm), shift_type, shift_amt, sf);
    }
    u64 result;
    if (is_sub) {
        result = val_n - val_m;
        if (set_flags) {
            if (sf) { update_nz_64(cpu, result); cpu->pstate = (cpu->pstate & ~PSTATE_C) | (val_n >= val_m ? PSTATE_C : 0); }
            else    { u32 r = (u32)result; update_nz_32(cpu, r); cpu->pstate = (cpu->pstate & ~PSTATE_C) | ((u32)val_n >= (u32)val_m ? PSTATE_C : 0); }
            cpu->pstate &= ~PSTATE_V;
        }
    } else {
        result = val_n + val_m;
        if (set_flags) {
            if (sf) { update_nz_64(cpu, result); cpu->pstate = (cpu->pstate & ~PSTATE_C) | (result < val_n ? PSTATE_C : 0); }
            else    { u32 r = (u32)result; update_nz_32(cpu, r); cpu->pstate = (cpu->pstate & ~PSTATE_C) | (r < (u32)val_n ? PSTATE_C : 0); }
            cpu->pstate &= ~PSTATE_V;
        }
    }
    if (!sf) result &= 0xFFFFFFFF;
    if (rd == 31 && !set_flags) cpu->sp = result;
    else if (rd < 31) cpu->x[rd] = result;
    return 0;
}

static int exec_dp_reg(Arm64Cpu *cpu, u32 insn) {
    bool sf = (insn >> 31) & 1;
    u32 rd = get_rd(insn);
    u32 rn = get_rn(insn);
    u32 rm = get_rm(insn);

    u32 op_hi = (insn >> 24) & 0x1F;

    /* Logical (shifted register): 0_1010_xxx */
    if ((op_hi & 0x1F) == 0x0A) return exec_logical_shifted(cpu, insn);
    /* ADD/SUB (shifted register): 0_1011_xxx */
    if ((op_hi & 0x1F) == 0x0B) return exec_addsub_shifted(cpu, insn);

    /* ADD/SUB (extended register) also caught by 0x0B check above */

    /* Conditional select: CSEL/CSINC/CSINV/CSNEG */
    if ((insn & 0x1FE00000) == 0x1A800000 || (insn & 0x1FE00000) == 0x1A000000) {
        u32 op_cs = (insn >> 30) & 1;
        u32 op2_cs = (insn >> 10) & 3;
        u32 cond = (insn >> 12) & 0xF;
        u64 val_n = reg_read_zr(cpu, rn);
        u64 val_m = reg_read_zr(cpu, rm);
        u64 result;
        if (cond_holds(cpu, cond)) {
            result = val_n;
        } else {
            if (op_cs == 0 && op2_cs == 0)      result = val_m;
            else if (op_cs == 0 && op2_cs == 1)  result = val_m + 1;
            else if (op_cs == 1 && op2_cs == 0)  result = ~val_m;
            else                                  result = (~val_m) + 1;
        }
        if (!sf) result &= 0xFFFFFFFF;
        if (rd < 31) cpu->x[rd] = result;
        return 0;
    }

    /* Conditional compare (register and immediate): CCMP / CCMN */
    if ((insn & 0x1FE00000) == 0x1A400000) {
        bool is_ccmp = (insn >> 30) & 1;      /* 1=CCMP(sub), 0=CCMN(add) */
        bool is_imm  = (insn >> 11) & 1;      /* 1=immediate, 0=register */
        u32 cond = (insn >> 12) & 0xF;
        u32 nzcv = insn & 0xF;
        u64 val_n = reg_read_zr(cpu, rn);
        u64 val_m = is_imm ? ((insn >> 16) & 0x1F) : reg_read_zr(cpu, rm);
        if (cond_holds(cpu, cond)) {
            u64 res;
            bool n, z, c, v;
            if (is_ccmp) {
                res = val_n - val_m;
                if (sf) {
                    c = val_n >= val_m;
                    v = (((val_n ^ val_m) & (val_n ^ res)) >> 63) & 1;
                    n = (res >> 63) & 1; z = (res == 0);
                } else {
                    u32 a=(u32)val_n,b=(u32)val_m,r=a-b;
                    c = a >= b; v = (((a^b)&(a^r)) >> 31)&1;
                    n = (r >> 31)&1; z = (r == 0);
                }
            } else {
                res = val_n + val_m;
                if (sf) {
                    c = res < val_n;
                    v = ((~(val_n ^ val_m) & (val_n ^ res)) >> 63) & 1;
                    n = (res >> 63) & 1; z = (res == 0);
                } else {
                    u32 a=(u32)val_n,b=(u32)val_m,r=a+b;
                    c = r < a; v = ((~(a^b)&(a^r)) >> 31)&1;
                    n = (r >> 31)&1; z = (r == 0);
                }
            }
            cpu->pstate &= ~(PSTATE_N|PSTATE_Z|PSTATE_C|PSTATE_V);
            if (n) cpu->pstate |= PSTATE_N;
            if (z) cpu->pstate |= PSTATE_Z;
            if (c) cpu->pstate |= PSTATE_C;
            if (v) cpu->pstate |= PSTATE_V;
        } else {
            cpu->pstate &= ~(PSTATE_N|PSTATE_Z|PSTATE_C|PSTATE_V);
            if (nzcv & 0x8) cpu->pstate |= PSTATE_N;
            if (nzcv & 0x4) cpu->pstate |= PSTATE_Z;
            if (nzcv & 0x2) cpu->pstate |= PSTATE_C;
            if (nzcv & 0x1) cpu->pstate |= PSTATE_V;
        }
        return 0;
    }

    /* Data-processing (2 source): UDIV, SDIV, LSLV, LSRV, ASRV, RORV */
    if ((insn & 0x5FE00000) == 0x1AC00000) {
        u32 opcode2 = (insn >> 10) & 0x3F;
        u64 val_n = reg_read_zr(cpu, rn);
        u64 val_m = reg_read_zr(cpu, rm);
        u64 result = 0;
        int bits = sf ? 64 : 32;
        switch (opcode2) {
        case 0x02: result = val_m == 0 ? 0 : (sf ? val_n / val_m : (u32)val_n / (u32)val_m); break;
        case 0x03: result = val_m == 0 ? 0 : (sf ? (u64)((s64)val_n / (s64)val_m) : (u64)(u32)((s32)(u32)val_n / (s32)(u32)val_m)); break;
        case 0x08: result = val_n << (val_m % bits); break;
        case 0x09: result = sf ? val_n >> (val_m % 64) : (u32)val_n >> (val_m % 32); break;
        case 0x0A: result = sf ? (u64)((s64)val_n >> (val_m % 64)) : (u64)(u32)((s32)(u32)val_n >> (val_m % 32)); break;
        case 0x0B: { u32 a = val_m % bits; result = sf ? (val_n >> a) | (val_n << (64-a)) : ((u32)val_n >> a) | ((u32)val_n << (32-a)); break; }
        default: return -1;
        }
        if (!sf) result &= 0xFFFFFFFF;
        if (rd < 31) cpu->x[rd] = result;
        return 0;
    }

    /* SMULH and UMULH return the upper half of a 128-bit product. */
    if ((insn & 0xFFE0FC00) == 0x9B407C00 ||
        (insn & 0xFFE0FC00) == 0x9BC07C00) {
        u64 high;
        if (insn & 0x00800000) {
            __uint128_t product = (__uint128_t)reg_read_zr(cpu, rn) * reg_read_zr(cpu, rm);
            high = (u64)(product >> 64);
        } else {
            __int128_t product = (__int128_t)(s64)reg_read_zr(cpu, rn) *
                                 (s64)reg_read_zr(cpu, rm);
            high = (u64)((__uint128_t)product >> 64);
        }
        if (rd < 31) cpu->x[rd] = high;
        return 0;
    }

    /* Data-processing (3 source): MADD, MSUB, etc. */
    if ((insn & 0x1F000000) == 0x1B000000) {
        u32 o0 = (insn >> 15) & 1;
        u32 ra = (insn >> 10) & 0x1F;
        u64 val_n = reg_read_zr(cpu, rn);
        u64 val_m = reg_read_zr(cpu, rm);
        u64 val_a = reg_read_zr(cpu, ra);
        u64 result = o0 ? val_a - val_n * val_m : val_a + val_n * val_m;
        if (!sf) result &= 0xFFFFFFFF;
        if (rd < 31) cpu->x[rd] = result;
        return 0;
    }

    /* ADD/SUB with carry */
    if ((insn & 0x1FE00000) == 0x1A000000) {
        bool is_sub = (insn >> 30) & 1;
        bool carry_in = (cpu->pstate & PSTATE_C) != 0;
        u64 val_n = reg_read_zr(cpu, rn);
        u64 val_m = reg_read_zr(cpu, rm);
        u64 result;
        if (is_sub) result = val_n - val_m - (carry_in ? 0 : 1);
        else        result = val_n + val_m + (carry_in ? 1 : 0);
        if (!sf) result &= 0xFFFFFFFF;
        if (rd < 31) cpu->x[rd] = result;
        return 0;
    }

    /* CLZ, CLS, RBIT, REV, etc. (1-source) */
    if ((insn & 0x5FE00000) == 0x5AC00000) {
        u32 opcode2 = (insn >> 10) & 0x3F;
        u64 val = reg_read_zr(cpu, rn);
        u64 result = 0;
        switch (opcode2) {
        case 0x00: /* RBIT */
            if (sf) { for (int i = 0; i < 64; i++) result |= ((val >> i) & 1) << (63-i); }
            else    { for (int i = 0; i < 32; i++) result |= (((u32)val >> i) & 1) << (31-i); }
            break;
        case 0x04: /* CLZ */
            if (sf) { result = val == 0 ? 64 : __builtin_clzll(val); }
            else    { result = (u32)val == 0 ? 32 : __builtin_clz((u32)val); }
            break;
        case 0x01: /* REV16: reverse bytes within every halfword. */
            result = ((val & 0x00ff00ff00ff00ffULL) << 8) |
                     ((val & 0xff00ff00ff00ff00ULL) >> 8);
            break;
        case 0x02: /* REV32 / REV (32-bit): reverse bytes within every word. */
            result = (u64)__builtin_bswap32((u32)(val >> 32)) << 32 |
                     __builtin_bswap32((u32)val);
            break;
        case 0x03: /* REV (64-bit) */
            if (!sf) return -1;
            result = __builtin_bswap64(val);
            break;
        default:
            result = val;
        }
        if (!sf) result &= 0xFFFFFFFF;
        if (rd < 31) cpu->x[rd] = result;
        return 0;
    }

    return -1;
}

/* ============= Load/Store ============= */

static inline u64 xlat(Arm64Cpu *cpu, u64 va) { return mmu_translate(cpu, va); }

static u8 aes_multiply(u8 a, u8 b) {
    u8 result = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1) result ^= a;
        a = (u8)((a << 1) ^ ((a & 0x80) ? 0x1b : 0));
        b >>= 1;
    }
    return result;
}

static u8 aes_sub_byte(u8 value) {
    u8 inverse = 1;
    u8 power = value;
    unsigned exponent = 254;
    while (exponent) {
        if (exponent & 1) inverse = aes_multiply(inverse, power);
        power = aes_multiply(power, power);
        exponent >>= 1;
    }
    u8 result = inverse;
    for (int shift = 1; shift <= 4; shift++)
        result ^= (u8)((inverse << shift) | (inverse >> (8 - shift)));
    return result ^ 0x63;
}

static u64 vector_lane(const u8 *reg, unsigned index, unsigned bytes) {
    u64 value = 0;
    memcpy(&value, reg + index * bytes, bytes);
    return value;
}

static s64 signed_vector_lane(const u8 *reg, unsigned index, unsigned bytes) {
    unsigned shift = 64 - 8 * bytes;
    return (s64)(vector_lane(reg, index, bytes) << shift) >> shift;
}

static void put_vector_lane(u8 *reg, unsigned index, unsigned bytes, u64 value) {
    memcpy(reg + index * bytes, &value, bytes);
}

static u64 signed_vector_saturate(Arm64Cpu *cpu, __int128_t value, unsigned bytes) {
    __int128_t limit = ((__int128_t)1) << (bytes * 8 - 1);
    if (value >= limit) {
        cpu->fpsr |= 1u << 27;
        return (u64)(limit-1);
    }
    if (value < -limit) {
        cpu->fpsr |= 1u << 27;
        return (u64)-limit;
    }
    return (u64)value;
}

static int exec_simd(Arm64Cpu *cpu, u32 insn) {
    u32 rd = get_rd(insn);
    u32 rn = get_rn(insn);
    u32 vector_op = insn & 0xbfe0fc00u;
    unsigned vector_bytes = (insn & (1u << 30)) ? 16 : 8;
    bool scalar_element = (insn & 0xffe0fc00u) == 0x5e000400u;
    bool insert_element = (insn & 0xffe08400u) == 0x6e000400u;
    bool duplicate_gpr = vector_op == 0x0e000c00u;
    if (scalar_element || insert_element || duplicate_gpr) {
        unsigned imm5 = (insn >> 16) & 31;
        if (!(imm5 & 15)) return -1;
        unsigned size = (unsigned)__builtin_ctz(imm5), bytes = 1u << size;
        unsigned index = imm5 >> (size+1);
        u8 element[8];
        if (insert_element) {
            unsigned source = ((insn >> 11) & 15) >> size;
            memcpy(element,cpu->v[rn]+source*bytes,bytes);
            memcpy(cpu->v[rd]+index*bytes,element,bytes);
        } else if (scalar_element) {
            memcpy(element,cpu->v[rn]+index*bytes,bytes);
            memset(cpu->v[rd],0,16);
            memcpy(cpu->v[rd],element,bytes);
        } else {
            if (index || (size == 3 && vector_bytes == 8)) return -1;
            u64 value = reg_read_zr(cpu,rn);
            memset(cpu->v[rd],0,16);
            for (unsigned i = 0; i < vector_bytes; i += bytes)
                memcpy(cpu->v[rd]+i,&value,bytes);
        }
        return 0;
    }
    u32 scalar_indexed = insn & 0xffc0f400u;
    u32 vector_indexed = insn & 0xbfc0f400u;
    bool indexed_mul = scalar_indexed == 0x5f809000u || vector_indexed == 0x0f809000u;
    bool indexed_mla = scalar_indexed == 0x5f801000u || vector_indexed == 0x0f801000u;
    if (indexed_mul || indexed_mla) {
        unsigned lane = ((insn >> 10) & 2) | ((insn >> 21) & 1);
        unsigned lanes = insn & (1u << 28) ? 1 : vector_bytes/4;
        float b, result[4] = {0};
        memcpy(&b,cpu->v[get_rm(insn)] + lane*4,4);
        for (unsigned i = 0; i < lanes; ++i) {
            float a;
            memcpy(&a,cpu->v[rn]+i*4,4);
            if (indexed_mla) {
                float addend;
                memcpy(&addend,cpu->v[rd]+i*4,4);
                result[i] = fmaf(a,b,addend);
            } else {
                result[i] = a*b;
            }
        }
        memcpy(cpu->v[rd],result,16);
        return 0;
    }
    u32 scalar_unary = insn & 0xffbffc00u;
    if (scalar_unary == 0x1e214000u || scalar_unary == 0x1e20c000u) { /* FNEG / FABS */
        unsigned bytes = (insn & (1u << 22)) ? 8 : 4;
        u64 bits = vector_lane(cpu->v[rn], 0, bytes);
        u64 sign = 1ULL << (bytes * 8 - 1);
        bits = scalar_unary == 0x1e214000u ? bits ^ sign : bits & ~sign;
        memset(cpu->v[rd], 0, 16);
        put_vector_lane(cpu->v[rd], 0, bytes, bits);
        return 0;
    }
    if ((insn & 0xbfbffc00u) == 0x2ea0f800u) { /* FNEG vector, .2S/.4S/.2D */
        bool double_precision = (insn & (1u << 22)) != 0;
        unsigned bytes = double_precision ? 8 : 4;
        if (double_precision && vector_bytes == 8) return -1;
        u8 result[16] = {0};
        memcpy(result,cpu->v[rn],vector_bytes);
        for (unsigned i = bytes-1; i < vector_bytes; i += bytes) result[i] ^= 0x80;
        memcpy(cpu->v[rd],result,sizeof(result));
        return 0;
    }
    u32 permutation = insn & 0xbf20fc00u;
    bool transpose = permutation == 0x0e002800u || permutation == 0x0e006800u;
    if (transpose || permutation == 0x0e003800u || permutation == 0x0e007800u) {
        unsigned bytes = 1u << ((insn >> 22) & 3);
        unsigned lanes = vector_bytes / bytes;
        if (lanes < 2) return -1;
        bool second = (insn & (1u << 14)) != 0;
        unsigned stride = transpose ? 2 : 1;
        unsigned start = second ? (transpose ? 1 : lanes / 2) : 0;
        u8 result[16] = {0};
        u32 rm = get_rm(insn);
        for (unsigned i = 0; i < lanes/2; ++i) {
            memcpy(result+2*i*bytes,cpu->v[rn]+(start+i*stride)*bytes,bytes);
            memcpy(result+(2*i+1)*bytes,cpu->v[rm]+(start+i*stride)*bytes,bytes);
        }
        memcpy(cpu->v[rd],result,sizeof(result));
        return 0;
    }
    if ((insn & 0xbf20fc00u) == 0x0e20cc00u) { /* Vector FMLA/FMLS. */
        u32 rm = get_rm(insn);
        bool subtract = (insn & (1u << 23)) != 0;
        if (insn & (1u << 22)) {
            if (vector_bytes == 8) return -1;
            double lhs[2], rhs[2], accum[2];
            memcpy(lhs,cpu->v[rn],16); memcpy(rhs,cpu->v[rm],16); memcpy(accum,cpu->v[rd],16);
            for (unsigned i = 0; i < 2; ++i) accum[i] = fma(subtract ? -lhs[i] : lhs[i],rhs[i],accum[i]);
            memcpy(cpu->v[rd],accum,16);
        } else {
            float lhs[4], rhs[4], accum[4] = {0};
            memcpy(lhs,cpu->v[rn],vector_bytes); memcpy(rhs,cpu->v[rm],vector_bytes);
            memcpy(accum,cpu->v[rd],vector_bytes);
            for (unsigned i = 0; i < vector_bytes/4; ++i)
                accum[i] = fmaf(subtract ? -lhs[i] : lhs[i],rhs[i],accum[i]);
            memcpy(cpu->v[rd],accum,16);
        }
        return 0;
    }
    /* ADD, SUB and MUL wrap independently within each integer lane. */
    u32 integer_op = insn & 0xbf20fc00u;
    if (integer_op == 0x0e200c00u) { /* SQADD */
        unsigned bytes = 1u << ((insn >> 22) & 3);
        if (bytes == 8 && vector_bytes == 8) return -1;
        u8 result[16] = {0};
        for (unsigned i = 0; i < vector_bytes / bytes; ++i) {
            __int128_t a = signed_vector_lane(cpu->v[rn], i, bytes);
            s64 b = signed_vector_lane(cpu->v[get_rm(insn)], i, bytes);
            put_vector_lane(result, i, bytes, signed_vector_saturate(cpu,a+b,bytes));
        }
        memcpy(cpu->v[rd], result, sizeof(result));
        return 0;
    }
    if ((insn & 0xbfe08400u) == 0x2e000000u) { /* EXT */
        unsigned offset = (insn >> 11) & 15;
        if (offset >= vector_bytes) return -1;
        u8 result[16] = {0};
        memcpy(result, cpu->v[rn]+offset, vector_bytes-offset);
        memcpy(result+vector_bytes-offset, cpu->v[get_rm(insn)], offset);
        memcpy(cpu->v[rd], result, sizeof(result));
        return 0;
    }
    if ((insn & 0xbf3ffc00u) == 0x0e31b800u) { /* ADDV */
        unsigned bytes = 1u << ((insn >> 22) & 3);
        if (bytes == 8 || (bytes == 4 && vector_bytes == 8)) return -1;
        u64 sum = 0;
        for (unsigned i = 0; i < vector_bytes / bytes; ++i)
            sum += vector_lane(cpu->v[rn], i, bytes);
        memset(cpu->v[rd], 0, 16);
        put_vector_lane(cpu->v[rd], 0, bytes, sum);
        return 0;
    }
    if (integer_op == 0x0e20c000u) { /* SMULL / SMULL2 with vector operands */
        unsigned bytes = 1u << ((insn >> 22) & 3);
        if (bytes == 8) return -1;
        unsigned lanes = 8 / bytes, start = vector_bytes == 16 ? lanes : 0;
        u8 result[16];
        for (unsigned i = 0; i < lanes; ++i) {
            s64 a = signed_vector_lane(cpu->v[rn], start+i, bytes);
            s64 b = signed_vector_lane(cpu->v[get_rm(insn)], start+i, bytes);
            put_vector_lane(result, i, 2*bytes, (u64)(a*b));
        }
        memcpy(cpu->v[rd], result, sizeof(result));
        return 0;
    }
    if (integer_op == 0x0e208400u || integer_op == 0x2e208400u || integer_op == 0x0e209c00u) {
        unsigned bytes = 1u << ((insn >> 22) & 3);
        if (bytes == 8 && (vector_bytes == 8 || integer_op == 0x0e209c00u)) return -1;
        u8 result[16] = {0};
        for (unsigned i = 0; i < vector_bytes / bytes; ++i) {
            u64 a = vector_lane(cpu->v[rn], i, bytes);
            u64 b = vector_lane(cpu->v[get_rm(insn)], i, bytes);
            u64 value = integer_op == 0x0e208400u ? a + b :
                        integer_op == 0x2e208400u ? a - b : a * b;
            put_vector_lane(result, i, bytes, value);
        }
        memcpy(cpu->v[rd], result, sizeof(result));
        return 0;
    }
    if (vector_op == 0x0ea01c00u || vector_op == 0x0e201c00u ||
        vector_op == 0x2ea03c00u || vector_op == 0x2ea06400u) {
        u32 rm = get_rm(insn);
        u8 result[16] = {0};
        if (vector_op == 0x0ea01c00u) {
            for (unsigned i = 0; i < vector_bytes; ++i)
                result[i] = cpu->v[rn][i] | cpu->v[rm][i];
        } else if (vector_op == 0x0e201c00u) {
            for (unsigned i = 0; i < vector_bytes; ++i)
                result[i] = cpu->v[rn][i] & cpu->v[rm][i];
        } else {
            for (unsigned i = 0; i < vector_bytes; i += 4) {
                u32 a, b, value;
                memcpy(&a, cpu->v[rn] + i, 4);
                memcpy(&b, cpu->v[rm] + i, 4);
                if (vector_op == 0x2ea03c00u) value = a >= b ? UINT32_MAX : 0;
                else value = a > b ? a : b;
                memcpy(result + i, &value, 4);
            }
        }
        memcpy(cpu->v[rd], result, sizeof(result));
        return 0;
    }
    if (vector_op == 0x0e20d400u || vector_op == 0x0ea0d400u) {
        u32 rm = get_rm(insn);
        float result[4] = {0};
        for (unsigned i = 0; i < vector_bytes/4; ++i) {
            float a,b;
            memcpy(&a,cpu->v[rn]+i*4,4);
            memcpy(&b,cpu->v[rm]+i*4,4);
            result[i] = vector_op == 0x0e20d400u ? a+b : a-b;
        }
        memcpy(cpu->v[rd],result,16);
        return 0;
    }
    if (vector_op == 0x0ea06c00u || vector_op == 0x2ea06c00u ||
        vector_op == 0x2ea08800u || vector_op == 0x2ea09800u || vector_op == 0x0f205400u) {
        u32 rm = get_rm(insn), result[4] = {0};
        for (unsigned i = 0; i < vector_bytes/4; ++i) {
            u32 a, b;
            memcpy(&a,cpu->v[rn]+i*4,4);
            memcpy(&b,cpu->v[rm]+i*4,4);
            if (vector_op == 0x0ea06c00u) result[i] = (s32)a < (s32)b ? a : b;
            else if (vector_op == 0x2ea06c00u) result[i] = a < b ? a : b;
            else if (vector_op == 0x2ea08800u) result[i] = (s32)a >= 0 ? UINT32_MAX : 0;
            else if (vector_op == 0x2ea09800u) result[i] = (s32)a <= 0 ? UINT32_MAX : 0;
            else result[i] = a << ((insn >> 16) & 31);
        }
        memcpy(cpu->v[rd],result,16);
        return 0;
    }
    /* MOVI with an eight-bit mask expanded to eight byte lanes. */
    if ((insn & 0xbff8fc00u) == 0x2f00e400u) {
        unsigned imm = ((insn >> 11) & 0xe0) | ((insn >> 5) & 31);
        memset(cpu->v[rd],0,16);
        for (unsigned i = 0; i < vector_bytes; ++i)
            cpu->v[rd][i] = (imm & (1u << (i%8))) ? 0xff : 0;
        return 0;
    }
    /* MOVI/MVNI with an immediate shifted by 0, 8, 16, or 24 bits. */
    if ((insn & 0x9ff89c00u) == 0x0f000400u) {
        u32 value = ((insn >> 11) & 0xe0) | ((insn >> 5) & 31);
        value <<= 8 * ((insn >> 13) & 3);
        if (insn & (1u << 29)) value = ~value;
        memset(cpu->v[rd], 0, 16);
        for (unsigned i = 0; i < vector_bytes; i += 4)
            memcpy(cpu->v[rd] + i, &value, 4);
        return 0;
    }
    /* MOVI and MVNI with halfword or byte lanes. */
    bool immediate_half = (insn & 0x9ff8dc00u) == 0x0f008400u;
    if (immediate_half || (insn & 0xbff8fc00u) == 0x0f00e400u) {
        unsigned bytes = immediate_half ? 2 : 1;
        u32 value = ((insn >> 11) & 0xe0) | ((insn >> 5) & 31);
        if (immediate_half && (insn & (1u << 13))) value <<= 8;
        if (insn & (1u << 29)) value = ~value;
        memset(cpu->v[rd], 0, 16);
        for (unsigned i = 0; i < vector_bytes / bytes; ++i)
            put_vector_lane(cpu->v[rd], i, bytes, value);
        return 0;
    }
    /* SMULL, SMLAL and SMLSL, including their upper-half indexed variants. */
    u32 long_op = insn & 0xbf00f400u;
    if (long_op == 0x0f00d000u) { /* SQRDMULH by element */
        unsigned size = (insn >> 22) & 3;
        if (size != 1 && size != 2) return -1;
        unsigned bytes = 1u << size;
        unsigned lane = ((insn >> 10) & 2) | ((insn >> 21) & 1);
        unsigned rm = get_rm(insn);
        if (size == 1) {
            lane = (lane << 1) | (rm >> 4);
            rm &= 15;
        }
        s64 b = signed_vector_lane(cpu->v[rm], lane, bytes);
        unsigned shift = bytes*8-1;
        u8 result[16] = {0};
        for (unsigned i = 0; i < vector_bytes / bytes; ++i) {
            s64 a = signed_vector_lane(cpu->v[rn], i, bytes);
            s64 rounded = (a*b + (1LL << (shift-1))) >> shift;
            put_vector_lane(result, i, bytes, signed_vector_saturate(cpu,rounded,bytes));
        }
        memcpy(cpu->v[rd], result, sizeof(result));
        return 0;
    }
    if (long_op == 0x0f00a000u || long_op == 0x0f002000u || long_op == 0x0f006000u) {
        unsigned size = (insn >> 22) & 3;
        if (size != 1 && size != 2) return -1;
        unsigned bytes = 1u << size, lanes = 8 / bytes;
        unsigned source_start = vector_bytes == 16 ? lanes : 0;
        unsigned lane = ((insn >> 10) & 2) | ((insn >> 21) & 1);
        unsigned rm = get_rm(insn);
        if (size == 1) {
            lane = (lane << 1) | (rm >> 4);
            rm &= 15;
        }
        s64 multiplier = signed_vector_lane(cpu->v[rm], lane, bytes);
        u8 result[16];
        for (unsigned i = 0; i < lanes; ++i) {
            u64 product = (u64)(signed_vector_lane(cpu->v[rn], source_start+i, bytes) * multiplier);
            if (long_op != 0x0f00a000u) {
                u64 accumulator = vector_lane(cpu->v[rd], i, 2*bytes);
                product = long_op == 0x0f002000u ? accumulator + product : accumulator - product;
            }
            put_vector_lane(result, i, 2*bytes, product);
        }
        memcpy(cpu->v[rd], result, sizeof(result));
        return 0;
    }
    if (integer_op == 0x2e201000u) { /* UADDW / UADDW2 */
        unsigned bytes = 1u << ((insn >> 22) & 3);
        if (bytes == 8) return -1;
        unsigned lanes = 8 / bytes, start = vector_bytes == 16 ? lanes : 0;
        u8 result[16];
        for (unsigned i = 0; i < lanes; ++i) {
            u64 a = vector_lane(cpu->v[rn], i, 2*bytes);
            u64 b = vector_lane(cpu->v[get_rm(insn)], start+i, bytes);
            put_vector_lane(result, i, 2*bytes, a+b);
        }
        memcpy(cpu->v[rd], result, sizeof(result));
        return 0;
    }
    u32 shift_op = insn & 0xbf80fc00u;
    if (shift_op == 0x0f00a400u || shift_op == 0x0f008c00u ||
        shift_op == 0x0f002400u || shift_op == 0x0f000400u) {
        unsigned immediate = (insn >> 16) & 127;
        if (immediate < 8) return -1;
        unsigned bits = 1u << (31 - __builtin_clz(immediate));
        unsigned bytes = bits / 8;
        u8 result[16] = {0};
        if (shift_op == 0x0f00a400u) { /* SSHLL / SSHLL2 */
            if (bits == 64) return -1;
            unsigned lanes = 8 / bytes;
            unsigned start = vector_bytes == 16 ? lanes : 0;
            for (unsigned i = 0; i < lanes; ++i) {
                u64 value = (u64)signed_vector_lane(cpu->v[rn], start+i, bytes);
                put_vector_lane(result, i, 2*bytes, value << (immediate-bits));
            }
        } else {
            unsigned shift = 2*bits-immediate;
            if (shift_op == 0x0f008c00u) { /* RSHRN / RSHRN2 */
                if (bits == 64) return -1;
                unsigned start = vector_bytes == 16 ? 8 / bytes : 0;
                if (start) memcpy(result, cpu->v[rd], 8);
                for (unsigned i = 0; i < 8 / bytes; ++i) {
                    u64 value = vector_lane(cpu->v[rn], i, 2*bytes);
                    put_vector_lane(result, start+i, bytes, (value >> shift) + ((value >> (shift-1)) & 1));
                }
            } else { /* SSHR / SRSHR */
                if (bytes == 8 && vector_bytes == 8) return -1;
                for (unsigned i = 0; i < vector_bytes / bytes; ++i) {
                    s64 value = signed_vector_lane(cpu->v[rn], i, bytes);
                    s64 shifted = shift == 64 ? -(value < 0) : value >> shift;
                    if (shift_op == 0x0f002400u) shifted += (s64)(((u64)value >> (shift-1)) & 1);
                    put_vector_lane(result, i, bytes, shifted);
                }
            }
        }
        memcpy(cpu->v[rd], result, sizeof(result));
        return 0;
    }
    if ((insn & 0xbf3ffc00u) == 0x2e212800u) { /* SQXTUN / SQXTUN2 */
        unsigned bytes = 1u << ((insn >> 22) & 3);
        if (bytes == 8) return -1;
        unsigned lanes = 8 / bytes, start = vector_bytes == 16 ? lanes : 0;
        s64 max = (1ULL << (8*bytes)) - 1;
        u8 result[16] = {0};
        if (start) memcpy(result, cpu->v[rd], 8);
        for (unsigned i = 0; i < lanes; ++i) {
            s64 value = signed_vector_lane(cpu->v[rn], i, 2*bytes);
            if (value < 0 || value > max) cpu->fpsr |= 1u << 27;
            put_vector_lane(result, start+i, bytes, value < 0 ? 0 : value > max ? max : value);
        }
        memcpy(cpu->v[rd], result, sizeof(result));
        return 0;
    }
    /* SQRSHRN/SQRSHRN2 from 64-bit signed lanes to 32-bit signed lanes. */
    if ((insn & 0xbfa0fc00u) == 0x0f209c00u) {
        unsigned shift = 64 - ((insn >> 16) & 63);
        bool high = (insn >> 30) & 1;
        s64 source[2];
        s32 narrow[2];
        memcpy(source, cpu->v[rn], sizeof(source));
        for (unsigned i = 0; i < 2; ++i) {
            s64 rounded = (source[i] >> shift) + (s64)(((u64)source[i] >> (shift-1)) & 1);
            if (rounded > INT32_MAX) { rounded = INT32_MAX; cpu->fpsr |= 1u << 27; }
            if (rounded < INT32_MIN) { rounded = INT32_MIN; cpu->fpsr |= 1u << 27; }
            narrow[i] = (s32)rounded;
        }
        if (!high) memset(cpu->v[rd], 0, 16);
        memcpy(cpu->v[rd] + (high ? 8 : 0), narrow, sizeof(narrow));
        return 0;
    }
    /* FCVTZU from a single-precision source to a 32- or 64-bit unsigned integer. */
    u32 conversion = insn & 0xfffffc00u;
    if (conversion == 0x5ea1b800u) { /* FCVTZS Sd, Sn */
        float value;
        s32 integer;
        memcpy(&value, cpu->v[rn], sizeof(value));
        if (isnan(value) || value >= 0x1p31f || value < -0x1p31f) {
            integer = isnan(value) ? 0 : value > 0 ? INT32_MAX : INT32_MIN;
            cpu->fpsr |= 1; /* Invalid operation */
        } else {
            integer = (s32)value;
            if (truncf(value) != value) cpu->fpsr |= 1u << 4; /* Inexact */
        }
        memset(cpu->v[rd], 0, sizeof(cpu->v[rd]));
        memcpy(cpu->v[rd], &integer, sizeof(integer));
        return 0;
    }
    if (conversion == 0x1e300000u || conversion == 0x1e280000u) {
        float value;
        memcpy(&value,cpu->v[rn],4);
        float rounded = conversion == 0x1e300000u ? floorf(value) : ceilf(value);
        s32 result = isnan(rounded) ? 0 : rounded >= 0x1p31f ? INT32_MAX :
                     rounded <= -0x1p31f ? INT32_MIN : (s32)rounded;
        if (rd < 31) cpu->x[rd] = (u32)result;
        return 0;
    }
    if (conversion == 0x7ea1b800u || conversion == 0x9e390000u) {
        float value;
        memcpy(&value, cpu->v[rn], 4);
        if (conversion == 0x7ea1b800u) {
            u32 result = !(value > 0) ? 0 : value >= 0x1p32f ? UINT32_MAX : (u32)value;
            memset(cpu->v[rd], 0, 16);
            memcpy(cpu->v[rd], &result, 4);
        } else if (rd < 31) {
            cpu->x[rd] = !(value > 0) ? 0 : value >= 0x1p64f ? UINT64_MAX : (u64)value;
        }
        return 0;
    }
    /* Common fixed-width SIMD operations used by NVN initialization. */
    bool fixed_fcvtzs = (insn & 0xffff8000u) == 0x1e188000u;
    if (conversion == 0x1e380000u || fixed_fcvtzs) { /* FCVTZS Wd, Sn{, #fbits} */
        float value;
        memcpy(&value,cpu->v[rn],sizeof(value));
        double scaled = fixed_fcvtzs ? ldexp(value,64-((insn >> 10) & 63)) : value;
        double rounded = trunc(scaled);
        s32 result;
        if (isnan(rounded) || rounded > INT32_MAX || rounded < INT32_MIN) {
            result = isnan(rounded) ? 0 : rounded > 0 ? INT32_MAX : INT32_MIN;
            cpu->fpsr |= 1;
        } else {
            result = (s32)rounded;
            if (rounded != scaled) cpu->fpsr |= 1u << 4;
        }
        if (rd < 31) cpu->x[rd] = (u32)result;
        return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e620000u) {
        double value=(double)(s32)reg_read_zr(cpu,rn);
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&value,8); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x9e660000u) {
        u64 value; memcpy(&value,cpu->v[rn],8); if (rd<31) cpu->x[rd]=value; return 0;
    }
    if ((insn & 0xffe01fe0u) == 0x1e601000u) {
        u64 imm=(insn>>13)&255, b=(imm>>6)&1;
        u64 exp=((b^1)<<10) | (b ? 0x3fc : 0) | ((imm>>4)&3);
        u64 bits=((imm>>7)<<63)|(exp<<52)|((imm&15)<<48);
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&bits,8); return 0;
    }
    if ((insn & 0xffe0fc00u) == 0x1e602800u || (insn & 0xffe0fc00u) == 0x1e603800u) {
        double a,b; memcpy(&a,cpu->v[rn],8); memcpy(&b,cpu->v[get_rm(insn)],8);
        double value=(insn & 0x1000) ? a-b : a+b;
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&value,8); return 0;
    }
    if ((insn & 0xffe0fc00u) == 0x1e601800u) {
        double a,b; memcpy(&a,cpu->v[rn],8); memcpy(&b,cpu->v[get_rm(insn)],8); a/=b;
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&a,8); return 0;
    }
    if ((insn & 0xffe00c00u) == 0x1e600c00u) {
        u32 selected=cond_holds(cpu,(insn>>12)&15) ? rn : get_rm(insn);
        u64 value; memcpy(&value,cpu->v[selected],8); memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&value,8); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x5e21d800u) {
        s32 value; memcpy(&value,cpu->v[rn],4); float result=(float)value;
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&result,4); return 0;
    }
    if ((insn & 0xffe00c10u) == 0x1e200400u) {
        bool compare=cond_holds(cpu,(insn>>12)&15);
        float a,b; memcpy(&a,cpu->v[rn],4); memcpy(&b,cpu->v[get_rm(insn)],4);
        cpu->pstate &= ~(PSTATE_N|PSTATE_Z|PSTATE_C|PSTATE_V);
        if (!compare) cpu->pstate |= (insn&15u)<<28;
        else if (isnan(a)||isnan(b)) cpu->pstate |= PSTATE_C|PSTATE_V;
        else if (a==b) cpu->pstate |= PSTATE_Z|PSTATE_C;
        else if (a<b) cpu->pstate |= PSTATE_N;
        else cpu->pstate |= PSTATE_C;
        return 0;
    }
    /* SCVTF/UCVTF with a 32-bit fixed-point source. */
    if ((insn & 0xfffe0000u) == 0x1e020000u) {
        u32 scale=(insn>>10)&63;
        if (scale<32) return -1;
        u32 source = (u32)reg_read_zr(cpu,rn);
        float number = insn & (1u << 16) ? (float)source : (float)(s32)source;
        float value = ldexpf(number, -(int)(64-scale));
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&value,4); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e21c000u) {
        float value; memcpy(&value,cpu->v[rn],4); value=sqrtf(value);
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&value,4); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x9e230000u) {
        float value=(float)reg_read_zr(cpu,rn);
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&value,4); return 0;
    }
    if ((insn & 0xffe0fc00u) == 0x4e001c00u) {
        u32 imm=(insn>>16)&31;
        if ((imm&7)!=4) return -1;
        u32 value=(u32)reg_read_zr(cpu,rn); memcpy(cpu->v[rd]+(imm>>3)*4,&value,4); return 0;
    }
    if (vector_op == 0x2ea04400u) {
        u8 result[16]={0}; u32 rm=get_rm(insn);
        for(unsigned i=0;i<vector_bytes/4;i++) {
            u32 value; memcpy(&value,cpu->v[rn]+4*i,4); s8 shift=(s8)cpu->v[rm][4*i];
            value = shift>=32 || shift<=-32 ? 0 : shift>=0 ? value<<shift : value>>(-shift);
            memcpy(result+4*i,&value,4);
        }
        memcpy(cpu->v[rd],result,16); return 0;
    }
    if ((insn & 0xffe0fc00u) == 0x2ea01c00u) {
        u8 result[16]={0}; u32 rm=get_rm(insn);
        for(int i=0;i<8;i++) result[i]=(cpu->v[rd][i]&~cpu->v[rm][i])|(cpu->v[rn][i]&cpu->v[rm][i]);
        memcpy(cpu->v[rd],result,16); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x0ea00800u) {
        u8 result[16]={0}; memcpy(result,cpu->v[rn]+4,4); memcpy(result+4,cpu->v[rn],4);
        memcpy(cpu->v[rd],result,16); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e220000u) {
        float value=(float)(s32)reg_read_zr(cpu,rn);
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&value,4); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e604000u) {
        u64 value; memcpy(&value,cpu->v[rn],8); memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&value,8); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e664000u) {
        double value; memcpy(&value,cpu->v[rn],8); value=round(value);
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&value,8); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e24c000u) { /* FRINTP Sd, Sn */
        float value;
        memcpy(&value,cpu->v[rn],4);
        value = ceilf(value);
        memset(cpu->v[rd],0,16);
        memcpy(cpu->v[rd],&value,4);
        return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e624000u) {
        double value; memcpy(&value,cpu->v[rn],8); float result=(float)value;
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&result,4); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x9e780000u) {
        double value; memcpy(&value,cpu->v[rn],8); double x=trunc(value);
        s64 result=isnan(x)?0:x>=0x1p63?INT64_MAX:x<=-0x1p63?INT64_MIN:(s64)x;
        if(rd<31) cpu->x[rd]=(u64)result; return 0;
    }
    if ((insn & 0xffe0fc00u) == 0x1e600800u) {
        double a,b; memcpy(&a,cpu->v[rn],8); memcpy(&b,cpu->v[get_rm(insn)],8); a*=b;
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&a,8); return 0;
    }
    if ((insn & 0xffc00000u) == 0x1f400000u) {
        double a,b,c,result; memcpy(&a,cpu->v[rn],8); memcpy(&b,cpu->v[get_rm(insn)],8); memcpy(&c,cpu->v[(insn>>10)&31],8);
        if (insn & 0x200000) { a=-a; c=-c; }
        if (insn & 0x8000) a=-a;
        result=fma(a,b,c);
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&result,8); return 0;
    }
    if ((insn & 0xffe0fc00u) == 0x1e208800u) {
        float a,b; memcpy(&a,cpu->v[rn],4); memcpy(&b,cpu->v[get_rm(insn)],4); a=-(a*b);
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&a,4); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x0e205800u) {
        u8 temp[16]={0}; for (int i=0;i<8;i++) temp[i]=(u8)__builtin_popcount(cpu->v[rn][i]);
        memcpy(cpu->v[rd],temp,16); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x0e31b800u) {
        u32 sum=0; for (int i=0;i<8;i++) sum+=cpu->v[rn][i];
        memset(cpu->v[rd],0,16); cpu->v[rd][0]=(u8)sum; return 0;
    }
    if ((insn & 0xfffffc00u) == 0x4e040400u) {
        u32 lane; memcpy(&lane,cpu->v[rn],4); for (int i=0;i<4;i++) memcpy(cpu->v[rd]+i*4,&lane,4); return 0;
    }
    if ((insn & 0xffe0fc00u) == 0x6e20e400u) {
        u8 result[16]; u32 rm=get_rm(insn);
        for (int i=0;i<4;i++) { float a,b; u32 mask; memcpy(&a,cpu->v[rn]+i*4,4); memcpy(&b,cpu->v[rm]+i*4,4); mask=a>=b ? UINT32_MAX : 0; memcpy(result+i*4,&mask,4); }
        memcpy(cpu->v[rd],result,16); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x6eb0a800u) {
        u32 best=0; for (int i=0;i<4;i++) { u32 x; memcpy(&x,cpu->v[rn]+4*i,4); if(x>best)best=x; }
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&best,4); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x0e612800u) {
        u8 tmp[16]={0}; for (int i=0;i<4;i++) { u32 v; u16 w; memcpy(&v,cpu->v[rn]+4*i,4); w=(u16)v; memcpy(tmp+2*i,&w,2); }
        memcpy(cpu->v[rd],tmp,16); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x0f1f5400u) {
        u8 tmp[16]={0}; for (int i=0;i<4;i++) { u16 v; memcpy(&v,cpu->v[rn]+2*i,2); v=(u16)(v<<15); memcpy(tmp+2*i,&v,2); }
        memcpy(cpu->v[rd],tmp,16); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x0e60a800u) {
        u8 tmp[16]={0}; for (int i=0;i<4;i++) { s16 v; u16 mask; memcpy(&v,cpu->v[rn]+2*i,2); mask=v<0 ? UINT16_MAX : 0; memcpy(tmp+2*i,&mask,2); }
        memcpy(cpu->v[rd],tmp,16); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x2e70a800u) {
        u16 best=0; for (int i=0;i<4;i++) {u16 v; memcpy(&v,cpu->v[rn]+2*i,2); if(v>best)best=v;}
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&best,2); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e22c000u) {
        float v; double result; memcpy(&v,cpu->v[rn],4); result=(double)v;
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&result,8); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e19e000u) {
        float v; memcpy(&v,cpu->v[rn],4); double x=trunc((double)v*256.0);
        u32 result = isnan(x) || x<=0 ? 0 : x>=4294967295.0 ? UINT32_MAX : (u32)x;
        if(rd<31) cpu->x[rd]=result; return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e390000u) {
        float value; memcpy(&value, cpu->v[rn], 4);
        double x = trunc((double)value);
        u32 result = isnan(x) || x <= 0 ? 0 : x >= 4294967295.0 ? UINT32_MAX : (u32)x;
        if (rd < 31) cpu->x[rd] = result;
        return 0;
    }
    if ((insn & 0xfffffc00u) == 0x9e220000u) {
        float result = (float)(s64)reg_read_zr(cpu, rn);
        memset(cpu->v[rd], 0, 16); memcpy(cpu->v[rd], &result, 4); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x9e380000u) {
        float value; memcpy(&value, cpu->v[rn], 4);
        double x = trunc((double)value);
        s64 result = isnan(x) ? 0 : x >= 0x1p63 ? INT64_MAX : x <= -0x1p63 ? INT64_MIN : (s64)x;
        if (rd < 31) cpu->x[rd] = (u64)result;
        return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e58e000u) {
        double v; memcpy(&v,cpu->v[rn],8); double x=trunc(v*256.0);
        s32 result = isnan(x) ? 0 : x>=2147483647.0 ? INT32_MAX : x<=-2147483648.0 ? INT32_MIN : (s32)x;
        if(rd<31) cpu->x[rd]=(u32)result; return 0;
    }
    /* Scalar floating-point operations used by graphics initialization. */
    u32 fp_op = insn & 0xffe0fc00u;
    if (fp_op == 0x7ea0d400u) {
        float a,b;
        memcpy(&a,cpu->v[rn],4);
        memcpy(&b,cpu->v[get_rm(insn)],4);
        float result = fabsf(a-b);
        memset(cpu->v[rd],0,16);
        memcpy(cpu->v[rd],&result,4);
        return 0;
    }
    if (fp_op == 0x1e202800u || fp_op == 0x1e203800u || fp_op == 0x1e200800u || fp_op == 0x1e201800u || fp_op == 0x1e206800u || fp_op == 0x1e207800u) {
        float a, b, value; u32 rm=get_rm(insn);
        memcpy(&a,cpu->v[rn],4); memcpy(&b,cpu->v[rm],4);
        if (fp_op == 0x1e202800u) value=a+b;
        else if (fp_op == 0x1e203800u) value=a-b;
        else if (fp_op == 0x1e200800u) value=a*b;
        else if (fp_op == 0x1e201800u) value=a/b;
        else if (fp_op == 0x1e206800u) value=fmaxf(a,b);
        else value=fminf(a,b);
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&value,4); return 0;
    }
    if ((insn & 0xffe0fc00u) == 0x1e202000u && (insn & 7) == 0) {
        float a,b; memcpy(&a,cpu->v[rn],4);
        if (insn & 8) b=0.0f; else memcpy(&b,cpu->v[get_rm(insn)],4);
        cpu->pstate &= ~(PSTATE_N|PSTATE_Z|PSTATE_C|PSTATE_V);
        if (isnan(a) || isnan(b)) cpu->pstate |= PSTATE_C|PSTATE_V;
        else if (a==b) cpu->pstate |= PSTATE_Z|PSTATE_C;
        else if (a<b) cpu->pstate |= PSTATE_N;
        else cpu->pstate |= PSTATE_C;
        return 0;
    }
    if ((insn & 0xffe00c00u) == 0x1e200c00u) {
        u32 selected=cond_holds(cpu,(insn>>12)&15) ? rn : get_rm(insn);
        u32 value; memcpy(&value,cpu->v[selected],4); memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&value,4); return 0;
    }
    if ((insn & 0xffc00000u) == 0x1f000000u) {
        float a,b,c,value; memcpy(&a,cpu->v[rn],4); memcpy(&b,cpu->v[get_rm(insn)],4); memcpy(&c,cpu->v[(insn>>10)&31],4);
        if (insn & 0x200000) { a=-a; c=-c; }
        if (insn & 0x8000) a=-a;
        value=fmaf(a,b,c); memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&value,4); return 0;
    }
    if ((insn & 0xffe01fe0u) == 0x1e201000u) {
        u32 imm=(insn>>13)&255, b=(imm>>6)&1;
        u32 exp=((b^1)<<7) | (b ? 0x7c : 0) | ((imm>>4)&3);
        u32 bits=((imm>>7)<<31)|(exp<<23)|((imm&15)<<19);
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&bits,4); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e270000u || (insn & 0xfffffc00u) == 0x1e230000u) {
        u32 bits=(u32)reg_read_zr(cpu,rn);
        if ((insn & 0xfffffc00u)==0x1e230000u) { float f=(float)bits; memcpy(&bits,&f,4); }
        memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&bits,4); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e260000u) {
        u32 bits; memcpy(&bits,cpu->v[rn],4); if (rd<31) cpu->x[rd]=bits; return 0;
    }
    if ((insn & 0xfffffc00u) == 0x9e670000u) {
        u64 bits=reg_read_zr(cpu,rn); memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&bits,8); return 0;
    }
    if ((insn & 0xfffffc00u) == 0x1e204000u) {
        u32 bits; memcpy(&bits,cpu->v[rn],4); memset(cpu->v[rd],0,16); memcpy(cpu->v[rd],&bits,4); return 0;
    }
    /* UCVTF Sd, Sn: convert the low unsigned vector lane to float. */
    if ((insn & 0xfffffc00u) == 0x7e21d800u) {
        u32 value; float converted;
        memcpy(&value, cpu->v[rn], sizeof(value));
        converted = (float)value;
        memset(cpu->v[rd], 0, sizeof(cpu->v[rd]));
        memcpy(cpu->v[rd], &converted, sizeof(converted));
        return 0;
    }
    if ((insn & 0xFFFFFC00) == 0x4E284800) {
        u8 state[16];
        for (int column = 0; column < 4; column++) {
            for (int row = 0; row < 4; row++) {
                int source = 4 * ((column + row) & 3) + row;
                state[4 * column + row] = aes_sub_byte(cpu->v[rd][source] ^ cpu->v[rn][source]);
            }
        }
        memcpy(cpu->v[rd], state, sizeof(state));
        return 0;
    }
    if ((insn & 0xFFFFFC00) == 0x4E286800) {
        u8 state[16];
        for (int column = 0; column < 4; column++) {
            u8 *a = &cpu->v[rn][4 * column];
            state[4 * column] = aes_multiply(a[0], 2) ^ aes_multiply(a[1], 3) ^ a[2] ^ a[3];
            state[4 * column + 1] = a[0] ^ aes_multiply(a[1], 2) ^ aes_multiply(a[2], 3) ^ a[3];
            state[4 * column + 2] = a[0] ^ a[1] ^ aes_multiply(a[2], 2) ^ aes_multiply(a[3], 3);
            state[4 * column + 3] = aes_multiply(a[0], 3) ^ a[1] ^ a[2] ^ aes_multiply(a[3], 2);
        }
        memcpy(cpu->v[rd], state, sizeof(state));
        return 0;
    }
    if ((insn & 0xFFE0FC00) == 0x6E201C00) {
        u32 rm = get_rm(insn);
        for (int i = 0; i < 16; i++) cpu->v[rd][i] = cpu->v[rn][i] ^ cpu->v[rm][i];
        return 0;
    }
    return -1;
}

static void simd_transfer(Arm64Cpu *cpu, u32 rt, u64 va, u32 bytes, bool load) {
    if (load) memset(cpu->v[rt], 0, sizeof(cpu->v[rt]));
    for (u32 i = 0; i < bytes; i++) {
        u64 addr = xlat(cpu, va + i);
        if (load) cpu->v[rt][i] = mem_read8(&g_bus, addr);
        else mem_write8(&g_bus, addr, cpu->v[rt][i]);
    }
}

static void load_store_reg(Arm64Cpu *cpu, u64 va, u32 rt, u32 size, u32 opc) {
    u64 addr = xlat(cpu, va);
    u32 bytes = 1u << size;
    bool spans_pages = cpu->mmu_enabled && (va & 0xFFF) + bytes > 0x1000;
    if (opc == 0) {
        u64 val = reg_read_zr(cpu, rt);
        if (spans_pages) {
            for (u32 i = 0; i < bytes; i++)
                mem_write8(&g_bus, xlat(cpu, va + i), (u8)(val >> (8 * i)));
            return;
        }
        switch (size) {
        case 0: mem_write8(&g_bus, addr, (u8)val); break;
        case 1: mem_write16(&g_bus, addr, (u16)val); break;
        case 2: mem_write32_fast(&g_bus, addr, (u32)val); break;
        case 3: mem_write64_fast(&g_bus, addr, val); break;
        }
        return;
    }

    u64 val = 0;
    if (spans_pages) {
        for (u32 i = 0; i < bytes; i++)
            val |= (u64)mem_read8(&g_bus, xlat(cpu, va + i)) << (8 * i);
    } else {
        switch (size) {
        case 0: val = mem_read8(&g_bus, addr); break;
        case 1: val = mem_read16(&g_bus, addr); break;
        case 2: val = mem_read32_fast(&g_bus, addr); break;
        case 3: val = mem_read64_fast(&g_bus, addr); break;
        }
    }
    if (opc >= 2) {
        switch (size) {
        case 0: val = (s64)(s8)val; break;
        case 1: val = (s64)(s16)val; break;
        case 2: val = (s64)(s32)val; break;
        }
        if (opc == 3) val = (u32)val;
    }
    if (rt < 31) cpu->x[rt] = val;
}

static int exec_load_store(Arm64Cpu *cpu, u32 insn) {
    u32 opc = (insn >> 22) & 3;

    /* LD1/ST1 of consecutive registers and interleaved LD2–LD4/ST2–ST4. */
    if ((insn & 0xbf200000u) == 0x0c000000u) {
        unsigned count;
        bool interleaved = false;
        switch ((insn >> 12) & 15) {
            case 7: count = 1; break;
            case 10: count = 2; break;
            case 6: count = 3; break;
            case 2: count = 4; break;
            case 8: count = 2; interleaved = true; break;
            case 4: count = 3; interleaved = true; break;
            case 0: count = 4; interleaved = true; break;
            default: return -1;
        }
        bool post = (insn >> 23) & 1;
        u32 rn = get_rn(insn), rm = get_rm(insn);
        if (!post && rm != 0) return -1;
        unsigned bytes = (insn & (1u << 30)) ? 16 : 8;
        bool load = (insn & (1u << 22)) != 0;
        u64 base = reg_read(cpu, rn);
        unsigned element_bytes = 1u << ((insn >> 10) & 3);
        for (unsigned i = 0; i < count; ++i) {
            unsigned reg = (get_rd(insn)+i) & 31;
            if (interleaved) {
                if (bytes == 8 && element_bytes == 8) return -1;
                if (load) memset(cpu->v[reg], 0, 16);
                for (unsigned j = 0; j < bytes; ++j) {
                    unsigned offset = ((j / element_bytes) * count + i) * element_bytes + j % element_bytes;
                    u64 addr = xlat(cpu, base+offset);
                    if (load) cpu->v[reg][j] = mem_read8(&g_bus, addr);
                    else mem_write8(&g_bus, addr, cpu->v[reg][j]);
                }
            } else {
                simd_transfer(cpu, reg, base + bytes*i, bytes, load);
            }
        }
        if (post) {
            u64 next = base + (rm == 31 ? bytes*count : cpu->x[rm]);
            if (rn == 31) cpu->sp = next;
            else cpu->x[rn] = next;
        }
        return 0;
    }

    /* LD1/ST1 of a single byte, halfword, word or doubleword lane. */
    if ((insn & 0xbf200000u) == 0x0d000000u) {
        bool post = (insn >> 23) & 1;
        u32 rn = get_rn(insn), rm = get_rm(insn);
        if (!post && rm != 0) return -1;
        unsigned encoding = (insn >> 10) & 7;
        unsigned size = (insn >> 14) & 3;
        if (size == 3 || (size == 1 && (encoding & 1)) ||
            (size == 2 && (encoding & 2))) return -1;
        if (size == 2 && (encoding & 1)) {
            if (encoding & 4) return -1;
            size = 3;
        }
        unsigned bytes = 1u << size;
        unsigned lane = ((insn >> 27) & 8) | encoding;
        u8 *element = cpu->v[get_rd(insn)] + (lane & ~(bytes - 1));
        bool load = (insn & (1u << 22)) != 0;
        u64 base = reg_read(cpu, rn);
        for (unsigned i = 0; i < bytes; i++) {
            u64 addr = xlat(cpu, base+i);
            if (load) element[i] = mem_read8(&g_bus, addr);
            else mem_write8(&g_bus, addr, element[i]);
        }
        if (post) {
            u64 next = base + (rm == 31 ? bytes : cpu->x[rm]);
            if (rn == 31) cpu->sp = next;
            else cpu->x[rn] = next;
        }
        return 0;
    }

    /* SIMD/FP pairs share the integer encoding but address vector registers. */
    if ((insn & 0x3e000000u) == 0x2c000000u) {
        u32 width = (insn >> 30) & 3;
        if (width == 3) return -1;
        u32 bytes = 4u << width;
        u32 mode = (insn >> 23) & 3;
        s64 imm7 = (insn >> 15) & 0x7F;
        if (imm7 & 0x40) imm7 -= 0x80;
        s64 offset = imm7 * bytes;
        u32 rn = get_rn(insn);
        u64 base = reg_read(cpu, rn);
        u64 va = mode == 1 ? base : base + offset;
        bool load = (insn >> 22) & 1;
        simd_transfer(cpu, get_rd(insn), va, bytes, load);
        simd_transfer(cpu, (insn >> 10) & 31, va + bytes, bytes, load);
        if (mode == 1 || mode == 3) {
            if (rn == 31) cpu->sp = base + offset;
            else cpu->x[rn] = base + offset;
        }
        return 0;
    }

    /* SIMD/FP single-register transfers: unsigned, unscaled and register offset. */
    if ((insn & 0x3b000000u) == 0x39000000u && (insn & 0x04000000u)) {
        u32 size = (insn >> 30) & 3;
        if ((opc & 2) && size != 0) return -1;
        u32 scale = (opc & 2) ? 4 : size;
        u64 va = reg_read(cpu, get_rn(insn)) + ((u64)((insn >> 10) & 0xfff) << scale);
        simd_transfer(cpu, get_rd(insn), va, 1u << scale, opc & 1);
        return 0;
    }
    if ((insn & 0x3b000000u) == 0x38000000u && (insn & 0x04000000u)) {
        u32 size = (insn >> 30) & 3;
        if ((opc & 2) && size != 0) return -1;
        u32 scale = (opc & 2) ? 4 : size;
        u32 mode = (insn >> 10) & 3, rn = get_rn(insn);
        u64 base = reg_read(cpu, rn), va;
        s64 offset;
        if (insn & 0x00200000u) {
            if (mode != 2 || !((insn >> 13) & 2)) return -1;
            offset = (s64)extend_reg(reg_read_zr(cpu, get_rm(insn)), (insn >> 13) & 7,
                                     (insn & 0x1000) ? scale : 0);
            va = base + offset;
        } else {
            offset = (insn >> 12) & 0x1ff;
            if (offset & 0x100) offset -= 0x200;
            va = mode == 1 ? base : base + offset;
        }
        simd_transfer(cpu, get_rd(insn), va, 1u << scale, opc & 1);
        if (!(insn & 0x00200000u) && (mode == 1 || mode == 3)) {
            if (rn == 31) cpu->sp = base + offset; else cpu->x[rn] = base + offset;
        }
        return 0;
    }
    if ((insn & 0x3f000000u) == 0x1c000000u) {
        u32 width = (insn >> 30) & 3;
        if (width == 3) return -1;
        s64 offset = (insn >> 5) & 0x7ffff;
        if (offset & 0x40000) offset -= 0x80000;
        simd_transfer(cpu, get_rd(insn), cpu->pc + offset * 4, 4u << width, true);
        return 0;
    }

    /* LDR/STR unsigned offset */
    if ((insn & 0x3B000000) == 0x39000000) {
        u32 size = (insn >> 30) & 3;
        if (size == 3 && opc == 2) return 0; /* Prefetch */
        if (size >= 2 && opc == 3) return -1;
        u32 imm12 = (insn >> 10) & 0xFFF;
        u32 rn = get_rn(insn);
        u32 rt = get_rd(insn);
        int scale = size;
        u64 offset = (u64)imm12 << scale;
        load_store_reg(cpu, reg_read(cpu, rn) + offset, rt, size, opc);
        return 0;
    }

    /* LDR/STR pre/post-index and unscaled */
    if ((insn & 0x3B200C00) == 0x38000000 || (insn & 0x3B200C00) == 0x38000400 ||
        (insn & 0x3B200C00) == 0x38000C00 || (insn & 0x3B200C00) == 0x38000800) {
        u32 size = (insn >> 30) & 3;
        if (size == 3 && opc == 2) return 0; /* Prefetch */
        if (size >= 2 && opc == 3) return -1;
        s64 imm9 = (s64)((insn >> 12) & 0x1FF);
        if (imm9 & 0x100) imm9 |= ~0x1FFLL;
        u32 idx_type = (insn >> 10) & 3;
        u32 rn = get_rn(insn);
        u32 rt = get_rd(insn);
        u64 base = reg_read(cpu, rn);
        u64 va;
        if (idx_type == 3) va = base + imm9;
        else if (idx_type == 1) va = base;
        else va = base + imm9;
        load_store_reg(cpu, va, rt, size, opc);
        if (idx_type == 3 || idx_type == 1) {
            u64 wb = base + imm9;
            if (rn == 31) cpu->sp = wb; else cpu->x[rn] = wb;
        }
        return 0;
    }

    /* LDR/STR register offset */
    if ((insn & 0x3B200C00) == 0x38200800) {
        u32 size = (insn >> 30) & 3;
        if (size == 3 && opc == 2) return 0; /* Prefetch */
        if (size >= 2 && opc == 3) return -1;
        u32 rn = get_rn(insn);
        u32 rt = get_rd(insn);
        u32 rm = get_rm(insn);
        u32 option = (insn >> 13) & 7;
        u32 S = (insn >> 12) & 1;
        if ((option & 2) == 0) return -1;
        u64 offset = extend_reg(reg_read_zr(cpu, rm), option, S ? size : 0);
        load_store_reg(cpu, reg_read(cpu, rn) + offset, rt, size, opc);
        return 0;
    }

    /* LDP/STP */
    if ((insn & 0x3A000000) == 0x28000000) {
        bool is_load = (insn >> 22) & 1;
        bool sf_ldp = (insn >> 31) & 1;
        s64 imm7 = (s64)((insn >> 15) & 0x7F);
        if (imm7 & 0x40) imm7 |= ~0x7FLL;
        u32 scale = sf_ldp ? 3 : 2;
        s64 offset = imm7 * (1 << scale);
        u32 rt2 = (insn >> 10) & 0x1F;
        u32 rn = get_rn(insn);
        u32 rt = get_rd(insn);
        u32 idx = (insn >> 23) & 7;
        u64 base = reg_read(cpu, rn);
        bool wback = (idx == 3) || (idx == 1);
        bool postindex = (idx == 1);
        u64 va = postindex ? base : base + offset;
        /* The second register may be on a different physical page. */
        load_store_reg(cpu, va, rt, scale, is_load);
        load_store_reg(cpu, va + (1u << scale), rt2, scale, is_load);
        if (wback) {
            u64 wb = base + offset;
            if (rn == 31) cpu->sp = wb; else cpu->x[rn] = wb;
        }
        return 0;
    }

    /* LDR literal (PC-relative) */
    if ((insn & 0x3B000000) == 0x18000000) {
        u32 rt = get_rd(insn);
        s64 imm19 = (s64)((insn >> 5) & 0x7FFFF) << 2;
        if (imm19 & (1LL << 20)) imm19 |= ~((1LL << 21) - 1);
        u64 addr = xlat(cpu, cpu->pc + imm19);
        bool is64 = (insn >> 30) & 1;
        u64 val = is64 ? mem_read64_fast(&g_bus, addr) : mem_read32_fast(&g_bus, addr);
        if (rt < 31) cpu->x[rt] = val;
        return 0;
    }

    /* Ordered and exclusive scalar loads/stores. Each virtual core issues
       memory operations synchronously, so a changed value invalidates STXR. */
    if ((insn & 0x3F000000) == 0x08000000) {
        u32 size = (insn >> 30) & 3;
        bool is_load = (insn >> 22) & 1;
        bool exclusive = (insn & 0x00a00000) == 0;
        u32 rn = get_rn(insn);
        u32 rt = get_rd(insn);
        u64 addr = xlat(cpu, reg_read(cpu, rn));
        unsigned bytes = 1u << size;
        if (is_load || exclusive) {
            u64 val = 0;
            switch (size) {
            case 0: val = mem_read8(&g_bus, addr); break;
            case 1: val = mem_read16(&g_bus, addr); break;
            case 2: val = mem_read32_fast(&g_bus, addr); break;
            case 3: val = mem_read64_fast(&g_bus, addr); break;
            }
            if (is_load) {
                if (rt < 31) cpu->x[rt] = val;
                if (exclusive) {
                    cpu->exclusive_address = addr;
                    cpu->exclusive_value = val;
                    cpu->exclusive_bytes = bytes;
                }
                return 0;
            }
            bool reserved = cpu->exclusive_bytes == bytes && cpu->exclusive_address == addr &&
                            cpu->exclusive_value == val;
            cpu->exclusive_bytes = 0;
            if (!reserved) {
                u32 rs = get_rm(insn);
                if (rs < 31) cpu->x[rs] = 1;
                return 0;
            }
        }
        {
            u32 rs = get_rm(insn);
            u64 val = (rt < 31) ? cpu->x[rt] : 0;
            switch (size) {
            case 0: mem_write8(&g_bus, addr, (u8)val); break;
            case 1: mem_write16(&g_bus, addr, (u16)val); break;
            case 2: mem_write32_fast(&g_bus, addr, (u32)val); break;
            case 3: mem_write64_fast(&g_bus, addr, val); break;
            }
            if (rs < 31) cpu->x[rs] = 0;
        }
        return 0;
    }

    return -1;
}

/* ============= Branch ============= */

static int exec_branch(Arm64Cpu *cpu, u32 insn) {
    if ((insn & 0x7C000000) == 0x14000000) {
        bool link = (insn >> 31) & 1;
        s64 imm26 = (s64)(insn & 0x3FFFFFF) << 2;
        if (imm26 & (1LL << 27)) imm26 |= ~((1LL << 28) - 1);
        if (link) cpu->x[30] = cpu->pc + 4;
        cpu->pc += imm26;
        return 1;
    }
    if ((insn & 0xFF000010) == 0x54000000) {
        u32 cond = insn & 0xF;
        s64 imm19 = (s64)((insn >> 5) & 0x7FFFF) << 2;
        if (imm19 & (1LL << 20)) imm19 |= ~((1LL << 21) - 1);
        if (cond_holds(cpu, cond)) { cpu->pc += imm19; return 1; }
        return 0;
    }
    if ((insn & 0x7E000000) == 0x34000000) {
        bool sf = (insn >> 31) & 1;
        bool nonzero = (insn >> 24) & 1;
        u32 rt = get_rd(insn);
        s64 imm19 = (s64)((insn >> 5) & 0x7FFFF) << 2;
        if (imm19 & (1LL << 20)) imm19 |= ~((1LL << 21) - 1);
        u64 val = reg_read(cpu, rt);
        if (!sf) val &= 0xFFFFFFFF;
        if (nonzero ? (val != 0) : (val == 0)) { cpu->pc += imm19; return 1; }
        return 0;
    }
    if ((insn & 0x7E000000) == 0x36000000) {
        bool nonzero = (insn >> 24) & 1;
        u32 bit = ((insn >> 31) << 5) | ((insn >> 19) & 0x1F);
        u32 rt = get_rd(insn);
        s64 imm14 = (s64)((insn >> 5) & 0x3FFF) << 2;
        if (imm14 & (1LL << 15)) imm14 |= ~((1LL << 16) - 1);
        bool set = (reg_read(cpu, rt) >> bit) & 1;
        if (nonzero ? set : !set) { cpu->pc += imm14; return 1; }
        return 0;
    }
    if ((insn & 0xFE1FFC1F) == 0xD61F0000) {
        u32 opc = (insn >> 21) & 3;
        u64 target = reg_read_zr(cpu, get_rn(insn));
        if (opc == 1) cpu->x[30] = cpu->pc + 4;
        cpu->pc = target;
        return 1;
    }
    return -1;
}

/* ============= System ============= */

/* System register ID: same encoding as Linux uses */
#define SYSREG(op0, op1, crn, crm, op2) \
    (((op0) << 14) | ((op1) << 11) | ((crn) << 7) | ((crm) << 3) | (op2))

#define REG_MIDR_EL1       SYSREG(3,0,0,0,0)
#define REG_MPIDR_EL1      SYSREG(3,0,0,0,5)
#define REG_REVIDR_EL1     SYSREG(3,0,0,0,6)
#define REG_ID_AA64MMFR0   SYSREG(3,0,0,7,0)
#define REG_ID_AA64MMFR1   SYSREG(3,0,0,7,1)
#define REG_ID_AA64PFR0    SYSREG(3,0,0,4,0)
#define REG_SCTLR_EL1      SYSREG(3,0,1,0,0)
#define REG_CPACR_EL1      SYSREG(3,0,1,0,2)
#define REG_TTBR0_EL1      SYSREG(3,0,2,0,0)
#define REG_TTBR1_EL1      SYSREG(3,0,2,0,1)
#define REG_TCR_EL1        SYSREG(3,0,2,0,2)
#define REG_SPSR_EL1       SYSREG(3,0,4,0,0)
#define REG_ELR_EL1        SYSREG(3,0,4,0,1)
#define REG_SP_EL0         SYSREG(3,0,4,1,0)
#define REG_CURRENTEL      SYSREG(3,0,4,2,2)
#define REG_DAIF           SYSREG(3,3,4,2,1)
#define REG_NZCV           SYSREG(3,3,4,2,0)
#define REG_ESR_EL1        SYSREG(3,0,5,2,0)
#define REG_FPSR           SYSREG(3,3,4,4,1)
#define REG_PAR_EL1        SYSREG(3,0,7,4,0)
#define REG_MAIR_EL1       SYSREG(3,0,10,2,0)
#define REG_VBAR_EL1       SYSREG(3,0,12,0,0)
#define REG_TPIDR_EL1      SYSREG(3,0,13,0,4)
#define REG_TPIDRRO_EL0    SYSREG(3,3,13,0,3)
#define REG_TPIDR_EL0      SYSREG(3,3,13,0,2)
#define REG_CLIDR_EL1      SYSREG(3,1,0,0,1)
#define REG_CCSIDR_EL1     SYSREG(3,1,0,0,0)
#define REG_CSSELR_EL1     SYSREG(3,2,0,0,0)
#define REG_CTR_EL0        SYSREG(3,3,0,0,1)
#define REG_DCZID_EL0      SYSREG(3,3,0,0,7)
#define REG_CNTFRQ_EL0     SYSREG(3,3,14,0,0)
#define REG_CNTVCT_EL0     SYSREG(3,3,14,0,2)
#define REG_CNTPCT_EL0     SYSREG(3,3,14,0,1)
#define REG_CNTP_CTL_EL0   SYSREG(3,3,14,2,1)
#define REG_CNTP_TVAL_EL0  SYSREG(3,3,14,2,0)
#define REG_CNTP_CVAL_EL0  SYSREG(3,3,14,2,2)

static bool physical_timer_expired(const Arm64Cpu *cpu) {
    return (cpu->cntp_ctl & 1) && cpu->system_counter >= cpu->cntp_cval;
}

bool cpu_physical_timer_pending(const Arm64Cpu *cpu) {
    return physical_timer_expired(cpu) && !(cpu->cntp_ctl & 2);
}

static void cpu_set_pstate(Arm64Cpu *cpu, u32 pstate) {
    if ((cpu->pstate ^ pstate) & 1) {
        if (pstate & 1) {
            cpu->sp_el0 = cpu->sp;
            cpu->sp = cpu->sp_el1;
        } else {
            cpu->sp_el1 = cpu->sp;
            cpu->sp = cpu->sp_el0;
        }
    }
    cpu->pstate = pstate;
}

static void cpu_enter_exception(Arm64Cpu *cpu, u64 return_pc, u64 vector_offset) {
    u32 mode = cpu->pstate & 0xF;
    u64 vector = mode == 5 ? 0x200 : mode == 4 ? 0x000 : 0x400;
    cpu->elr_el1 = return_pc;
    cpu->spsr_el1 = cpu->pstate;
    cpu->exclusive_bytes = 0;
    cpu_set_pstate(cpu, (cpu->pstate & 0xF0000000) | 0x3C5);
    cpu->pc = cpu->vbar_el1 + vector + vector_offset;
}

/* Enter the ordinary EL0 SVC exception vector without changing guest code. */
void cpu_inject_svc(Arm64Cpu *cpu, u32 immediate) {
    cpu->esr_el1 = (0x15u << 26) | (1u << 25) | (immediate & 0xffff);
    cpu_enter_exception(cpu, cpu->pc, 0);
}

void cpu_take_irq(Arm64Cpu *cpu) {
    cpu_enter_exception(cpu, cpu->pc, 0x80);
}

static int exec_system(Arm64Cpu *cpu, u32 insn) {
    /* MRS/MSR (register) */
    if ((insn & 0xFFF00000) == 0xD5300000 || (insn & 0xFFF00000) == 0xD5100000) {
        bool is_mrs = (insn >> 21) & 1;
        u32 rt = get_rd(insn);
        u32 op0 = ((insn >> 19) & 1) + 2;
        u32 op1 = (insn >> 16) & 7;
        u32 crn = (insn >> 12) & 0xF;
        u32 crm = (insn >> 8) & 0xF;
        u32 op2 = (insn >> 5) & 7;
        u32 sysreg = SYSREG(op0, op1, crn, crm, op2);

        if (is_mrs) {
            u64 val = 0;
            switch (sysreg) {
            case REG_MIDR_EL1:     val = 0x00000000411FD073ULL; break; /* Cortex-A57 r1p3 */
            case REG_MPIDR_EL1:    val = 0x80000000ULL | (cpu->core_id & 0xFF); break;
            case REG_ESR_EL1:      val = cpu->esr_el1; break;
            case REG_FPSR:         val = cpu->fpsr; break;
            case REG_PAR_EL1:      val = cpu->par_el1; break;
            case REG_REVIDR_EL1:   val = 0; break;
            case REG_ID_AA64MMFR0: val = 0x0000000000001122ULL; break;
            case REG_ID_AA64MMFR1: val = 0; break;
            case REG_ID_AA64PFR0:  val = 0x0000000000002222ULL; break;
            case REG_SCTLR_EL1:    val = cpu->sctlr_el1; break;
            case REG_CPACR_EL1:    val = 0; break;
            case REG_TTBR0_EL1:    val = cpu->ttbr0_el1; break;
            case REG_TTBR1_EL1:    val = cpu->ttbr1_el1; break;
            case REG_TCR_EL1:      val = cpu->tcr_el1; break;
            case REG_CURRENTEL:    val = cpu->pstate & 0xC; break;
            case REG_DAIF:         val = cpu->pstate & 0x3C0; break;
            case REG_NZCV:         val = cpu->pstate & 0xF0000000; break;
            case REG_SPSR_EL1:     val = cpu->spsr_el1; break;
            case REG_ELR_EL1:      val = cpu->elr_el1; break;
            case REG_SP_EL0:       val = (cpu->pstate & 1) ? cpu->sp_el0 : cpu->sp; break;
            case REG_MAIR_EL1:     val = cpu->mair_el1; break;
            case REG_VBAR_EL1:     val = cpu->vbar_el1; break;
            case REG_TPIDR_EL1:    val = cpu->tpidr_el1; break;
            case REG_TPIDRRO_EL0:  val = cpu->tpidrro_el0; break;
            case REG_TPIDR_EL0:    val = cpu->tpidr_el0; break;
            case REG_CLIDR_EL1:    val = 0x0A200023ULL; break; /* L1 I+D, L2 unified */
            case REG_CCSIDR_EL1: {
                u32 level = (cpu->csselr_el1 >> 1) & 7;
                u32 ind = cpu->csselr_el1 & 1;
                if (level == 0 && ind == 0)
                    val = 0x701FE00AULL; /* L1 D: 32KB, 4-way, 64B line, 128 sets */
                else if (level == 0 && ind == 1)
                    val = 0x201FE012ULL; /* L1 I: 48KB, 3-way, 64B line */
                else if (level == 1)
                    val = 0x70FFE07AULL; /* L2: 2MB, 16-way, 64B line */
                else
                    val = 0;
                break;
            }
            case REG_CSSELR_EL1:   val = cpu->csselr_el1; break;
            case REG_CTR_EL0:      val = 0x8444C004ULL; break; /* Cortex-A57 CTR */
            case REG_DCZID_EL0:    val = 0x4; break; /* 64-byte zero granule */
            case REG_CNTFRQ_EL0:   val = 19200000; break; /* 19.2 MHz */
            case REG_CNTVCT_EL0:
            case REG_CNTPCT_EL0:   val = cpu->system_counter; break;
            case REG_CNTP_CVAL_EL0: val = cpu->cntp_cval; break;
            case REG_CNTP_TVAL_EL0: val = (u32)(cpu->cntp_cval - cpu->system_counter); break;
            case REG_CNTP_CTL_EL0: val = cpu->cntp_ctl | (physical_timer_expired(cpu) ? 4 : 0); break;
            default: val = 0; break;
            }
            if (rt < 31) cpu->x[rt] = val;
        } else {
            u64 val = (rt < 31) ? cpu->x[rt] : 0;
            switch (sysreg) {
            case REG_SCTLR_EL1:
                cpu->sctlr_el1 = val;
                {
                    bool was = cpu->mmu_enabled;
                    cpu->mmu_enabled = (val & 1) != 0;
                    if (cpu->mmu_enabled != was) g_tlb_gen++;
                    if (cpu->mmu_enabled && !was)
                        printf("[MMU] Enabled: SCTLR=0x%llx TTBR0=0x%llx TTBR1=0x%llx TCR=0x%llx\n",
                               (unsigned long long)val,
                               (unsigned long long)cpu->ttbr0_el1,
                               (unsigned long long)cpu->ttbr1_el1,
                               (unsigned long long)cpu->tcr_el1);
                }
                break;
            case REG_TTBR0_EL1:  cpu->ttbr0_el1 = val; break;
            case REG_TTBR1_EL1:  cpu->ttbr1_el1 = val; break;
            case REG_TCR_EL1:    cpu->tcr_el1 = val; break;
            case REG_MAIR_EL1:   cpu->mair_el1 = val; break;
            case REG_VBAR_EL1:   cpu->vbar_el1 = val; break;
            case REG_SPSR_EL1:   cpu->spsr_el1 = val; break;
            case REG_ELR_EL1:    cpu->elr_el1 = val; break;
            case REG_FPSR:       cpu->fpsr = (u32)val; break;
            case REG_ESR_EL1:    cpu->esr_el1 = val; break;
            case REG_SP_EL0:
                if (cpu->pstate & 1) cpu->sp_el0 = val;
                else cpu->sp = val;
                break;
            case REG_DAIF:       cpu->pstate = (cpu->pstate & ~0x3C0) | (val & 0x3C0); break;
            case REG_NZCV:       cpu->pstate = (cpu->pstate & ~0xF0000000) | (val & 0xF0000000); break;
            case REG_CSSELR_EL1: cpu->csselr_el1 = (u32)val; break;
            case REG_TPIDR_EL1:  cpu->tpidr_el1 = val; break;
            case REG_TPIDR_EL0:  cpu->tpidr_el0 = val; break;
            case REG_TPIDRRO_EL0: cpu->tpidrro_el0 = val; break;
            case REG_CNTP_CTL_EL0: cpu->cntp_ctl = (u32)val & 3; break;
            case REG_CNTP_CVAL_EL0: cpu->cntp_cval = val; break;
            case REG_CNTP_TVAL_EL0: cpu->cntp_cval = cpu->system_counter + (s64)(s32)val; break;
            default: break;
            }
        }
        return 0;
    }

    /* MSR (immediate) - DAIFSet, DAIFClr, and other PSTATE fields */
    if ((insn & 0xFFF8F01F) == 0xD500401F) {
        u32 op1 = (insn >> 16) & 7;
        u32 crm = (insn >> 8) & 0xF;
        u32 op2 = (insn >> 5) & 7;
        if (op1 == 0 && op2 == 5) {
            cpu_set_pstate(cpu, (cpu->pstate & ~1u) | (crm & 1));
        } else if (op1 == 3 && op2 == 6) {
            /* DAIFSet: set DAIF bits */
            cpu->pstate |= (crm << 6);
        } else if (op1 == 3 && op2 == 7) {
            /* DAIFClr: clear DAIF bits */
            cpu->pstate &= ~(crm << 6);
        }
        return 0;
    }

    /* NOP / DSB / DMB / ISB / CLREX / YIELD / hints */
    if ((insn & 0xFFFFF01F) == 0xD503201F) return 0;  /* NOP / YIELD / WFE / WFI / hints */
    if ((insn & 0xFFFFF0FF) == 0xD503309F) return 0;  /* DSB */
    if ((insn & 0xFFFFF0FF) == 0xD50330BF) return 0;  /* DMB */
    if ((insn & 0xFFFFF0FF) == 0xD50330DF) return 0;  /* ISB */
    if ((insn & 0xFFFFF0FF) == 0xD503305F) {
        cpu->exclusive_bytes = 0;
        return 0;
    }

    /* TLBI and other system ops (SYS instruction) */
    if ((insn & 0xFFF80000) == 0xD5080000) {
        /* SYS - TLBI, IC, DC are no-ops for us. AT (address translation) must
           compute a PA and store it in PAR_EL1 (CRn=7, CRm=8|9). */
        u32 crn = (insn >> 12) & 0xF;
        u32 crm = (insn >> 8) & 0xF;
        if (crn == 8) g_tlb_gen++;   /* TLBI: invalidate the software TLB */
        if (crn == 7 && (crm == 8 || crm == 9)) {
            u32 rt = insn & 0x1F;
            u64 va = (rt == 31) ? 0 : cpu->x[rt];
            unsigned op = (insn >> 5) & 7;
            walk_page_tables(cpu, va, &cpu->par_el1, (op & 2) != 0, (op & 1) != 0);
        }
        return 0;
    }

    /* SVC causes a synchronous exception with the immediate in ESR_EL1. */
    if ((insn & 0xFFE0001F) == 0xD4000001) {
        u32 immediate = (insn >> 5) & 0xFFFF;
        cpu->esr_el1 = (0x15u << 26) | (1u << 25) | immediate;
        cpu_enter_exception(cpu, cpu->pc + 4, 0);
        return 1;
    }

    /* HVC / SMC */
    if ((insn & 0xFFE0001F) == 0xD4000002) return 0;
    if ((insn & 0xFFE0001F) == 0xD4000003) return 0;

    /* BRK */
    if ((insn & 0xFFE0001F) == 0xD4200000) {
        u32 imm = (insn >> 5) & 0xFFFF;
        printf("[CPU] BRK #%u at PC=0x%llx\n", imm, (unsigned long long)cpu->pc);
        cpu->halted = true;
        return 0;
    }

    /* ERET */
    if (insn == 0xD69F03E0) {
        cpu->pc = cpu->elr_el1;
        cpu_set_pstate(cpu, cpu->spsr_el1);
        return 1;
    }

    return -1;
}

/* ============= Main CPU ============= */

void cpu_init(Arm64Cpu *cpu) {
    memset(cpu, 0, sizeof(*cpu));
}

void cpu_reset(Arm64Cpu *cpu, u64 entry_addr) {
    memset(cpu, 0, sizeof(*cpu));
    cpu->pc = entry_addr;
    cpu->pstate = 0x3C5;
}

int cpu_step(Arm64Cpu *cpu) {
    if (cpu->halted) return 0;

    u64 phys_pc = mmu_translate(cpu, cpu->pc);
    return cpu_step_instruction(cpu,mem_read32_fast(&g_bus,phys_pc));
}

int cpu_step_instruction(Arm64Cpu *cpu, u32 insn) {
    if (insn == 0) {
        printf("[CPU] Hit zero instruction at PC=0x%llx\n", (unsigned long long)cpu->pc);
        cpu->halted = true;
        return 0;
    }

    int branched = 0;
    int result = -1;

    u32 op0 = (insn >> 25) & 0xF;

    /*
     * Top-level AArch64 decode based on bits[28:25]:
     * 100x = DP Immediate
     * x101 = DP Register
     * x1x0 (not 100x) = Loads/Stores
     * 101x = Branches, System
     */

    /* SIMD instructions must be decoded before the overlapping integer classes. */
    /* Every SIMD/FP encoding (data processing and V-bit loads/stores) has bits 27:26 = 11. */
    if (((insn >> 26) & 3) == 3 && exec_simd(cpu, insn) == 0) {
        result = 0;
    }
    /* System / Exception first (high priority) */
    else if ((insn >> 24) == 0xD5 || (insn >> 24) == 0xD4 || insn == 0xD69F03E0) {
        result = exec_system(cpu, insn);
        if (result > 0) branched = 1;
    }
    /* DP Immediate: bits[28:26] = 100 */
    else if ((op0 >> 1) == 4) {
        result = exec_dp_imm(cpu, insn);
    }
    /* DP Register: bits[28:25] = x101 or x111 (bit 25=1, bit 27=1) */
    else if ((op0 & 0x9) == 0x9 || (op0 & 0xB) == 0xB) {
        result = exec_dp_reg(cpu, insn);
    }
    /* Branches: bits[28:26] = 101 */
    else if ((op0 >> 1) == 5) {
        result = exec_branch(cpu, insn);
        if (result > 0) branched = 1;
    }

    /* If nothing matched yet, try load/store */
    if (result < 0) {
        result = exec_load_store(cpu, insn);
    }
    /* Then try branch (some encodings overlap) */
    if (result < 0) {
        int r = exec_branch(cpu, insn);
        if (r > 0) { branched = 1; result = 0; }
        else if (r == 0) result = 0;
    }
    /* Then system */
    if (result < 0) {
        int r = exec_system(cpu, insn);
        if (r >= 0) result = r;
        if (r > 0) branched = 1;
    }
    /* Then DP reg as fallback */
    if (result < 0) {
        result = exec_dp_reg(cpu, insn);
    }

    if (result < 0) {
        /* Catch branch-encoded instructions that didn't match above */
        int r = exec_branch(cpu, insn);
        if (r > 0) { branched = 1; result = 0; }
        else if (r == 0) result = 0;
    }

    if (result < 0) {
        /* Last resort: try system */
        result = exec_system(cpu, insn);
        if (result > 0) branched = 1;
    }

    if (result < 0) {
        static int unhandled_count = 0;
        if (unhandled_count < 200) {
            printf("[CPU] Unhandled insn: 0x%08X at PC=0x%llx (cycle %llu)\n",
                   insn, (unsigned long long)cpu->pc, (unsigned long long)cpu->cycle_count);
            unhandled_count++;
        }
    }

    if (!branched)
        cpu->pc += 4;

    cpu->cycle_count++;
    return 0;
}

int cpu_run(Arm64Cpu *cpu, u64 max_cycles) {
    for (u64 i = 0; i < max_cycles && !cpu->halted; i++)
        cpu_step(cpu);
    return 0;
}
