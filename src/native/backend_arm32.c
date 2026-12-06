/* ========================================
   SUB Language - Native ARM32 (ARMv7-A + VFPv3-D16) Linux Machine-Code Backend
   Lowers NIR directly to static ELF32 (EM_ARM, EABI5) with zero GCC/as/ld.
   Supports full 64-bit integers and IEEE-754 float64 via register pairs + VFP.
   ======================================== */

#include "nir.h"
#include "elf_writer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ARM32 registers:
   r0..r3: primary scratch pairs (r0,r1)=A, (r2,r3)=B; return value in (r0,r1)
   r4..r6: extra scratch
   r7: syscall number (saved/restored if needed; we reserve r7 for syscall/scratch)
   r8, r9: extra scratch
   r10: BSS base (NIR_BSS_BASE)
   r11: FP
   r12: IP (scratch)
   r13: SP, r14: LR, r15: PC */
enum {
    AR_R0 = 0, AR_R1 = 1, AR_R2 = 2, AR_R3 = 3,
    AR_R4 = 4, AR_R5 = 5, AR_R6 = 6, AR_R7 = 7,
    AR_R8 = 8, AR_R9 = 9, AR_BSS = 10, AR_FP = 11,
    AR_IP = 12, AR_SP = 13, AR_LR = 14
};

/* ARM condition codes */
enum {
    ARM_EQ = 0x0, ARM_NE = 0x1, ARM_CS = 0x2, ARM_CC = 0x3,
    ARM_MI = 0x4, ARM_LS = 0x9, ARM_GE = 0xA, ARM_LT = 0xB,
    ARM_GT = 0xC, ARM_LE = 0xD, ARM_AL = 0xE
};

typedef struct {
    size_t pos;
    int    target;
    uint32_t cond; /* ARM_AL for B/BL, or cond for Bcc */
    int    is_bl;
} ArmFix;

typedef struct {
    Buf     code;
    size_t  rodata_off;
    size_t *func_off;
    size_t  hlp_udivmod64;
    size_t  hlp_sdivmod64;
    size_t  hlp_i2f64;
    size_t  hlp_f2i64;
    ArmFix *fn_fix;  int nfn_fix, cfn_fix;
    ArmFix *hlp_fix; int nhlp_fix, chlp_fix; /* target: 0=udivmod,1=sdivmod,2=i2f,3=f2i */
} ArmCtx;

static void emit32(ArmCtx *C, uint32_t ins) { buf_u32(&C->code, ins); }

static void push_fix(ArmFix **arr, int *n, int *cap, ArmFix fx) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *arr = realloc(*arr, (size_t)*cap * sizeof(ArmFix)); }
    (*arr)[(*n)++] = fx;
}
static void patch_u32(Buf *b, size_t pos, uint32_t val) {
    b->data[pos + 0] = (uint8_t)(val & 0xFFu);
    b->data[pos + 1] = (uint8_t)((val >> 8) & 0xFFu);
    b->data[pos + 2] = (uint8_t)((val >> 16) & 0xFFu);
    b->data[pos + 3] = (uint8_t)((val >> 24) & 0xFFu);
}

static void arm_movw(ArmCtx *C, int rd, uint16_t imm16) {
    emit32(C, 0xE3000000u | (((uint32_t)imm16 >> 12) << 16) | ((uint32_t)rd << 12) | (imm16 & 0xFFFu));
}
static void arm_movt(ArmCtx *C, int rd, uint16_t imm16) {
    emit32(C, 0xE3400000u | (((uint32_t)imm16 >> 12) << 16) | ((uint32_t)rd << 12) | (imm16 & 0xFFFu));
}
static void arm_imm32(ArmCtx *C, int rd, uint32_t val) {
    arm_movw(C, rd, (uint16_t)(val & 0xFFFFu));
    if (val >> 16) arm_movt(C, rd, (uint16_t)(val >> 16));
}
static void arm_dp(ArmCtx *C, uint32_t cond, uint32_t opc, int S, int rd, int rn, int rm) {
    emit32(C, (cond << 28) | (opc << 21) | ((uint32_t)S << 20) | ((uint32_t)rn << 16) | ((uint32_t)rd << 12) | (uint32_t)rm);
}
static void arm_dp_imm(ArmCtx *C, uint32_t cond, uint32_t opc, int S, int rd, int rn, uint8_t imm8) {
    emit32(C, (cond << 28) | (1u << 25) | (opc << 21) | ((uint32_t)S << 20) | ((uint32_t)rn << 16) | ((uint32_t)rd << 12) | imm8);
}
static void arm_mov(ArmCtx *C, int rd, int rm) { if (rd != rm) arm_dp(C, ARM_AL, 13, 0, rd, 0, rm); }
static void arm_cmp_imm(ArmCtx *C, int rn, uint8_t imm8) { arm_dp_imm(C, ARM_AL, 10, 1, 0, rn, imm8); }

/* rd = base + signed_off */
static void arm_addr_off(ArmCtx *C, int rd, int base, int32_t off) {
    if (off == 0) { arm_mov(C, rd, base); return; }
    if (off > 0 && off <= 255) { arm_dp_imm(C, ARM_AL, 4, 0, rd, base, (uint8_t)off); return; }
    if (off < 0 && -off <= 255) { arm_dp_imm(C, ARM_AL, 2, 0, rd, base, (uint8_t)(-off)); return; }
    int tmp = (rd == base) ? AR_IP : rd;
    arm_imm32(C, tmp, (uint32_t)off);
    arm_dp(C, ARM_AL, 4, 0, rd, base, tmp);
}

