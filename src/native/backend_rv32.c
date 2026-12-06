/* ========================================
   SUB Language - Native RISC-V 32 (RV32IMAFD) Linux Machine-Code Backend
   Lowers NIR directly to static ELF32 (EM_RISCV) with zero GCC/as/ld.
   Supports full 64-bit integers and IEEE-754 float64 via register pairs + RV32D.
   ======================================== */

#include "nir.h"
#include "elf_writer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    R3_ZERO = 0, R3_RA = 1, R3_SP = 2,
    R3_T0 = 5, R3_T1 = 6, R3_T2 = 7,
    R3_FP = 8, R3_BSS = 9,
    R3_A0 = 10, R3_A1 = 11, R3_A2 = 12, R3_A3 = 13, R3_A4 = 14, R3_A5 = 15, R3_A6 = 16, R3_A7 = 17,
    R3_T3 = 28, R3_T4 = 29, R3_T5 = 30, R3_T6 = 31
};

typedef struct {
    size_t pos;
    int    target;
} Rv32Fix;

typedef struct {
    Buf      code;
    size_t   rodata_off;
    size_t  *func_off;
    size_t   hlp_udivmod64;
    size_t   hlp_sdivmod64;
    size_t   hlp_i2f64;
    size_t   hlp_f2i64;
    Rv32Fix *fn_fix;  int nfn_fix, cfn_fix;
    Rv32Fix *hlp_fix; int nhlp_fix, chlp_fix;
} Rv32Ctx;

static void emit32(Rv32Ctx *C, uint32_t ins) { buf_u32(&C->code, ins); }

static uint32_t r3_r(uint32_t f7, int rs2, int rs1, uint32_t f3, int rd, uint32_t opc) {
    return (f7 << 25) | ((uint32_t)rs2 << 20) | ((uint32_t)rs1 << 15) | (f3 << 12) | ((uint32_t)rd << 7) | opc;
}
static uint32_t r3_i(int32_t imm, int rs1, uint32_t f3, int rd, uint32_t opc) {
    return (((uint32_t)imm & 0xFFFu) << 20) | ((uint32_t)rs1 << 15) | (f3 << 12) | ((uint32_t)rd << 7) | opc;
}
static uint32_t r3_s(int32_t imm, int rs2, int rs1, uint32_t f3, uint32_t opc) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 5) & 0x7Fu) << 25) | ((uint32_t)rs2 << 20) | ((uint32_t)rs1 << 15) | (f3 << 12) | ((u & 0x1Fu) << 7) | opc;
}
static uint32_t r3_b(int32_t imm, int rs2, int rs1, uint32_t f3) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 12) & 1u) << 31) | (((u >> 5) & 0x3Fu) << 25) |
           ((uint32_t)rs2 << 20) | ((uint32_t)rs1 << 15) | (f3 << 12) |
           (((u >> 1) & 0xFu) << 8) | (((u >> 11) & 1u) << 7) | 0x63u;
}
static uint32_t r3_u(uint32_t imm, int rd, uint32_t opc) {
    return (imm & 0xFFFFF000u) | ((uint32_t)rd << 7) | opc;
}
static uint32_t r3_j(int32_t imm, int rd) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 20) & 1u) << 31) | (((u >> 1) & 0x3FFu) << 21) |
           (((u >> 11) & 1u) << 20) | (((u >> 12) & 0xFFu) << 12) |
           ((uint32_t)rd << 7) | 0x6Fu;
}

static void push_fix(Rv32Fix **arr, int *n, int *cap, Rv32Fix fx) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *arr = realloc(*arr, (size_t)*cap * sizeof(Rv32Fix)); }
    (*arr)[(*n)++] = fx;
}
static void patch_u32(Buf *b, size_t pos, uint32_t val) {
    b->data[pos + 0] = (uint8_t)(val & 0xFFu);
    b->data[pos + 1] = (uint8_t)((val >> 8) & 0xFFu);
    b->data[pos + 2] = (uint8_t)((val >> 16) & 0xFFu);
    b->data[pos + 3] = (uint8_t)((val >> 24) & 0xFFu);
}

static void rv3_addi(Rv32Ctx *C, int rd, int rs1, int32_t imm) { emit32(C, r3_i(imm, rs1, 0, rd, 0x13)); }
static void rv3_mov(Rv32Ctx *C, int rd, int rs1) { if (rd != rs1) rv3_addi(C, rd, rs1, 0); }

static void rv3_li32(Rv32Ctx *C, int rd, uint32_t val) {
    int32_t sv = (int32_t)val;
    if (sv >= -2048 && sv <= 2047) { rv3_addi(C, rd, R3_ZERO, sv); return; }
    int32_t lo = (int32_t)(val & 0xFFFu);
    if (lo >= 2048) lo -= 4096;
    uint32_t hi = val - (uint32_t)lo;
    emit32(C, r3_u(hi, rd, 0x37));
    if (lo) rv3_addi(C, rd, rd, lo);
}

static void rv3_addr_off(Rv32Ctx *C, int rd, int base, int32_t off) {
    if (off >= -2048 && off <= 2047) rv3_addi(C, rd, base, off);
    else {
        int tmp = (rd == base) ? R3_T6 : rd;
        rv3_li32(C, tmp, (uint32_t)off);
        emit32(C, r3_r(0x00, tmp, base, 0, rd, 0x33));
    }
}

static void rv3_lw(Rv32Ctx *C, int rd, int base, int32_t off) {
    if (off >= -2048 && off <= 2047) emit32(C, r3_i(off, base, 2, rd, 0x03));
    else { rv3_addr_off(C, R3_T5, base, off); emit32(C, r3_i(0, R3_T5, 2, rd, 0x03)); }
}
static void rv3_sw(Rv32Ctx *C, int val, int base, int32_t off) {
    if (off >= -2048 && off <= 2047) emit32(C, r3_s(off, val, base, 2, 0x23));
    else { rv3_addr_off(C, R3_T5, base, off); emit32(C, r3_s(0, val, R3_T5, 2, 0x23)); }
}
static void rv3_ld64(Rv32Ctx *C, int rlo, int rhi, int base, int32_t off) {
    if (rlo == base) { rv3_lw(C, rhi, base, off + 4); rv3_lw(C, rlo, base, off); }
    else             { rv3_lw(C, rlo, base, off);     rv3_lw(C, rhi, base, off + 4); }
}
static void rv3_st64(Rv32Ctx *C, int rlo, int rhi, int base, int32_t off) {
    rv3_sw(C, rlo, base, off);
    rv3_sw(C, rhi, base, off + 4);
}

static inline int vreg_off(int v) { return -8 * (v + 1); }
static inline int loc_off(int s)  { return -64 - 8 * (s + 1); }
static void ld_v(Rv32Ctx *C, int rlo, int rhi, int v) { rv3_ld64(C, rlo, rhi, R3_FP, vreg_off(v)); }
static void st_v(Rv32Ctx *C, int v, int rlo, int rhi) { rv3_st64(C, rlo, rhi, R3_FP, vreg_off(v)); }

static void emit_call_hlp(Rv32Ctx *C, int id) {
    push_fix(&C->hlp_fix, &C->nhlp_fix, &C->chlp_fix, (Rv32Fix){ C->code.len, id });
    emit32(C, r3_j(0, R3_RA));
}

static int rv32_sysno(NirSyscallId id) {
    switch (id) {
        case NIR_SYS_READ:       return 63;
        case NIR_SYS_WRITE:      return 64;
        case NIR_SYS_OPENAT:     return 56;
        case NIR_SYS_CLOSE:      return 57;
        case NIR_SYS_EXIT_GROUP: return 94;
        case NIR_SYS_MKDIRAT:    return 34;
        case NIR_SYS_UNLINKAT:   return 35;
        case NIR_SYS_RENAMEAT:   return 38;
        case NIR_SYS_FCHMODAT:   return 53;
        case NIR_SYS_FSTATAT:    return 79;
        case NIR_SYS_GETDENTS64: return 61;
        case NIR_SYS_PIPE2:      return 59;
        case NIR_SYS_CLONE:      return 220;
        case NIR_SYS_DUP3:       return 24;
        case NIR_SYS_EXECVE:     return 221;
        case NIR_SYS_WAIT4:      return 260;
        case NIR_SYS_SOCKET:     return 198;
        case NIR_SYS_CONNECT:    return 203;
        default:                 return -1;
    }
}