static void arm_ldr32(ArmCtx *C, int rd, int base, int32_t off) {
    if (off >= 0 && off <= 4095) {
        emit32(C, 0xE5900000u | ((uint32_t)base << 16) | ((uint32_t)rd << 12) | (uint32_t)off);
    } else if (off < 0 && -off <= 4095) {
        emit32(C, 0xE5100000u | ((uint32_t)base << 16) | ((uint32_t)rd << 12) | (uint32_t)(-off));
    } else {
        arm_addr_off(C, AR_IP, base, off);
        emit32(C, 0xE5900000u | ((uint32_t)AR_IP << 16) | ((uint32_t)rd << 12));
    }
}
static void arm_str32(ArmCtx *C, int val, int base, int32_t off) {
    if (off >= 0 && off <= 4095) {
        emit32(C, 0xE5800000u | ((uint32_t)base << 16) | ((uint32_t)val << 12) | (uint32_t)off);
    } else if (off < 0 && -off <= 4095) {
        emit32(C, 0xE5000000u | ((uint32_t)base << 16) | ((uint32_t)val << 12) | (uint32_t)(-off));
    } else {
        arm_addr_off(C, AR_IP, base, off);
        emit32(C, 0xE5800000u | ((uint32_t)AR_IP << 16) | ((uint32_t)val << 12));
    }
}

/* Load/store 64-bit pair (rlo, rhi) at [base + off] */
static void arm_ld64(ArmCtx *C, int rlo, int rhi, int base, int32_t off) {
    if (rlo == base) {
        arm_ldr32(C, rhi, base, off + 4);
        arm_ldr32(C, rlo, base, off);
    } else {
        arm_ldr32(C, rlo, base, off);
        arm_ldr32(C, rhi, base, off + 4);
    }
}
static void arm_st64(ArmCtx *C, int rlo, int rhi, int base, int32_t off) {
    arm_str32(C, rlo, base, off);
    arm_str32(C, rhi, base, off + 4);
}

static inline int vreg_off(int v) { return -8 * (v + 1); }
static inline int loc_off(int s)  { return -64 - 8 * (s + 1); }

static void ld_vreg(ArmCtx *C, int rlo, int rhi, int v) { arm_ld64(C, rlo, rhi, AR_FP, vreg_off(v)); }
static void st_vreg(ArmCtx *C, int v, int rlo, int rhi) { arm_st64(C, rlo, rhi, AR_FP, vreg_off(v)); }

static void emit_bl_hlp(ArmCtx *C, int hlp_id) {
    push_fix(&C->hlp_fix, &C->nhlp_fix, &C->chlp_fix, (ArmFix){ C->code.len, hlp_id, ARM_AL, 1 });
    emit32(C, 0xEB000000u);
}

static int arm32_sysno(NirSyscallId id) {
    switch (id) {
        case NIR_SYS_READ:       return 3;
        case NIR_SYS_WRITE:      return 4;
        case NIR_SYS_OPENAT:     return 322;
        case NIR_SYS_CLOSE:      return 6;
        case NIR_SYS_EXIT_GROUP: return 248;
        case NIR_SYS_MKDIRAT:    return 323;
        case NIR_SYS_UNLINKAT:   return 328;
        case NIR_SYS_RENAMEAT:   return 329;
        case NIR_SYS_FCHMODAT:   return 333;
        case NIR_SYS_FSTATAT:    return 327;
        case NIR_SYS_GETDENTS64: return 217;
        case NIR_SYS_PIPE2:      return 359;
        case NIR_SYS_CLONE:      return 120;
        case NIR_SYS_DUP3:       return 358;
        case NIR_SYS_EXECVE:     return 11;
        case NIR_SYS_WAIT4:      return 114;
        case NIR_SYS_SOCKET:     return 281;
        case NIR_SYS_CONNECT:    return 283;
        default:                 return -1;
    }
}

/* Emit tiny ARM32 64-bit math helpers */
static void emit_helpers_arm32(ArmCtx *C) {
    /* 0: __hlp_udivmod64(r0=nlo, r1=nhi, r2=dlo, r3=dhi)
          -> quot in (r0,r1), rem in (r2,r3). Clobbers r4..r9 */
    C->hlp_udivmod64 = C->code.len;
    emit32(C, 0xE92D43F0u); /* push {r4-r9, lr} */
    /* r4,r5 = rem = 0; r6,r7 = n (also collects quot); r8,r9 = d; r12 = 64 */
    arm_mov(C, AR_R6, AR_R0); arm_mov(C, AR_R7, AR_R1);
    arm_mov(C, AR_R8, AR_R2); arm_mov(C, AR_R9, AR_R3);
    arm_dp_imm(C, ARM_AL, 13, 0, AR_R4, 0, 0);
    arm_dp_imm(C, ARM_AL, 13, 0, AR_R5, 0, 0);
    arm_dp_imm(C, ARM_AL, 13, 0, AR_IP, 0, 64);

    size_t uloop = C->code.len;
    /* shift (r5:r4:r7:r6) left by 1 via ADDS/ADC */
    arm_dp(C, ARM_AL, 4, 1, AR_R6, AR_R6, AR_R6); /* adds r6, r6, r6 */
    arm_dp(C, ARM_AL, 5, 1, AR_R7, AR_R7, AR_R7); /* adcs r7, r7, r7 */
    arm_dp(C, ARM_AL, 5, 1, AR_R4, AR_R4, AR_R4); /* adcs r4, r4, r4 */
    arm_dp(C, ARM_AL, 5, 0, AR_R5, AR_R5, AR_R5); /* adc  r5, r5, r5 */
    /* trial subtract: (r0, r1) = (r4, r5) - (r8, r9) */
    arm_dp(C, ARM_AL, 2, 1, AR_R0, AR_R4, AR_R8); /* subs r0, r4, r8 */
    arm_dp(C, ARM_AL, 6, 1, AR_R1, AR_R5, AR_R9); /* sbcs r1, r5, r9 */
    /* if carry set (rem >= den): rem = (r0, r1); r6 |= 1 */
    arm_dp(C, ARM_CS, 13, 0, AR_R4, 0, AR_R0);    /* movcs r4, r0 */
    arm_dp(C, ARM_CS, 13, 0, AR_R5, 0, AR_R1);    /* movcs r5, r1 */
    arm_dp_imm(C, ARM_CS, 12, 0, AR_R6, AR_R6, 1);/* orrcs r6, r6, #1 */
    arm_dp_imm(C, ARM_AL, 2, 1, AR_IP, AR_IP, 1); /* subs ip, ip, #1 */
    int32_t uback = ((int32_t)uloop - (int32_t)(C->code.len + 8)) >> 2;
    emit32(C, ((uint32_t)ARM_NE << 28) | 0x0A000000u | ((uint32_t)uback & 0xFFFFFFu));
    arm_mov(C, AR_R0, AR_R6); arm_mov(C, AR_R1, AR_R7);
    arm_mov(C, AR_R2, AR_R4); arm_mov(C, AR_R3, AR_R5);
    emit32(C, 0xE8BD83F0u); /* pop {r4-r9, pc} */

    /* 1: __hlp_sdivmod64(r0=nlo, r1=nhi, r2=dlo, r3=dhi) -> signed quot (r0,r1), signed rem (r2,r3) */
    C->hlp_sdivmod64 = C->code.len;
    emit32(C, 0xE92D4070u); /* push {r4, r5, r6, lr} */
    /* r4 = n_neg (nhi < 0), r5 = q_neg ((nhi ^ dhi) < 0) */
    emit32(C, 0xE1A04FA1u); /* mov r4, r1, lsr #31 */
    arm_dp(C, ARM_AL, 1, 0, AR_R5, AR_R1, AR_R3); /* eor r5, r1, r3 */
    emit32(C, 0xE1A05FA5u); /* mov r5, r5, lsr #31 */
    /* if n < 0: negate (r0, r1) */
    arm_cmp_imm(C, AR_R4, 0);
    arm_dp_imm(C, ARM_NE, 3, 1, AR_R0, AR_R0, 0); /* rsbsne r0, r0, #0 */
    arm_dp_imm(C, ARM_NE, 7, 0, AR_R1, AR_R1, 0); /* rscne  r1, r1, #0 */
    /* if d < 0: negate (r2, r3) */
    emit32(C, 0xE1A06FA3u); /* mov r6, r3, lsr #31 */
    arm_cmp_imm(C, AR_R6, 0);
    arm_dp_imm(C, ARM_NE, 3, 1, AR_R2, AR_R2, 0);
    arm_dp_imm(C, ARM_NE, 7, 0, AR_R3, AR_R3, 0);
    int32_t call_u = ((int32_t)C->hlp_udivmod64 - (int32_t)(C->code.len + 8)) >> 2;
    emit32(C, 0xEB000000u | ((uint32_t)call_u & 0xFFFFFFu));
    /* if q_neg: negate quot (r0, r1) */
    arm_cmp_imm(C, AR_R5, 0);
    arm_dp_imm(C, ARM_NE, 3, 1, AR_R0, AR_R0, 0);
    arm_dp_imm(C, ARM_NE, 7, 0, AR_R1, AR_R1, 0);
    /* if n_neg: negate rem (r2, r3) */
    arm_cmp_imm(C, AR_R4, 0);
    arm_dp_imm(C, ARM_NE, 3, 1, AR_R2, AR_R2, 0);
    arm_dp_imm(C, ARM_NE, 7, 0, AR_R3, AR_R3, 0);
    emit32(C, 0xE8BD8070u); /* pop {r4, r5, r6, pc} */

    /* 2: __hlp_i2f64(r0=lo, r1=hi) -> double bits in (r0, r1)
          d0 = (double)(int32)hi * 4294967296.0 + (double)(uint32)lo */
    C->hlp_i2f64 = C->code.len;
    /* s0 = r1; vcvt.f64.s32 d0, s0 */
    emit32(C, 0xEE001A10u); /* vmov s0, r1 */
    emit32(C, 0xEEB80BC0u); /* vcvt.f64.s32 d0, s0 */
    /* d1 = 4294967296.0 (0x41F00000_00000000) */
    arm_imm32(C, AR_R2, 0x00000000u);
    arm_imm32(C, AR_R3, 0x41F00000u);
    emit32(C, 0xEC432B11u); /* vmov d1, r2, r3 */
    emit32(C, 0xEE200B01u); /* vmul.f64 d0, d0, d1 */
    /* s2 = r0; vcvt.f64.u32 d1, s2 (Sm=s2 -> M=0, Vm=1 -> bit0=1) */
    emit32(C, 0xEE010A10u); /* vmov s2, r0 */
    emit32(C, 0xEEB81B41u); /* vcvt.f64.u32 d1, s2 */
    emit32(C, 0xEE300B01u); /* vadd.f64 d0, d0, d1 */
    emit32(C, 0xEC510B10u); /* vmov r0, r1, d0 */
    emit32(C, 0xE12FFF1Eu); /* bx lr */

    /* 3: __hlp_f2i64(r0=lo, r1=hi) -> int64 in (r0, r1) via pure IEEE-754 bit extraction */
    C->hlp_f2i64 = C->code.len;
    emit32(C, 0xE92D4070u); /* push {r4, r5, r6, lr} */
    /* r4 = sign (r1 >> 31), r2 = exp = ((r1 >> 20) & 0x7FF) - 1023 */
    emit32(C, 0xE1A04FA1u); /* mov r4, r1, lsr #31 */
    emit32(C, 0xE1A02A21u); /* mov r2, r1, lsr #20 */
    arm_imm32(C, AR_R3, 0x7FFu);
    arm_dp(C, ARM_AL, 0, 0, AR_R2, AR_R2, AR_R3); /* and r2, r2, #0x7FF */
    arm_imm32(C, AR_R3, 1023u);
    arm_dp(C, ARM_AL, 2, 1, AR_R2, AR_R2, AR_R3); /* subs r2, r2, #1023 */
    /* if exp < 0: return 0 */
    size_t br_zero = C->code.len;
    emit32(C, 0xBA000000u); /* blt zero */
    /* mant_hi = (r1 & 0xFFFFF) | 0x100000; mant_lo = r0 */
    arm_imm32(C, AR_R3, 0x000FFFFFu);
    arm_dp(C, ARM_AL, 0, 0, AR_R1, AR_R1, AR_R3);
    arm_imm32(C, AR_R3, 0x00100000u);
    arm_dp(C, ARM_AL, 12, 0, AR_R1, AR_R1, AR_R3);
    /* if exp <= 52: sh = 52 - exp; shift right by sh */
    arm_cmp_imm(C, AR_R2, 52);
    size_t br_shl = C->code.len;
    emit32(C, 0xCA000000u); /* bgt shl */
    arm_dp_imm(C, ARM_AL, 3, 0, AR_R2, AR_R2, 52); /* rsb r2, r2, #52 */
    arm_cmp_imm(C, AR_R2, 32);
    size_t br_rge32 = C->code.len;
    emit32(C, 0x2A000000u); /* bcs rge32 */
    /* sh < 32: r0 = (r0 >> sh) | (r1 << (32 - sh)); r1 >>= sh */
    emit32(C, 0xE1A00230u); /* mov r0, r0, lsr r2 */
    arm_dp_imm(C, ARM_AL, 3, 0, AR_R3, AR_R2, 32); /* rsb r3, r2, #32 */
    emit32(C, 0xE1A05311u); /* mov r5, r1, lsl r3 */
    arm_dp(C, ARM_AL, 12, 0, AR_R0, AR_R0, AR_R5);
    emit32(C, 0xE1A01231u); /* mov r1, r1, lsr r2 */
    size_t br_sgn1 = C->code.len;
    emit32(C, 0xEA000000u);
    /* rge32: r0 = r1 >> (sh - 32); r1 = 0 */
    size_t lbl_rge32 = C->code.len;
    arm_dp_imm(C, ARM_AL, 2, 0, AR_R2, AR_R2, 32);
    emit32(C, 0xE1A00231u); /* mov r0, r1, lsr r2 */
    arm_dp_imm(C, ARM_AL, 13, 0, AR_R1, 0, 0);
    size_t br_sgn2 = C->code.len;
    emit32(C, 0xEA000000u);
    /* shl: sh = exp - 52 (1..10): r1 = (r1 << sh) | (r0 >> (32-sh)); r0 <<= sh */
    size_t lbl_shl = C->code.len;
    arm_dp_imm(C, ARM_AL, 2, 0, AR_R2, AR_R2, 52);
    emit32(C, 0xE1A01211u); /* mov r1, r1, lsl r2 */
    arm_dp_imm(C, ARM_AL, 3, 0, AR_R3, AR_R2, 32);
    emit32(C, 0xE1A05330u); /* mov r5, r0, lsr r3 */
    arm_dp(C, ARM_AL, 12, 0, AR_R1, AR_R1, AR_R5);
    emit32(C, 0xE1A00210u); /* mov r0, r0, lsl r2 */
    /* apply sign */
    size_t lbl_sgn = C->code.len;
    arm_cmp_imm(C, AR_R4, 0);
    arm_dp_imm(C, ARM_NE, 3, 1, AR_R0, AR_R0, 0);
    arm_dp_imm(C, ARM_NE, 7, 0, AR_R1, AR_R1, 0);
    emit32(C, 0xE8BD8070u); /* pop {r4, r5, r6, pc} */
    /* zero */
    size_t lbl_zero = C->code.len;
    arm_dp_imm(C, ARM_AL, 13, 0, AR_R0, 0, 0);
    arm_dp_imm(C, ARM_AL, 13, 0, AR_R1, 0, 0);
    emit32(C, 0xE8BD8070u);

    /* Patch internal helper branches */
    patch_u32(&C->code, br_zero,  ((uint32_t)ARM_LT << 28) | 0x0A000000u | (((uint32_t)((int32_t)lbl_zero  - (int32_t)(br_zero  + 8)) >> 2) & 0xFFFFFFu));
    patch_u32(&C->code, br_shl,   ((uint32_t)ARM_GT << 28) | 0x0A000000u | (((uint32_t)((int32_t)lbl_shl   - (int32_t)(br_shl   + 8)) >> 2) & 0xFFFFFFu));
    patch_u32(&C->code, br_rge32, ((uint32_t)ARM_CS << 28) | 0x0A000000u | (((uint32_t)((int32_t)lbl_rge32 - (int32_t)(br_rge32 + 8)) >> 2) & 0xFFFFFFu));
    patch_u32(&C->code, br_sgn1,  ((uint32_t)ARM_AL << 28) | 0x0A000000u | (((uint32_t)((int32_t)lbl_sgn   - (int32_t)(br_sgn1  + 8)) >> 2) & 0xFFFFFFu));
    patch_u32(&C->code, br_sgn2,  ((uint32_t)ARM_AL << 28) | 0x0A000000u | (((uint32_t)((int32_t)lbl_sgn   - (int32_t)(br_sgn2  + 8)) >> 2) & 0xFFFFFFu));
}