/* Helpers for RV32 64-bit divmod and i64 <-> f64 */
static void emit_helpers_rv32(Rv32Ctx *C) {
    /* 0: __hlp_udivmod64(a0=nlo, a1=nhi, a2=dlo, a3=dhi) -> quot(a0,a1), rem(a2,a3) */
    C->hlp_udivmod64 = C->code.len;
    /* t0,t1 = rem = 0; a4,a5 = n/quot; a6,a7 = d; t2 = 64 */
    rv3_mov(C, R3_A4, R3_A0); rv3_mov(C, R3_A5, R3_A1);
    rv3_mov(C, R3_A6, R3_A2); rv3_mov(C, R3_A7, R3_A3);
    rv3_addi(C, R3_T0, R3_ZERO, 0);
    rv3_addi(C, R3_T1, R3_ZERO, 0);
    rv3_addi(C, R3_T2, R3_ZERO, 64);

    size_t uloop = C->code.len;
    /* Shift (t1:t0:a5:a4) left by 1 */
    emit32(C, r3_i(31, R3_T0, 5, R3_T3, 0x13));          /* srli t3, t0, 31 */
    emit32(C, r3_i(1, R3_T1, 1, R3_T1, 0x13));           /* slli t1, t1, 1 */
    emit32(C, r3_r(0x00, R3_T3, R3_T1, 6, R3_T1, 0x33)); /* or t1, t1, t3 */
    emit32(C, r3_i(31, R3_A5, 5, R3_T3, 0x13));
    emit32(C, r3_i(1, R3_T0, 1, R3_T0, 0x13));
    emit32(C, r3_r(0x00, R3_T3, R3_T0, 6, R3_T0, 0x33));
    emit32(C, r3_i(31, R3_A4, 5, R3_T3, 0x13));
    emit32(C, r3_i(1, R3_A5, 1, R3_A5, 0x13));
    emit32(C, r3_r(0x00, R3_T3, R3_A5, 6, R3_A5, 0x33));
    emit32(C, r3_i(1, R3_A4, 1, R3_A4, 0x13));
    /* Check if (t1,t0) >= (a7,a6):
       if t1 <u a7 -> skip; if t1 == a7 && t0 <u a6 -> skip */
    size_t br_skip1 = C->code.len; emit32(C, r3_b(0, R3_A7, R3_T1, 6)); /* bltu t1, a7, skip */
    size_t br_sub   = C->code.len; emit32(C, r3_b(0, R3_A7, R3_T1, 1)); /* bne  t1, a7, do_sub */
    size_t br_skip2 = C->code.len; emit32(C, r3_b(0, R3_A6, R3_T0, 6)); /* bltu t0, a6, skip */
    size_t lbl_sub  = C->code.len;
    emit32(C, r3_r(0x00, R3_A6, R3_T0, 3, R3_T3, 0x33)); /* sltu borrow = t0 < a6 */
    emit32(C, r3_r(0x20, R3_A6, R3_T0, 0, R3_T0, 0x33)); /* t0 -= a6 */
    emit32(C, r3_r(0x20, R3_A7, R3_T1, 0, R3_T1, 0x33)); /* t1 -= a7 */
    emit32(C, r3_r(0x20, R3_T3, R3_T1, 0, R3_T1, 0x33)); /* t1 -= borrow */
    emit32(C, r3_i(1, R3_A4, 6, R3_A4, 0x13));           /* ori a4, a4, 1 */
    size_t lbl_skip = C->code.len;
    rv3_addi(C, R3_T2, R3_T2, -1);
    emit32(C, r3_b((int32_t)((int64_t)uloop - (int64_t)C->code.len), R3_ZERO, R3_T2, 1)); /* bne t2, zero, uloop */
    rv3_mov(C, R3_A0, R3_A4); rv3_mov(C, R3_A1, R3_A5);
    rv3_mov(C, R3_A2, R3_T0); rv3_mov(C, R3_A3, R3_T1);
    emit32(C, r3_i(0, R3_RA, 0, R3_ZERO, 0x67));
    patch_u32(&C->code, br_skip1, r3_b((int32_t)(lbl_skip - br_skip1), R3_A7, R3_T1, 6));
    patch_u32(&C->code, br_sub,   r3_b((int32_t)(lbl_sub  - br_sub),   R3_A7, R3_T1, 1));
    patch_u32(&C->code, br_skip2, r3_b((int32_t)(lbl_skip - br_skip2), R3_A6, R3_T0, 6));

    /* 1: __hlp_sdivmod64(a0..a3) */
    C->hlp_sdivmod64 = C->code.len;
    rv3_addi(C, R3_SP, R3_SP, -16);
    rv3_sw(C, R3_RA, R3_SP, 0);
    /* t4 = n_neg (a1 < 0), t5 = q_neg ((a1 ^ a3) < 0) */
    emit32(C, r3_i(31, R3_A1, 5, R3_T4, 0x13));
    emit32(C, r3_r(0x00, R3_A3, R3_A1, 4, R3_T5, 0x33));
    emit32(C, r3_i(31, R3_T5, 5, R3_T5, 0x13));
    rv3_sw(C, R3_T4, R3_SP, 4);
    rv3_sw(C, R3_T5, R3_SP, 8);
    /* if n_neg: negate (a0, a1) */
    size_t s_np = C->code.len; emit32(C, r3_b(0, R3_ZERO, R3_T4, 0)); /* beq t4, 0, + */
    emit32(C, r3_r(0x20, R3_A0, R3_ZERO, 0, R3_A0, 0x33));
    emit32(C, r3_r(0x00, R3_A0, R3_ZERO, 3, R3_T3, 0x33)); /* borrow = (0 <u a0) */
    emit32(C, r3_r(0x20, R3_A1, R3_ZERO, 0, R3_A1, 0x33));
    emit32(C, r3_r(0x20, R3_T3, R3_A1, 0, R3_A1, 0x33));
    patch_u32(&C->code, s_np, r3_b((int32_t)(C->code.len - s_np), R3_ZERO, R3_T4, 0));
    /* if d_neg: negate (a2, a3) */
    emit32(C, r3_i(31, R3_A3, 5, R3_T6, 0x13));
    size_t s_dp = C->code.len; emit32(C, r3_b(0, R3_ZERO, R3_T6, 0));
    emit32(C, r3_r(0x20, R3_A2, R3_ZERO, 0, R3_A2, 0x33));
    emit32(C, r3_r(0x00, R3_A2, R3_ZERO, 3, R3_T3, 0x33));
    emit32(C, r3_r(0x20, R3_A3, R3_ZERO, 0, R3_A3, 0x33));
    emit32(C, r3_r(0x20, R3_T3, R3_A3, 0, R3_A3, 0x33));
    patch_u32(&C->code, s_dp, r3_b((int32_t)(C->code.len - s_dp), R3_ZERO, R3_T6, 0));
    /* call udivmod64 */
    emit32(C, r3_j((int32_t)((int64_t)C->hlp_udivmod64 - (int64_t)C->code.len), R3_RA));
    rv3_lw(C, R3_T4, R3_SP, 4);
    rv3_lw(C, R3_T5, R3_SP, 8);
    /* if q_neg: negate (a0, a1) */
    size_t s_qp = C->code.len; emit32(C, r3_b(0, R3_ZERO, R3_T5, 0));
    emit32(C, r3_r(0x20, R3_A0, R3_ZERO, 0, R3_A0, 0x33));
    emit32(C, r3_r(0x00, R3_A0, R3_ZERO, 3, R3_T3, 0x33));
    emit32(C, r3_r(0x20, R3_A1, R3_ZERO, 0, R3_A1, 0x33));
    emit32(C, r3_r(0x20, R3_T3, R3_A1, 0, R3_A1, 0x33));
    patch_u32(&C->code, s_qp, r3_b((int32_t)(C->code.len - s_qp), R3_ZERO, R3_T5, 0));
    /* if n_neg: negate (a2, a3) */
    size_t s_rp = C->code.len; emit32(C, r3_b(0, R3_ZERO, R3_T4, 0));
    emit32(C, r3_r(0x20, R3_A2, R3_ZERO, 0, R3_A2, 0x33));
    emit32(C, r3_r(0x00, R3_A2, R3_ZERO, 3, R3_T3, 0x33));
    emit32(C, r3_r(0x20, R3_A3, R3_ZERO, 0, R3_A3, 0x33));
    emit32(C, r3_r(0x20, R3_T3, R3_A3, 0, R3_A3, 0x33));
    patch_u32(&C->code, s_rp, r3_b((int32_t)(C->code.len - s_rp), R3_ZERO, R3_T4, 0));
    rv3_lw(C, R3_RA, R3_SP, 0);
    rv3_addi(C, R3_SP, R3_SP, 16);
    emit32(C, r3_i(0, R3_RA, 0, R3_ZERO, 0x67));

    /* 2: __hlp_i2f64(a0=lo, a1=hi) -> double bits in (a0, a1) via RV32D + stack fld/fsd */
    C->hlp_i2f64 = C->code.len;
    rv3_addi(C, R3_SP, R3_SP, -16);
    /* fcvt.d.w f0, a1 (signed hi); fcvt.d.wu f1, a0 (unsigned lo) */
    emit32(C, 0xD2000053u | ((uint32_t)R3_A1 << 15) | (0u << 7)); /* fcvt.d.w f0, a1 */
    emit32(C, 0xD2100053u | ((uint32_t)R3_A0 << 15) | (1u << 7)); /* fcvt.d.wu f1, a0 */
    /* load 4294967296.0 (0x41F00000_00000000) into f2 via stack */
    rv3_li32(C, R3_T0, 0x00000000u); rv3_li32(C, R3_T1, 0x41F00000u);
    rv3_sw(C, R3_T0, R3_SP, 0); rv3_sw(C, R3_T1, R3_SP, 4);
    emit32(C, r3_i(0, R3_SP, 3, 2, 0x07)); /* fld f2, 0(sp) */
    emit32(C, 0x12000053u | (2u << 20) | (0u << 15) | (0u << 7)); /* fmul.d f0, f0, f2 */
    emit32(C, 0x02000053u | (1u << 20) | (0u << 15) | (0u << 7)); /* fadd.d f0, f0, f1 */
    emit32(C, r3_s(0, 0, R3_SP, 3, 0x27)); /* fsd f0, 0(sp) */
    rv3_lw(C, R3_A0, R3_SP, 0); rv3_lw(C, R3_A1, R3_SP, 4);
    rv3_addi(C, R3_SP, R3_SP, 16);
    emit32(C, r3_i(0, R3_RA, 0, R3_ZERO, 0x67));

    /* 3: __hlp_f2i64(a0=lo, a1=hi) -> int64 in (a0, a1) via pure IEEE-754 bit extraction */
    C->hlp_f2i64 = C->code.len;
    /* t4 = sign = a1 >> 31; t0 = exp = ((a1 >> 20) & 0x7FF) - 1023 */
    emit32(C, r3_i(31, R3_A1, 5, R3_T4, 0x13));
    emit32(C, r3_i(20, R3_A1, 5, R3_T0, 0x13));
    emit32(C, r3_i(0x7FF, R3_T0, 7, R3_T0, 0x13)); /* andi t0, t0, 0x7FF */
    rv3_addi(C, R3_T0, R3_T0, -1023);
    size_t f_zero = C->code.len; emit32(C, r3_b(0, R3_ZERO, R3_T0, 4)); /* blt t0, 0, zero */
    /* mant_hi = (a1 & 0xFFFFF) | 0x100000 */
    rv3_li32(C, R3_T1, 0x000FFFFFu);
    emit32(C, r3_r(0x00, R3_T1, R3_A1, 7, R3_A1, 0x33));
    rv3_li32(C, R3_T1, 0x00100000u);
    emit32(C, r3_r(0x00, R3_T1, R3_A1, 6, R3_A1, 0x33));
    rv3_addi(C, R3_T1, R3_ZERO, 52);
    size_t f_shl = C->code.len; emit32(C, r3_b(0, R3_T0, R3_T1, 4)); /* blt 52, exp (exp > 52) -> shl */
    /* sh = 52 - exp */
    emit32(C, r3_r(0x20, R3_T0, R3_T1, 0, R3_T0, 0x33));
    rv3_addi(C, R3_T2, R3_ZERO, 32);
    size_t f_rge32 = C->code.len; emit32(C, r3_b(0, R3_T2, R3_T0, 5)); /* bge t0, 32, rge32 */
    /* sh < 32: if sh == 0 skip shift (since 32-0 = 32 masks to 0 in RV32 sll!) */
    size_t f_shr0 = C->code.len; emit32(C, r3_b(0, R3_ZERO, R3_T0, 0)); /* beq t0, 0, sgn */
    emit32(C, r3_r(0x20, R3_T0, R3_T2, 0, R3_T3, 0x33)); /* t3 = 32 - sh */
    emit32(C, r3_r(0x00, R3_T0, R3_A0, 5, R3_A0, 0x33)); /* a0 >>= sh */
    emit32(C, r3_r(0x00, R3_T3, R3_A1, 1, R3_T3, 0x33)); /* t3 = a1 << (32-sh) */
    emit32(C, r3_r(0x00, R3_T3, R3_A0, 6, R3_A0, 0x33));
    emit32(C, r3_r(0x00, R3_T0, R3_A1, 5, R3_A1, 0x33));
    size_t f_to_sgn1 = C->code.len; emit32(C, r3_j(0, R3_ZERO));
    /* rge32 */
    size_t lbl_rge32 = C->code.len;
    rv3_addi(C, R3_T0, R3_T0, -32);
    emit32(C, r3_r(0x00, R3_T0, R3_A1, 5, R3_A0, 0x33));
    rv3_addi(C, R3_A1, R3_ZERO, 0);
    size_t f_to_sgn2 = C->code.len; emit32(C, r3_j(0, R3_ZERO));
    /* shl: sh = exp - 52 (1..10) */
    size_t lbl_shl = C->code.len;
    rv3_addi(C, R3_T0, R3_T0, -52);
    rv3_addi(C, R3_T2, R3_ZERO, 32);
    emit32(C, r3_r(0x20, R3_T0, R3_T2, 0, R3_T3, 0x33));
    emit32(C, r3_r(0x00, R3_T0, R3_A1, 1, R3_A1, 0x33));
    emit32(C, r3_r(0x00, R3_T3, R3_A0, 5, R3_T3, 0x33));
    emit32(C, r3_r(0x00, R3_T3, R3_A1, 6, R3_A1, 0x33));
    emit32(C, r3_r(0x00, R3_T0, R3_A0, 1, R3_A0, 0x33));
    /* sign */
    size_t lbl_sgn = C->code.len;
    size_t f_pos = C->code.len; emit32(C, r3_b(0, R3_ZERO, R3_T4, 0));
    emit32(C, r3_r(0x20, R3_A0, R3_ZERO, 0, R3_A0, 0x33));
    emit32(C, r3_r(0x00, R3_A0, R3_ZERO, 3, R3_T3, 0x33));
    emit32(C, r3_r(0x20, R3_A1, R3_ZERO, 0, R3_A1, 0x33));
    emit32(C, r3_r(0x20, R3_T3, R3_A1, 0, R3_A1, 0x33));
    patch_u32(&C->code, f_pos, r3_b((int32_t)(C->code.len - f_pos), R3_ZERO, R3_T4, 0));
    emit32(C, r3_i(0, R3_RA, 0, R3_ZERO, 0x67));
    /* zero */
    size_t lbl_zero = C->code.len;
    rv3_addi(C, R3_A0, R3_ZERO, 0); rv3_addi(C, R3_A1, R3_ZERO, 0);
    emit32(C, r3_i(0, R3_RA, 0, R3_ZERO, 0x67));

    patch_u32(&C->code, f_zero,    r3_b((int32_t)(lbl_zero  - f_zero),    R3_ZERO, R3_T0, 4));
    patch_u32(&C->code, f_shl,     r3_b((int32_t)(lbl_shl   - f_shl),     R3_T0,   R3_T1, 4));
    patch_u32(&C->code, f_rge32,   r3_b((int32_t)(lbl_rge32 - f_rge32),   R3_T2,   R3_T0, 5));
    patch_u32(&C->code, f_shr0,    r3_b((int32_t)(lbl_sgn   - f_shr0),    R3_ZERO, R3_T0, 0));
    patch_u32(&C->code, f_to_sgn1, r3_j((int32_t)(lbl_sgn   - f_to_sgn1), R3_ZERO));
    patch_u32(&C->code, f_to_sgn2, r3_j((int32_t)(lbl_sgn   - f_to_sgn2), R3_ZERO));
}