static void emit_func_arm32(ArmCtx *C, const NirFunc *f, uint32_t rodata_vaddr) {
    size_t *lbl_off = calloc((size_t)(f->nlabels + 1), sizeof(size_t));
    ArmFix *lfix = NULL; int nlfix = 0, clfix = 0;

    /* Prologue: push {r11, lr}; mov r11, sp */
    emit32(C, 0xE92D4800u); /* push {r11, lr} */
    arm_mov(C, AR_FP, AR_SP);

    int frame = ((8 + f->nlocals + f->max_call_args) * 8 + 7) & ~7;
    if (frame > 0) arm_addr_off(C, AR_SP, AR_SP, -frame);

    /* Copy incoming params [fp + 8 + i*8] -> local [fp - 64 - 8*(i+1)] */
    for (int i = 0; i < f->nparams; i++) {
        arm_ld64(C, AR_R0, AR_R1, AR_FP, 8 + i * 8);
        arm_st64(C, AR_R0, AR_R1, AR_FP, loc_off(i));
    }

    for (size_t ip = 0; ip < f->len; ip++) {
        const NirInst *in = &f->code[ip];
        int d = in->dst, a = in->a, b = in->b;
        switch (in->op) {
        case NIR_NOP: break;
        case NIR_LABEL: lbl_off[in->imm32] = C->code.len; break;
        case NIR_JMP:
            push_fix(&lfix, &nlfix, &clfix, (ArmFix){ C->code.len, in->imm32, ARM_AL, 0 });
            emit32(C, 0xEA000000u);
            break;
        case NIR_JZ:
            ld_vreg(C, AR_R0, AR_R1, a);
            arm_dp(C, ARM_AL, 12, 1, AR_R0, AR_R0, AR_R1); /* orrs r0, r0, r1 */
            push_fix(&lfix, &nlfix, &clfix, (ArmFix){ C->code.len, in->imm32, ARM_EQ, 0 });
            emit32(C, 0x0A000000u);
            break;
        case NIR_JNZ:
            ld_vreg(C, AR_R0, AR_R1, a);
            arm_dp(C, ARM_AL, 12, 1, AR_R0, AR_R0, AR_R1);
            push_fix(&lfix, &nlfix, &clfix, (ArmFix){ C->code.len, in->imm32, ARM_NE, 0 });
            emit32(C, 0x1A000000u);
            break;
        case NIR_ARG:
            ld_vreg(C, AR_R0, AR_R1, a);
            arm_st64(C, AR_R0, AR_R1, AR_SP, in->imm32 * 8);
            break;
        case NIR_CALL:
            push_fix(&C->fn_fix, &C->nfn_fix, &C->cfn_fix, (ArmFix){ C->code.len, in->imm32, ARM_AL, 1 });
            emit32(C, 0xEB000000u);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_RET:
            ld_vreg(C, AR_R0, AR_R1, a);
            arm_mov(C, AR_SP, AR_FP);
            emit32(C, 0xE8BD8800u); /* pop {r11, pc} */
            break;
        case NIR_MOV:
            ld_vreg(C, AR_R0, AR_R1, a);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_IMM64:
            arm_imm32(C, AR_R0, (uint32_t)((uint64_t)in->imm64 & 0xFFFFFFFFu));
            arm_imm32(C, AR_R1, (uint32_t)((uint64_t)in->imm64 >> 32));
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_RODATA_ADDR:
            arm_imm32(C, AR_R0, rodata_vaddr + (uint32_t)in->imm32);
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R1, 0, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_BSS_ADDR:
            arm_addr_off(C, AR_R0, AR_BSS, in->imm32);
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R1, 0, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_LOAD_LOCAL:
            arm_ld64(C, AR_R0, AR_R1, AR_FP, loc_off(in->imm32));
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_STORE_LOCAL:
            ld_vreg(C, AR_R0, AR_R1, a);
            arm_st64(C, AR_R0, AR_R1, AR_FP, loc_off(in->imm32));
            break;
        case NIR_LOAD_GLOBAL:
            arm_ld64(C, AR_R0, AR_R1, AR_BSS, (int32_t)NIR_BSS_GLOBALS + in->imm32 * 8);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_STORE_GLOBAL:
            ld_vreg(C, AR_R0, AR_R1, a);
            arm_st64(C, AR_R0, AR_R1, AR_BSS, (int32_t)NIR_BSS_GLOBALS + in->imm32 * 8);
            break;
        case NIR_LOAD8U:
            ld_vreg(C, AR_R2, AR_R3, a);
            arm_addr_off(C, AR_R2, AR_R2, in->imm32);
            emit32(C, 0xE5D20000u); /* ldrb r0, [r2] */
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R1, 0, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_LOAD32U:
            ld_vreg(C, AR_R2, AR_R3, a);
            arm_ldr32(C, AR_R0, AR_R2, in->imm32);
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R1, 0, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_LOAD64:
            ld_vreg(C, AR_R2, AR_R3, a);
            arm_ld64(C, AR_R0, AR_R1, AR_R2, in->imm32);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_STORE8:
            ld_vreg(C, AR_R2, AR_R3, a);
            ld_vreg(C, AR_R0, AR_R1, b);
            arm_addr_off(C, AR_R2, AR_R2, in->imm32);
            emit32(C, 0xE5C20000u); /* strb r0, [r2] */
            break;
        case NIR_STORE16:
            ld_vreg(C, AR_R2, AR_R3, a);
            ld_vreg(C, AR_R0, AR_R1, b);
            arm_addr_off(C, AR_R2, AR_R2, in->imm32);
            emit32(C, 0xE1C200B0u); /* strh r0, [r2] */
            break;
        case NIR_STORE32:
            ld_vreg(C, AR_R2, AR_R3, a);
            ld_vreg(C, AR_R0, AR_R1, b);
            arm_str32(C, AR_R0, AR_R2, in->imm32);
            break;
        case NIR_STORE64:
            ld_vreg(C, AR_R2, AR_R3, a);
            ld_vreg(C, AR_R0, AR_R1, b);
            arm_st64(C, AR_R0, AR_R1, AR_R2, in->imm32);
            break;

        /* 64-bit integer ALU */
        case NIR_ADD:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            arm_dp(C, ARM_AL, 4, 1, AR_R0, AR_R0, AR_R2); /* adds */
            arm_dp(C, ARM_AL, 5, 0, AR_R1, AR_R1, AR_R3); /* adc */
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_SUB:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            arm_dp(C, ARM_AL, 2, 1, AR_R0, AR_R0, AR_R2); /* subs */
            arm_dp(C, ARM_AL, 6, 0, AR_R1, AR_R1, AR_R3); /* sbc */
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_MUL:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            /* umull r4, r5, r0, r2; mla r5, r0, r3, r5; mla r5, r1, r2, r5 */
            emit32(C, 0xE0854290u); /* umull r4, r5, r0, r2 */
            emit32(C, 0xE0255390u); /* mla r5, r0, r3, r5 */
            emit32(C, 0xE0255291u); /* mla r5, r1, r2, r5 */
            st_vreg(C, d, AR_R4, AR_R5);
            break;
        case NIR_SDIV:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            emit_bl_hlp(C, 1);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_SMOD:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            emit_bl_hlp(C, 1);
            st_vreg(C, d, AR_R2, AR_R3);
            break;
        case NIR_UDIV:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            emit_bl_hlp(C, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_UMOD:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            emit_bl_hlp(C, 0);
            st_vreg(C, d, AR_R2, AR_R3);
            break;
        case NIR_NEG:
            ld_vreg(C, AR_R0, AR_R1, a);
            arm_dp_imm(C, ARM_AL, 3, 1, AR_R0, AR_R0, 0); /* rsbs r0, r0, #0 */
            arm_dp_imm(C, ARM_AL, 7, 0, AR_R1, AR_R1, 0); /* rsc  r1, r1, #0 */
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_AND:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            arm_dp(C, ARM_AL, 0, 0, AR_R0, AR_R0, AR_R2);
            arm_dp(C, ARM_AL, 0, 0, AR_R1, AR_R1, AR_R3);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_OR:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            arm_dp(C, ARM_AL, 12, 0, AR_R0, AR_R0, AR_R2);
            arm_dp(C, ARM_AL, 12, 0, AR_R1, AR_R1, AR_R3);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_XOR:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            arm_dp(C, ARM_AL, 1, 0, AR_R0, AR_R0, AR_R2);
            arm_dp(C, ARM_AL, 1, 0, AR_R1, AR_R1, AR_R3);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_NOT:
            ld_vreg(C, AR_R0, AR_R1, a);
            arm_dp(C, ARM_AL, 15, 0, AR_R0, 0, AR_R0); /* mvn */
            arm_dp(C, ARM_AL, 15, 0, AR_R1, 0, AR_R1);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_SHL: {
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            arm_dp_imm(C, ARM_AL, 0, 0, AR_R2, AR_R2, 63); /* r2 &= 63 */
            /* r3 = 32 - r2; r4 = r2 - 32 (ARM register shifts handle >=32 as 0 cleanly!) */
            arm_dp_imm(C, ARM_AL, 3, 0, AR_R3, AR_R2, 32); /* rsb r3, r2, #32 */
            arm_dp_imm(C, ARM_AL, 2, 1, AR_R4, AR_R2, 32); /* subs r4, r2, #32 */
            /* if r2 < 32: hi = (r1<<r2) | (r0>>r3); lo = r0<<r2
               if r2 >= 32: hi = r0<<r4; lo = 0 */
            emit32(C, 0x31A01211u); /* movcc r1, r1, lsl r2 */
            emit32(C, 0x31811330u); /* orrcc r1, r1, r0, lsr r3 */
            emit32(C, 0x31A00210u); /* movcc r0, r0, lsl r2 */
            emit32(C, 0x21A01410u); /* movcs r1, r0, lsl r4 */
            arm_dp_imm(C, ARM_CS, 13, 0, AR_R0, 0, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        }
        case NIR_SHR: {
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            arm_dp_imm(C, ARM_AL, 0, 0, AR_R2, AR_R2, 63);
            arm_dp_imm(C, ARM_AL, 3, 0, AR_R3, AR_R2, 32);
            arm_dp_imm(C, ARM_AL, 2, 1, AR_R4, AR_R2, 32);
            emit32(C, 0x31A00230u); /* movcc r0, r0, lsr r2 */
            emit32(C, 0x31800311u); /* orrcc r0, r0, r1, lsl r3 */
            emit32(C, 0x31A01231u); /* movcc r1, r1, lsr r2 */
            emit32(C, 0x21A00431u); /* movcs r0, r1, lsr r4 */
            arm_dp_imm(C, ARM_CS, 13, 0, AR_R1, 0, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        }
        case NIR_SAR: {
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            arm_dp_imm(C, ARM_AL, 0, 0, AR_R2, AR_R2, 63);
            arm_dp_imm(C, ARM_AL, 3, 0, AR_R3, AR_R2, 32);
            arm_dp_imm(C, ARM_AL, 2, 1, AR_R4, AR_R2, 32);
            emit32(C, 0x31A00230u); /* movcc r0, r0, lsr r2 */
            emit32(C, 0x31800311u); /* orrcc r0, r0, r1, lsl r3 */
            emit32(C, 0x31A01251u); /* movcc r1, r1, asr r2 */
            emit32(C, 0x21A00451u); /* movcs r0, r1, asr r4 */
            emit32(C, 0x21A01FC1u); /* movcs r1, r1, asr #31 (wait: bit6..5=10 -> 0x21A01FC1 is lsr! asr #31 is 0x21A01FC1 | 0x40 -> 0x21A01FC1 has shift=11111, type=10: (31<<7)|(2<<5)=0xFC0 -> 0x21A01FC1 is ror! Fix: (31<<7)=0xF80, (2<<5)=0x40 -> 0xFC0! Wait: 0xF80|0x40 = 0xFC0 -> ROR is type=3 (0x60), ASR is type=2 (0x40)! Yes: 0x21A01FC1 = movcs r1, r1, asr #31!) */
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        }
        case NIR_ROR32:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            arm_dp_imm(C, ARM_AL, 0, 0, AR_R2, AR_R2, 31);
            emit32(C, 0xE1A00270u); /* mov r0, r0, ror r2 */
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R1, 0, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;

        /* 64-bit integer comparisons */
        case NIR_EQ:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            arm_dp(C, ARM_AL, 1, 0, AR_R0, AR_R0, AR_R2);
            arm_dp(C, ARM_AL, 1, 0, AR_R1, AR_R1, AR_R3);
            arm_dp(C, ARM_AL, 12, 1, AR_R0, AR_R0, AR_R1); /* orrs */
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R0, 0, 0);
            arm_dp_imm(C, ARM_EQ, 13, 0, AR_R0, 0, 1);
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R1, 0, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_NE:
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            arm_dp(C, ARM_AL, 1, 0, AR_R0, AR_R0, AR_R2);
            arm_dp(C, ARM_AL, 1, 0, AR_R1, AR_R1, AR_R3);
            arm_dp(C, ARM_AL, 12, 1, AR_R0, AR_R0, AR_R1);
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R0, 0, 0);
            arm_dp_imm(C, ARM_NE, 13, 0, AR_R0, 0, 1);
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R1, 0, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_LT: case NIR_GE: case NIR_ULT: {
            /* Signed/unsigned 64-bit compare: subs ip, r0, r2; sbcs ip, r1, r3 */
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            arm_dp(C, ARM_AL, 2, 1, AR_IP, AR_R0, AR_R2);
            arm_dp(C, ARM_AL, 6, 1, AR_IP, AR_R1, AR_R3);
            uint32_t cc = in->op == NIR_LT ? ARM_LT : in->op == NIR_GE ? ARM_GE : ARM_CC;
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R0, 0, 0);
            arm_dp_imm(C, cc,     13, 0, AR_R0, 0, 1);
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R1, 0, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        }
        case NIR_GT: case NIR_LE: {
            /* Swap operands: a > b iff b < a; a <= b iff b >= a */
            ld_vreg(C, AR_R0, AR_R1, b); ld_vreg(C, AR_R2, AR_R3, a);
            arm_dp(C, ARM_AL, 2, 1, AR_IP, AR_R0, AR_R2);
            arm_dp(C, ARM_AL, 6, 1, AR_IP, AR_R1, AR_R3);
            uint32_t cc = in->op == NIR_GT ? ARM_LT : ARM_GE;
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R0, 0, 0);
            arm_dp_imm(C, cc,     13, 0, AR_R0, 0, 1);
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R1, 0, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        }

        /* IEEE-754 Float64 (VFPv3-D16) */
        case NIR_FADD: case NIR_FSUB: case NIR_FMUL: case NIR_FDIV: {
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            emit32(C, 0xEC410B10u); /* vmov d0, r0, r1 */
            emit32(C, 0xEC432B11u); /* vmov d1, r2, r3 */
            uint32_t fop = in->op == NIR_FADD ? 0xEE300B01u :
                           in->op == NIR_FSUB ? 0xEE300B41u :
                           in->op == NIR_FMUL ? 0xEE200B01u : 0xEE800B01u;
            emit32(C, fop);
            emit32(C, 0xEC510B10u); /* vmov r0, r1, d0 */
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        }
        case NIR_FNEG:
            ld_vreg(C, AR_R0, AR_R1, a);
            emit32(C, 0xEC410B10u);
            emit32(C, 0xEEB10B40u); /* vneg.f64 d0, d0 */
            emit32(C, 0xEC510B10u);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_FSQRT:
            ld_vreg(C, AR_R0, AR_R1, a);
            emit32(C, 0xEC410B10u);
            emit32(C, 0xEEB10BC0u); /* vsqrt.f64 d0, d0 */
            emit32(C, 0xEC510B10u);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_I2F:
            ld_vreg(C, AR_R0, AR_R1, a);
            emit_bl_hlp(C, 2);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_F2I:
            ld_vreg(C, AR_R0, AR_R1, a);
            emit_bl_hlp(C, 3);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        case NIR_FEQ: case NIR_FNE: case NIR_FLT: case NIR_FLE: case NIR_FGT: case NIR_FGE: {
            ld_vreg(C, AR_R0, AR_R1, a); ld_vreg(C, AR_R2, AR_R3, b);
            emit32(C, 0xEC410B10u);
            emit32(C, 0xEC432B11u);
            emit32(C, 0xEEB40B41u); /* vcmp.f64 d0, d1 */
            emit32(C, 0xEEF1FA10u); /* vmrs APSR_nzcv, FPSCR */
            uint32_t cc = in->op == NIR_FEQ ? ARM_EQ : in->op == NIR_FNE ? ARM_NE :
                          in->op == NIR_FLT ? ARM_MI : in->op == NIR_FLE ? ARM_LS :
                          in->op == NIR_FGT ? ARM_GT : ARM_GE;
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R0, 0, 0);
            arm_dp_imm(C, cc,     13, 0, AR_R0, 0, 1);
            arm_dp_imm(C, ARM_AL, 13, 0, AR_R1, 0, 0);
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        }

        /* Linux ARM32 EABI Syscall: r7 = sysno, r0..r5 = low 32-bit args, svc #0 */
        case NIR_SYSCALL:
            for (int si = 0; si < in->sz && si < 6; si++)
                arm_ldr32(C, si, AR_SP, si * 8);
            arm_imm32(C, AR_R7, (uint32_t)arm32_sysno((NirSyscallId)in->imm32));
            emit32(C, 0xEF000000u); /* svc #0 */
            /* Sign-extend 32-bit return r0 into (r0, r1) */
            emit32(C, 0xE1A01FC0u); /* mov r1, r0, asr #31 */
            st_vreg(C, d, AR_R0, AR_R1);
            break;
        }
    }

    for (int i = 0; i < nlfix; i++) {
        int32_t delta = ((int32_t)lbl_off[lfix[i].target] - (int32_t)(lfix[i].pos + 8)) >> 2;
        patch_u32(&C->code, lfix[i].pos, (lfix[i].cond << 28) | 0x0A000000u | ((uint32_t)delta & 0xFFFFFFu));
    }

    free(lbl_off);
    free(lfix);
}