static void emit_func_rv32(Rv32Ctx *C, const NirFunc *f, uint32_t rodata_vaddr) {
    size_t *lbl_off = calloc((size_t)(f->nlabels + 1), sizeof(size_t));
    Rv32Fix *lfix = NULL; int nlfix = 0, clfix = 0;

    /* Prologue: addi sp, sp, -8; sw ra, 4(sp); sw s0, 0(sp); addi s0, sp, 0 */
    rv3_addi(C, R3_SP, R3_SP, -8);
    rv3_sw(C, R3_RA, R3_SP, 4);
    rv3_sw(C, R3_FP, R3_SP, 0);
    rv3_addi(C, R3_FP, R3_SP, 0);

    int frame = ((8 + f->nlocals + f->max_call_args) * 8 + 15) & ~15;
    if (frame > 0) rv3_addr_off(C, R3_SP, R3_SP, -frame);

    for (int i = 0; i < f->nparams; i++) {
        rv3_ld64(C, R3_A0, R3_A1, R3_FP, 8 + i * 8);
        rv3_st64(C, R3_A0, R3_A1, R3_FP, loc_off(i));
    }

    for (size_t ip = 0; ip < f->len; ip++) {
        const NirInst *in = &f->code[ip];
        int d = in->dst, a = in->a, b = in->b;
        switch (in->op) {
        case NIR_NOP: break;
        case NIR_LABEL: lbl_off[in->imm32] = C->code.len; break;
        case NIR_JMP:
            push_fix(&lfix, &nlfix, &clfix, (Rv32Fix){ C->code.len, in->imm32 });
            emit32(C, r3_j(0, R3_ZERO));
            break;
        case NIR_JZ:
            ld_v(C, R3_A0, R3_A1, a);
            emit32(C, r3_r(0x00, R3_A1, R3_A0, 6, R3_A0, 0x33)); /* or a0, a0, a1 */
            emit32(C, r3_b(8, R3_ZERO, R3_A0, 1)); /* bne a0, zero, +8 */
            push_fix(&lfix, &nlfix, &clfix, (Rv32Fix){ C->code.len, in->imm32 });
            emit32(C, r3_j(0, R3_ZERO));
            break;
        case NIR_JNZ:
            ld_v(C, R3_A0, R3_A1, a);
            emit32(C, r3_r(0x00, R3_A1, R3_A0, 6, R3_A0, 0x33));
            emit32(C, r3_b(8, R3_ZERO, R3_A0, 0)); /* beq a0, zero, +8 */
            push_fix(&lfix, &nlfix, &clfix, (Rv32Fix){ C->code.len, in->imm32 });
            emit32(C, r3_j(0, R3_ZERO));
            break;
        case NIR_ARG:
            ld_v(C, R3_A0, R3_A1, a);
            rv3_st64(C, R3_A0, R3_A1, R3_SP, in->imm32 * 8);
            break;
        case NIR_CALL:
            push_fix(&C->fn_fix, &C->nfn_fix, &C->cfn_fix, (Rv32Fix){ C->code.len, in->imm32 });
            emit32(C, r3_j(0, R3_RA));
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_RET:
            ld_v(C, R3_A0, R3_A1, a);
            rv3_mov(C, R3_SP, R3_FP);
            rv3_lw(C, R3_RA, R3_SP, 4);
            rv3_lw(C, R3_FP, R3_SP, 0);
            rv3_addi(C, R3_SP, R3_SP, 8);
            emit32(C, r3_i(0, R3_RA, 0, R3_ZERO, 0x67));
            break;
        case NIR_MOV:
            ld_v(C, R3_A0, R3_A1, a); st_v(C, d, R3_A0, R3_A1); break;
        case NIR_IMM64:
            rv3_li32(C, R3_A0, (uint32_t)((uint64_t)in->imm64 & 0xFFFFFFFFu));
            rv3_li32(C, R3_A1, (uint32_t)((uint64_t)in->imm64 >> 32));
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_RODATA_ADDR:
            rv3_li32(C, R3_A0, rodata_vaddr + (uint32_t)in->imm32);
            rv3_addi(C, R3_A1, R3_ZERO, 0);
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_BSS_ADDR:
            rv3_addr_off(C, R3_A0, R3_BSS, in->imm32);
            rv3_addi(C, R3_A1, R3_ZERO, 0);
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_LOAD_LOCAL:
            rv3_ld64(C, R3_A0, R3_A1, R3_FP, loc_off(in->imm32)); st_v(C, d, R3_A0, R3_A1); break;
        case NIR_STORE_LOCAL:
            ld_v(C, R3_A0, R3_A1, a); rv3_st64(C, R3_A0, R3_A1, R3_FP, loc_off(in->imm32)); break;
        case NIR_LOAD_GLOBAL:
            rv3_ld64(C, R3_A0, R3_A1, R3_BSS, (int32_t)NIR_BSS_GLOBALS + in->imm32 * 8);
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_STORE_GLOBAL:
            ld_v(C, R3_A0, R3_A1, a);
            rv3_st64(C, R3_A0, R3_A1, R3_BSS, (int32_t)NIR_BSS_GLOBALS + in->imm32 * 8);
            break;
        case NIR_LOAD8U:
            ld_v(C, R3_A2, R3_A3, a); rv3_addr_off(C, R3_A2, R3_A2, in->imm32);
            emit32(C, r3_i(0, R3_A2, 4, R3_A0, 0x03)); /* lbu */
            rv3_addi(C, R3_A1, R3_ZERO, 0);
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_LOAD32U:
            ld_v(C, R3_A2, R3_A3, a); rv3_lw(C, R3_A0, R3_A2, in->imm32);
            rv3_addi(C, R3_A1, R3_ZERO, 0);
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_LOAD64:
            ld_v(C, R3_A2, R3_A3, a); rv3_ld64(C, R3_A0, R3_A1, R3_A2, in->imm32);
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_STORE8:
            ld_v(C, R3_A2, R3_A3, a); ld_v(C, R3_A0, R3_A1, b);
            rv3_addr_off(C, R3_A2, R3_A2, in->imm32);
            emit32(C, r3_s(0, R3_A0, R3_A2, 0, 0x23)); /* sb */
            break;
        case NIR_STORE16:
            ld_v(C, R3_A2, R3_A3, a); ld_v(C, R3_A0, R3_A1, b);
            rv3_addr_off(C, R3_A2, R3_A2, in->imm32);
            emit32(C, r3_s(0, R3_A0, R3_A2, 1, 0x23)); /* sh */
            break;
        case NIR_STORE32:
            ld_v(C, R3_A2, R3_A3, a); ld_v(C, R3_A0, R3_A1, b);
            rv3_sw(C, R3_A0, R3_A2, in->imm32);
            break;
        case NIR_STORE64:
            ld_v(C, R3_A2, R3_A3, a); ld_v(C, R3_A0, R3_A1, b);
            rv3_st64(C, R3_A0, R3_A1, R3_A2, in->imm32);
            break;

        /* 64-bit integer ALU */
        case NIR_ADD:
            ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b);
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 0, R3_T0, 0x33)); /* t0 = a0 + a2 */
            emit32(C, r3_r(0x00, R3_A0, R3_T0, 3, R3_T1, 0x33)); /* carry = t0 <u a0 */
            emit32(C, r3_r(0x00, R3_A3, R3_A1, 0, R3_A1, 0x33));
            emit32(C, r3_r(0x00, R3_T1, R3_A1, 0, R3_A1, 0x33));
            st_v(C, d, R3_T0, R3_A1);
            break;
        case NIR_SUB:
            ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b);
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 3, R3_T1, 0x33)); /* borrow = a0 <u a2 */
            emit32(C, r3_r(0x20, R3_A2, R3_A0, 0, R3_A0, 0x33));
            emit32(C, r3_r(0x20, R3_A3, R3_A1, 0, R3_A1, 0x33));
            emit32(C, r3_r(0x20, R3_T1, R3_A1, 0, R3_A1, 0x33));
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_MUL:
            ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b);
            emit32(C, r3_r(0x01, R3_A2, R3_A0, 0, R3_T0, 0x33)); /* mul t0, a0, a2 */
            emit32(C, r3_r(0x01, R3_A2, R3_A0, 3, R3_T1, 0x33)); /* mulhu t1, a0, a2 */
            emit32(C, r3_r(0x01, R3_A3, R3_A0, 0, R3_T2, 0x33)); /* mul t2, a0, a3 */
            emit32(C, r3_r(0x00, R3_T2, R3_T1, 0, R3_T1, 0x33));
            emit32(C, r3_r(0x01, R3_A2, R3_A1, 0, R3_T2, 0x33)); /* mul t2, a1, a2 */
            emit32(C, r3_r(0x00, R3_T2, R3_T1, 0, R3_T1, 0x33));
            st_v(C, d, R3_T0, R3_T1);
            break;
        case NIR_SDIV: ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b); emit_call_hlp(C, 1); st_v(C, d, R3_A0, R3_A1); break;
        case NIR_SMOD: ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b); emit_call_hlp(C, 1); st_v(C, d, R3_A2, R3_A3); break;
        case NIR_UDIV: ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b); emit_call_hlp(C, 0); st_v(C, d, R3_A0, R3_A1); break;
        case NIR_UMOD: ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b); emit_call_hlp(C, 0); st_v(C, d, R3_A2, R3_A3); break;
        case NIR_NEG:
            ld_v(C, R3_A0, R3_A1, a);
            emit32(C, r3_r(0x20, R3_A0, R3_ZERO, 0, R3_A0, 0x33));
            emit32(C, r3_r(0x00, R3_A0, R3_ZERO, 3, R3_T0, 0x33));
            emit32(C, r3_r(0x20, R3_A1, R3_ZERO, 0, R3_A1, 0x33));
            emit32(C, r3_r(0x20, R3_T0, R3_A1, 0, R3_A1, 0x33));
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_AND:
            ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b);
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 7, R3_A0, 0x33));
            emit32(C, r3_r(0x00, R3_A3, R3_A1, 7, R3_A1, 0x33));
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_OR:
            ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b);
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 6, R3_A0, 0x33));
            emit32(C, r3_r(0x00, R3_A3, R3_A1, 6, R3_A1, 0x33));
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_XOR:
            ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b);
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 4, R3_A0, 0x33));
            emit32(C, r3_r(0x00, R3_A3, R3_A1, 4, R3_A1, 0x33));
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_NOT:
            ld_v(C, R3_A0, R3_A1, a);
            emit32(C, r3_i(-1, R3_A0, 4, R3_A0, 0x13));
            emit32(C, r3_i(-1, R3_A1, 4, R3_A1, 0x13));
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_SHL: {
            ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b);
            emit32(C, r3_i(63, R3_A2, 7, R3_A2, 0x13));
            size_t b0 = C->code.len; emit32(C, r3_b(0, R3_ZERO, R3_A2, 0)); /* sh == 0 -> done */
            rv3_addi(C, R3_T0, R3_ZERO, 32);
            size_t bge = C->code.len; emit32(C, r3_b(0, R3_T0, R3_A2, 5)); /* bge a2, 32 */
            emit32(C, r3_r(0x20, R3_A2, R3_T0, 0, R3_T1, 0x33)); /* 32 - sh */
            emit32(C, r3_r(0x00, R3_A2, R3_A1, 1, R3_A1, 0x33));
            emit32(C, r3_r(0x00, R3_T1, R3_A0, 5, R3_T2, 0x33));
            emit32(C, r3_r(0x00, R3_T2, R3_A1, 6, R3_A1, 0x33));
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 1, R3_A0, 0x33));
            size_t bdone = C->code.len; emit32(C, r3_j(0, R3_ZERO));
            size_t lge = C->code.len;
            rv3_addi(C, R3_A2, R3_A2, -32);
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 1, R3_A1, 0x33));
            rv3_addi(C, R3_A0, R3_ZERO, 0);
            size_t ldone = C->code.len;
            patch_u32(&C->code, b0,    r3_b((int32_t)(ldone - b0),  R3_ZERO, R3_A2, 0));
            patch_u32(&C->code, bge,   r3_b((int32_t)(lge   - bge), R3_T0,   R3_A2, 5));
            patch_u32(&C->code, bdone, r3_j((int32_t)(ldone - bdone), R3_ZERO));
            st_v(C, d, R3_A0, R3_A1);
            break;
        }
        case NIR_SHR: {
            ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b);
            emit32(C, r3_i(63, R3_A2, 7, R3_A2, 0x13));
            size_t b0 = C->code.len; emit32(C, r3_b(0, R3_ZERO, R3_A2, 0));
            rv3_addi(C, R3_T0, R3_ZERO, 32);
            size_t bge = C->code.len; emit32(C, r3_b(0, R3_T0, R3_A2, 5));
            emit32(C, r3_r(0x20, R3_A2, R3_T0, 0, R3_T1, 0x33));
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 5, R3_A0, 0x33));
            emit32(C, r3_r(0x00, R3_T1, R3_A1, 1, R3_T2, 0x33));
            emit32(C, r3_r(0x00, R3_T2, R3_A0, 6, R3_A0, 0x33));
            emit32(C, r3_r(0x00, R3_A2, R3_A1, 5, R3_A1, 0x33));
            size_t bdone = C->code.len; emit32(C, r3_j(0, R3_ZERO));
            size_t lge = C->code.len;
            rv3_addi(C, R3_A2, R3_A2, -32);
            emit32(C, r3_r(0x00, R3_A2, R3_A1, 5, R3_A0, 0x33));
            rv3_addi(C, R3_A1, R3_ZERO, 0);
            size_t ldone = C->code.len;
            patch_u32(&C->code, b0,    r3_b((int32_t)(ldone - b0),  R3_ZERO, R3_A2, 0));
            patch_u32(&C->code, bge,   r3_b((int32_t)(lge   - bge), R3_T0,   R3_A2, 5));
            patch_u32(&C->code, bdone, r3_j((int32_t)(ldone - bdone), R3_ZERO));
            st_v(C, d, R3_A0, R3_A1);
            break;
        }
        case NIR_SAR: {
            ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b);
            emit32(C, r3_i(63, R3_A2, 7, R3_A2, 0x13));
            size_t b0 = C->code.len; emit32(C, r3_b(0, R3_ZERO, R3_A2, 0));
            rv3_addi(C, R3_T0, R3_ZERO, 32);
            size_t bge = C->code.len; emit32(C, r3_b(0, R3_T0, R3_A2, 5));
            emit32(C, r3_r(0x20, R3_A2, R3_T0, 0, R3_T1, 0x33));
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 5, R3_A0, 0x33));
            emit32(C, r3_r(0x00, R3_T1, R3_A1, 1, R3_T2, 0x33));
            emit32(C, r3_r(0x00, R3_T2, R3_A0, 6, R3_A0, 0x33));
            emit32(C, r3_r(0x20, R3_A2, R3_A1, 5, R3_A1, 0x33));
            size_t bdone = C->code.len; emit32(C, r3_j(0, R3_ZERO));
            size_t lge = C->code.len;
            rv3_addi(C, R3_A2, R3_A2, -32);
            emit32(C, r3_r(0x20, R3_A2, R3_A1, 5, R3_A0, 0x33));
            emit32(C, r3_i(31 | (0x20 << 5), R3_A1, 5, R3_A1, 0x13)); /* srai a1, a1, 31 */
            size_t ldone = C->code.len;
            patch_u32(&C->code, b0,    r3_b((int32_t)(ldone - b0),  R3_ZERO, R3_A2, 0));
            patch_u32(&C->code, bge,   r3_b((int32_t)(lge   - bge), R3_T0,   R3_A2, 5));
            patch_u32(&C->code, bdone, r3_j((int32_t)(ldone - bdone), R3_ZERO));
            st_v(C, d, R3_A0, R3_A1);
            break;
        }
        case NIR_ROR32:
            ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b);
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 5, R3_T0, 0x33));      /* srl t0, a0, a2 */
            emit32(C, r3_r(0x20, R3_A2, R3_ZERO, 0, R3_T1, 0x33));    /* sub t1, 0, a2 */
            emit32(C, r3_r(0x00, R3_T1, R3_A0, 1, R3_T1, 0x33));      /* sll t1, a0, t1 */
            emit32(C, r3_r(0x00, R3_T1, R3_T0, 6, R3_A0, 0x33));      /* or a0, t0, t1 */
            rv3_addi(C, R3_A1, R3_ZERO, 0);
            st_v(C, d, R3_A0, R3_A1);
            break;

        /* 64-bit integer comparisons */
        case NIR_EQ:
            ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b);
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 4, R3_A0, 0x33));
            emit32(C, r3_r(0x00, R3_A3, R3_A1, 4, R3_A1, 0x33));
            emit32(C, r3_r(0x00, R3_A1, R3_A0, 6, R3_A0, 0x33));
            emit32(C, r3_i(1, R3_A0, 3, R3_A0, 0x13)); /* sltiu */
            rv3_addi(C, R3_A1, R3_ZERO, 0);
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_NE:
            ld_v(C, R3_A0, R3_A1, a); ld_v(C, R3_A2, R3_A3, b);
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 4, R3_A0, 0x33));
            emit32(C, r3_r(0x00, R3_A3, R3_A1, 4, R3_A1, 0x33));
            emit32(C, r3_r(0x00, R3_A1, R3_A0, 6, R3_A0, 0x33));
            emit32(C, r3_r(0x00, R3_A0, R3_ZERO, 3, R3_A0, 0x33)); /* sltu */
            rv3_addi(C, R3_A1, R3_ZERO, 0);
            st_v(C, d, R3_A0, R3_A1);
            break;
        case NIR_LT: case NIR_ULT: case NIR_GE: case NIR_GT: case NIR_LE: {
            int swap = (in->op == NIR_GT || in->op == NIR_LE);
            int inv  = (in->op == NIR_GE || in->op == NIR_LE);
            int uns  = (in->op == NIR_ULT);
            ld_v(C, R3_A0, R3_A1, swap ? b : a);
            ld_v(C, R3_A2, R3_A3, swap ? a : b);
            /* res = (hi1 < hi2) || ((hi1 == hi2) && (lo1 <u lo2)) */
            emit32(C, r3_r(0x00, R3_A3, R3_A1, uns ? 3 : 2, R3_T0, 0x33)); /* t0 = hi1 < hi2 */
            emit32(C, r3_r(0x00, R3_A3, R3_A1, 4, R3_T1, 0x33));           /* xor */
            emit32(C, r3_i(1, R3_T1, 3, R3_T1, 0x13));                     /* t1 = (hi1 == hi2) */
            emit32(C, r3_r(0x00, R3_A2, R3_A0, 3, R3_T2, 0x33));           /* t2 = lo1 <u lo2 */
            emit32(C, r3_r(0x00, R3_T2, R3_T1, 7, R3_T1, 0x33));           /* t1 &= t2 */
            emit32(C, r3_r(0x00, R3_T1, R3_T0, 6, R3_A0, 0x33));           /* a0 = t0 | t1 */
            if (inv) emit32(C, r3_i(1, R3_A0, 4, R3_A0, 0x13));
            rv3_addi(C, R3_A1, R3_ZERO, 0);
            st_v(C, d, R3_A0, R3_A1);
            break;
        }

        /* IEEE-754 Float64 (RV32D: load directly from vreg stack slot with FLD/FSD!) */
        case NIR_FADD: case NIR_FSUB: case NIR_FMUL: case NIR_FDIV: {
            emit32(C, r3_i(vreg_off(a), R3_FP, 3, 0, 0x07)); /* fld f0, vreg(a)(fp) */
            emit32(C, r3_i(vreg_off(b), R3_FP, 3, 1, 0x07)); /* fld f1, vreg(b)(fp) */
            uint32_t fop = in->op == NIR_FADD ? 0x02000053u :
                           in->op == NIR_FSUB ? 0x0A000053u :
                           in->op == NIR_FMUL ? 0x12000053u : 0x1A000053u;
            emit32(C, fop | (1u << 20) | (0u << 15) | (0u << 7));
            emit32(C, r3_s(vreg_off(d), 0, R3_FP, 3, 0x27)); /* fsd f0, vreg(d)(fp) */
            break;
        }
        case NIR_FNEG:
            emit32(C, r3_i(vreg_off(a), R3_FP, 3, 0, 0x07));
            emit32(C, 0x22001053u); /* fsgnjn.d f0, f0, f0 */
            emit32(C, r3_s(vreg_off(d), 0, R3_FP, 3, 0x27));
            break;
        case NIR_FSQRT:
            emit32(C, r3_i(vreg_off(a), R3_FP, 3, 0, 0x07));
            emit32(C, 0x5A000053u); /* fsqrt.d f0, f0 */
            emit32(C, r3_s(vreg_off(d), 0, R3_FP, 3, 0x27));
            break;
        case NIR_I2F:
            ld_v(C, R3_A0, R3_A1, a); emit_call_hlp(C, 2); st_v(C, d, R3_A0, R3_A1); break;
        case NIR_F2I:
            ld_v(C, R3_A0, R3_A1, a); emit_call_hlp(C, 3); st_v(C, d, R3_A0, R3_A1); break;
        case NIR_FEQ: case NIR_FNE: case NIR_FLT: case NIR_FLE: case NIR_FGT: case NIR_FGE:
            emit32(C, r3_i(vreg_off(a), R3_FP, 3, 0, 0x07));
            emit32(C, r3_i(vreg_off(b), R3_FP, 3, 1, 0x07));
            if (in->op == NIR_FEQ)      emit32(C, 0xA2002053u | (1u << 20) | (0u << 15) | ((uint32_t)R3_A0 << 7));
            else if (in->op == NIR_FNE) { emit32(C, 0xA2002053u | (1u << 20) | (0u << 15) | ((uint32_t)R3_A0 << 7)); emit32(C, r3_i(1, R3_A0, 4, R3_A0, 0x13)); }
            else if (in->op == NIR_FLT) emit32(C, 0xA2001053u | (1u << 20) | (0u << 15) | ((uint32_t)R3_A0 << 7));
            else if (in->op == NIR_FLE) emit32(C, 0xA2000053u | (1u << 20) | (0u << 15) | ((uint32_t)R3_A0 << 7));
            else if (in->op == NIR_FGT) emit32(C, 0xA2001053u | (0u << 20) | (1u << 15) | ((uint32_t)R3_A0 << 7));
            else                        emit32(C, 0xA2000053u | (0u << 20) | (1u << 15) | ((uint32_t)R3_A0 << 7));
            rv3_addi(C, R3_A1, R3_ZERO, 0);
            st_v(C, d, R3_A0, R3_A1);
            break;

        /* Linux RV32 Syscall */
        case NIR_SYSCALL:
            for (int si = 0; si < in->sz && si < 6; si++)
                rv3_lw(C, R3_A0 + si, R3_SP, si * 8);
            rv3_li32(C, R3_A7, (uint32_t)rv32_sysno((NirSyscallId)in->imm32));
            emit32(C, 0x00000073u); /* ecall */
            emit32(C, r3_i(31 | (0x20 << 5), R3_A0, 5, R3_A1, 0x13)); /* srai a1, a0, 31 */
            st_v(C, d, R3_A0, R3_A1);
            break;
        }
    }

    for (int i = 0; i < nlfix; i++) {
        int32_t delta = (int32_t)((int64_t)lbl_off[lfix[i].target] - (int64_t)lfix[i].pos);
        patch_u32(&C->code, lfix[i].pos, r3_j(delta, R3_ZERO));
    }

    free(lbl_off);
    free(lfix);
}

int nir_emit_riscv32(const NirModule *m, const char *out_path, char *err, size_t err_size) {
    Rv32Ctx C;
    memset(&C, 0, sizeof(C));
    buf_init(&C.code);
    C.func_off = calloc((size_t)m->nfuncs, sizeof(size_t));

    C.rodata_off = 0;
    buf_bytes(&C.code, m->rodata.data, m->rodata.len);
    while (C.code.len & 7u) buf_u8(&C.code, 0);
    uint32_t rodata_vaddr = NIR_TEXT_BASE + (uint32_t)elf_text_offset_32() + (uint32_t)C.rodata_off;

    size_t entry_off = C.code.len;
    rv3_li32(&C, R3_BSS, NIR_BSS_BASE);
    rv3_lw(&C, R3_A0, R3_SP, 0);
    rv3_addi(&C, R3_A1, R3_ZERO, 0);
    rv3_st64(&C, R3_A0, R3_A1, R3_BSS, NIR_BSS_ARGC);
    rv3_addi(&C, R3_A0, R3_SP, 4);
    rv3_st64(&C, R3_A0, R3_A1, R3_BSS, NIR_BSS_ARGV);
    push_fix(&C.fn_fix, &C.nfn_fix, &C.cfn_fix, (Rv32Fix){ C.code.len, m->entry_func });
    emit32(&C, r3_j(0, R3_RA));
    rv3_addi(&C, R3_A0, R3_ZERO, 0);
    rv3_addi(&C, R3_A7, R3_ZERO, 94);
    emit32(&C, 0x00000073u);

    for (int i = 0; i < m->nfuncs; i++) {
        if (!m->funcs[i].used) continue;
        C.func_off[i] = C.code.len;
        emit_func_rv32(&C, &m->funcs[i], rodata_vaddr);
    }

    emit_helpers_rv32(&C);

    for (int i = 0; i < C.nfn_fix; i++) {
        int32_t delta = (int32_t)((int64_t)C.func_off[C.fn_fix[i].target] - (int64_t)C.fn_fix[i].pos);
        patch_u32(&C.code, C.fn_fix[i].pos, r3_j(delta, R3_RA));
    }
    size_t hlps[4] = { C.hlp_udivmod64, C.hlp_sdivmod64, C.hlp_i2f64, C.hlp_f2i64 };
    for (int i = 0; i < C.nhlp_fix; i++) {
        int32_t delta = (int32_t)((int64_t)hlps[C.hlp_fix[i].target] - (int64_t)C.hlp_fix[i].pos);
        patch_u32(&C.code, C.hlp_fix[i].pos, r3_j(delta, R3_RA));
    }

    int rc = elf_write_32(out_path, &C.code, entry_off,
                          SUB_EM_RISCV, SUB_EF_RISCV_FLOAT_ABI_DBL,
                          NIR_TEXT_BASE, NIR_BSS_BASE, NIR_BSS_SIZE);
    if (rc != 0 && err && err_size)
        snprintf(err, err_size, "riscv32 backend: failed to write ELF32 '%s'", out_path);

    free(C.func_off);
    free(C.fn_fix);
    free(C.hlp_fix);
    buf_free(&C.code);
    return rc;
}

int rv32_native_compile(ASTNode *program, const char *out_path, char *err, size_t err_size) {
    NirModule m;
    if (nir_lower_program(program, &m) != 0) {
        if (err && err_size) snprintf(err, err_size, "riscv32 backend: %s", m.err);
        nir_module_free(&m);
        return 1;
    }
    int rc = nir_emit_riscv32(&m, out_path, err, err_size);
    nir_module_free(&m);
    return rc;
}