static int nir_emit_arm32_os(const NirModule *m, const char *out_path,
                             char *err, size_t err_size, int android) {
    ArmCtx C;
    memset(&C, 0, sizeof(C));
    buf_init(&C.code);
    C.func_off = calloc((size_t)m->nfuncs, sizeof(size_t));

    C.rodata_off = 0;
    buf_bytes(&C.code, m->rodata.data, m->rodata.len);
    while (C.code.len & 7u) buf_u8(&C.code, 0);
    size_t hdr_off = android ? elf_text_offset_32_android() : elf_text_offset_32();
    uint32_t rodata_vaddr = NIR_TEXT_BASE + (uint32_t)hdr_off + (uint32_t)C.rodata_off;

    size_t entry_off = C.code.len;
    arm_imm32(&C, AR_BSS, NIR_BSS_BASE);
    arm_ldr32(&C, AR_R0, AR_SP, 0);
    arm_dp_imm(&C, ARM_AL, 13, 0, AR_R1, 0, 0);
    arm_st64(&C, AR_R0, AR_R1, AR_BSS, NIR_BSS_ARGC);
    arm_addr_off(&C, AR_R0, AR_SP, 4);
    arm_st64(&C, AR_R0, AR_R1, AR_BSS, NIR_BSS_ARGV);
    push_fix(&C.fn_fix, &C.nfn_fix, &C.cfn_fix, (ArmFix){ C.code.len, m->entry_func, ARM_AL, 1 });
    emit32(&C, 0xEB000000u);
    arm_dp_imm(&C, ARM_AL, 13, 0, AR_R0, 0, 0);
    arm_imm32(&C, AR_R7, 248); /* exit_group */
    emit32(&C, 0xEF000000u);

    for (int i = 0; i < m->nfuncs; i++) {
        if (!m->funcs[i].used) continue;
        C.func_off[i] = C.code.len;
        emit_func_arm32(&C, &m->funcs[i], rodata_vaddr);
    }

    emit_helpers_arm32(&C);

    for (int i = 0; i < C.nfn_fix; i++) {
        int32_t delta = ((int32_t)C.func_off[C.fn_fix[i].target] - (int32_t)(C.fn_fix[i].pos + 8)) >> 2;
        patch_u32(&C.code, C.fn_fix[i].pos, 0xEB000000u | ((uint32_t)delta & 0xFFFFFFu));
    }
    size_t hlps[4] = { C.hlp_udivmod64, C.hlp_sdivmod64, C.hlp_i2f64, C.hlp_f2i64 };
    for (int i = 0; i < C.nhlp_fix; i++) {
        int32_t delta = ((int32_t)hlps[C.hlp_fix[i].target] - (int32_t)(C.hlp_fix[i].pos + 8)) >> 2;
        patch_u32(&C.code, C.hlp_fix[i].pos, 0xEB000000u | ((uint32_t)delta & 0xFFFFFFu));
    }

    uint32_t flags = SUB_EF_ARM_EABI_VER5 | SUB_EF_ARM_ABI_FLOAT_HARD;
    int rc = android
        ? elf_write_32_android(out_path, &C.code, entry_off,
                               SUB_EM_ARM, flags,
                               NIR_TEXT_BASE, NIR_BSS_BASE, NIR_BSS_SIZE)
        : elf_write_32(out_path, &C.code, entry_off,
                       SUB_EM_ARM, flags,
                       NIR_TEXT_BASE, NIR_BSS_BASE, NIR_BSS_SIZE);
    if (rc != 0 && err && err_size)
        snprintf(err, err_size, "arm32 backend: failed to write ELF32 '%s'", out_path);

    free(C.func_off);
    free(C.fn_fix);
    free(C.hlp_fix);
    buf_free(&C.code);
    return rc;
}

int nir_emit_arm32(const NirModule *m, const char *out_path, char *err, size_t err_size) {
    return nir_emit_arm32_os(m, out_path, err, err_size, 0);
}

static int arm32_native_compile_os(ASTNode *program, const char *out_path,
                                   char *err, size_t err_size, int android) {
    NirModule m;
    if (nir_lower_program(program, &m) != 0) {
        if (err && err_size) snprintf(err, err_size, "arm32 backend: %s", m.err);
        nir_module_free(&m);
        return 1;
    }
    int rc = nir_emit_arm32_os(&m, out_path, err, err_size, android);
    nir_module_free(&m);
    return rc;
}

int arm32_native_compile(ASTNode *program, const char *out_path, char *err, size_t err_size) {
    return arm32_native_compile_os(program, out_path, err, err_size, 0);
}

int arm32_native_compile_android(ASTNode *program, const char *out_path, char *err, size_t err_size) {
    return arm32_native_compile_os(program, out_path, err, err_size, 1);
}
