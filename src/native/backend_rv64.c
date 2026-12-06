/* ========================================
   SUB Language - Native RISC-V 64 (RV64IMAFD) Linux Machine-Code Backend
   Lowers NIR directly to static ELF64 (EM_RISCV) with zero GCC/as/ld.
   ======================================== */

#include "nir.h"
#include "elf_writer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* RISC-V registers:
   V0..V7 -> a0..a7 (x10..x17)
   Scratch -> t0..t6 (x5, x6, x7, x28, x29, x30, x31)
   FP -> s0 (x8), BSS base -> s1 (x9), RA -> x1, SP -> x2, ZERO -> x0 */
enum {
    R_ZERO = 0, R_RA = 1, R_SP = 2,
    R_T0 = 5, R_T1 = 6, R_T2 = 7,
    R_FP = 8, R_BSS = 9,
    R_A0 = 10, R_A7 = 17,
    R_T3 = 28, R_T4 = 29, R_T5 = 30, R_T6 = 31
};

static inline int rv_vreg(int v) { return R_A0 + v; }

typedef struct {
    size_t pos;
    int    target;
    int    kind;   /* 0=JAL(label), 1=BEQ_Z(label), 2=BNE_Z(label), 3=CALL(func) */
    uint8_t reg;
} Rv64Fix;

typedef struct {
    Buf     code;
    size_t  rodata_off;
    size_t *func_off;
    Rv64Fix *fn_fix; int nfn_fix, cfn_fix;
} Rv64Ctx;

static void emit32(Rv64Ctx *C, uint32_t ins) { buf_u32(&C->code, ins); }

static uint32_t enc_r(uint32_t f7, int rs2, int rs1, uint32_t f3, int rd, uint32_t opc) {
    return (f7 << 25) | ((uint32_t)rs2 << 20) | ((uint32_t)rs1 << 15) | (f3 << 12) | ((uint32_t)rd << 7) | opc;
}
static uint32_t enc_i(int32_t imm, int rs1, uint32_t f3, int rd, uint32_t opc) {
    return (((uint32_t)imm & 0xFFFu) << 20) | ((uint32_t)rs1 << 15) | (f3 << 12) | ((uint32_t)rd << 7) | opc;
}
static uint32_t enc_s(int32_t imm, int rs2, int rs1, uint32_t f3, uint32_t opc) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 5) & 0x7Fu) << 25) | ((uint32_t)rs2 << 20) | ((uint32_t)rs1 << 15) | (f3 << 12) | ((u & 0x1Fu) << 7) | opc;
}
static uint32_t enc_b(int32_t imm, int rs2, int rs1, uint32_t f3) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 12) & 1u) << 31) | (((u >> 5) & 0x3Fu) << 25) |
           ((uint32_t)rs2 << 20) | ((uint32_t)rs1 << 15) | (f3 << 12) |
           (((u >> 1) & 0xFu) << 8) | (((u >> 11) & 1u) << 7) | 0x63u;
}
static uint32_t enc_u(uint32_t imm, int rd, uint32_t opc) {
    return (imm & 0xFFFFF000u) | ((uint32_t)rd << 7) | opc;
}
static uint32_t enc_j(int32_t imm, int rd) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 20) & 1u) << 31) | (((u >> 1) & 0x3FFu) << 21) |
           (((u >> 11) & 1u) << 20) | (((u >> 12) & 0xFFu) << 12) |
           ((uint32_t)rd << 7) | 0x6Fu;
}

static void rv_addi(Rv64Ctx *C, int rd, int rs1, int32_t imm) { emit32(C, enc_i(imm, rs1, 0, rd, 0x13)); }
static void rv_mov(Rv64Ctx *C, int rd, int rs1) { if (rd != rs1) rv_addi(C, rd, rs1, 0); }

/* Materialize arbitrary 64-bit constant into rd (clobbers nothing else!) */
static void rv_li64(Rv64Ctx *C, int rd, uint64_t val) {
    int64_t sv = (int64_t)val;
    if (sv >= -2048 && sv <= 2047) {
        rv_addi(C, rd, R_ZERO, (int32_t)sv);
        return;
    }
    if (sv >= -2147483648LL && sv <= 2147483647LL) {
        int32_t lo = (int32_t)(sv & 0xFFF);
        if (lo >= 2048) lo -= 4096;
        uint32_t hi = (uint32_t)((int32_t)sv - lo);
        emit32(C, enc_u(hi, rd, 0x37)); /* lui */
        if (lo) rv_addi(C, rd, rd, lo);
        return;
    }
    /* Full 64-bit constant via 12-bit shifts + adds:
       build top 32 bits with lui+addi, then 3x (slli 11 + addi) or clean 2x(slli 12 + ori) */
    uint32_t hi32 = (uint32_t)(val >> 32);
    uint32_t lo32 = (uint32_t)(val & 0xFFFFFFFFu);
    /* Build hi32 in rd */
    int32_t hlo = (int32_t)(hi32 & 0xFFFu);
    if (hlo >= 2048) hlo -= 4096;
    uint32_t hhi = hi32 - (uint32_t)hlo;
    if (hhi) emit32(C, enc_u(hhi, rd, 0x37));
    else     rv_addi(C, rd, R_ZERO, 0);
    if (hlo) rv_addi(C, rd, rd, hlo);
    /* Shift in lo32 in chunks of 11, 11, 10 unsigned bits (all fit in 0..2047!) */
    uint32_t c1 = (lo32 >> 21) & 0x7FFu;
    uint32_t c2 = (lo32 >> 10) & 0x7FFu;
    uint32_t c3 = lo32 & 0x3FFu;
    emit32(C, enc_i(11, rd, 1, rd, 0x13)); /* slli rd, rd, 11 */
    if (c1) emit32(C, enc_i((int32_t)c1, rd, 6, rd, 0x13)); /* ori */
    emit32(C, enc_i(11, rd, 1, rd, 0x13)); /* slli rd, rd, 11 */
    if (c2) emit32(C, enc_i((int32_t)c2, rd, 6, rd, 0x13));
    emit32(C, enc_i(10, rd, 1, rd, 0x13)); /* slli rd, rd, 10 */
    if (c3) emit32(C, enc_i((int32_t)c3, rd, 6, rd, 0x13));
}

static void rv_addr_off(Rv64Ctx *C, int rd, int base, int64_t off) {
    if (off >= -2048 && off <= 2047) {
        rv_addi(C, rd, base, (int32_t)off);
    } else {
        int tmp = (rd == base) ? R_T4 : rd;
        rv_li64(C, tmp, (uint64_t)off);
        emit32(C, enc_r(0x00, tmp, base, 0, rd, 0x33)); /* add rd, base, tmp */
    }
}

static void rv_ld64_off(Rv64Ctx *C, int rd, int base, int64_t off) {
    if (off >= -2048 && off <= 2047) {
        emit32(C, enc_i((int32_t)off, base, 3, rd, 0x03)); /* ld */
    } else {
        rv_addr_off(C, R_T3, base, off);
        emit32(C, enc_i(0, R_T3, 3, rd, 0x03));
    }
}
static void rv_sd64_off(Rv64Ctx *C, int val, int base, int64_t off) {
    if (off >= -2048 && off <= 2047) {
        emit32(C, enc_s((int32_t)off, val, base, 3, 0x23)); /* sd */
    } else {
        rv_addr_off(C, R_T3, base, off);
        emit32(C, enc_s(0, val, R_T3, 3, 0x23));
    }
}

static void push_fix(Rv64Fix **arr, int *n, int *cap, Rv64Fix fx) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *arr = realloc(*arr, (size_t)*cap * sizeof(Rv64Fix)); }
    (*arr)[(*n)++] = fx;
}
static void patch_u32(Buf *b, size_t pos, uint32_t val) {
    b->data[pos + 0] = (uint8_t)(val & 0xFFu);
    b->data[pos + 1] = (uint8_t)((val >> 8) & 0xFFu);
    b->data[pos + 2] = (uint8_t)((val >> 16) & 0xFFu);
    b->data[pos + 3] = (uint8_t)((val >> 24) & 0xFFu);
}

static int rv_sysno(NirSyscallId id) {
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

static int rv64_vreg_dead_after(const NirFunc *f, size_t ip, uint8_t reg) {
    for (size_t k = ip + 1; k < f->len; k++) {
        const NirInst *in = &f->code[k];
        switch (in->op) {
        case NIR_NOP:
            continue;
        case NIR_RET:
            return in->a != reg;
        case NIR_LABEL:
        case NIR_JMP:
        case NIR_JZ:
        case NIR_JNZ:
            return 0;
        case NIR_ARG:
        case NIR_STORE_LOCAL:
        case NIR_STORE_GLOBAL:
            if (in->a == reg) return 0;
            break;
        case NIR_STORE8:
        case NIR_STORE16:
        case NIR_STORE32:
        case NIR_STORE64:
            if (in->a == reg || in->b == reg) return 0;
            break;
        case NIR_MOV:
        case NIR_NEG:
        case NIR_NOT:
        case NIR_FNEG:
        case NIR_FSQRT:
        case NIR_I2F:
        case NIR_F2I:
        case NIR_LOAD8U:
        case NIR_LOAD32U:
        case NIR_LOAD64:
            if (in->a == reg) return 0;
            if (in->dst == reg) return 1;
            break;
        case NIR_IMM64:
        case NIR_RODATA_ADDR:
        case NIR_BSS_ADDR:
        case NIR_LOAD_LOCAL:
        case NIR_LOAD_GLOBAL:
        case NIR_CALL:
        case NIR_SYSCALL:
            if (in->dst == reg) return 1;
            if (in->op == NIR_CALL || in->op == NIR_SYSCALL) return 1;
            break;
        default:
            if (in->a == reg || in->b == reg) return 0;
            if (in->dst == reg) return 1;
            break;
        }
    }
    return 1;
}

static void emit_func_rv64(Rv64Ctx *C, const NirFunc *f, uint64_t rodata_vaddr) {
    size_t *lbl_off = calloc((size_t)(f->nlabels + 1), sizeof(size_t));
    Rv64Fix *lfix = NULL; int nlfix = 0, clfix = 0;

    /* Prologue: addi sp, sp, -16; sd ra, 8(sp); sd s0, 0(sp); addi s0, sp, 0 */
    rv_addi(C, R_SP, R_SP, -16);
    rv_sd64_off(C, R_RA, R_SP, 8);
    rv_sd64_off(C, R_FP, R_SP, 0);
    rv_addi(C, R_FP, R_SP, 0);

    int frame = ((f->nlocals + f->max_call_args) * 8 + 15) & ~15;
    if (frame > 0) rv_addr_off(C, R_SP, R_SP, -frame);

    /* Copy incoming params [fp + 16 + i*8] -> local [fp - 8*(i+1)] */
    for (int i = 0; i < f->nparams; i++) {
        rv_ld64_off(C, R_T0, R_FP, 16 + (int64_t)i * 8);
        rv_sd64_off(C, R_T0, R_FP, -8 * ((int64_t)i + 1));
    }

    for (size_t ip = 0; ip < f->len; ip++) {
        const NirInst *in = &f->code[ip];
        int d = rv_vreg(in->dst), a = rv_vreg(in->a), b = rv_vreg(in->b);
        switch (in->op) {
        case NIR_NOP: break;
        case NIR_LABEL:
            lbl_off[in->imm32] = C->code.len;
            break;
        case NIR_JMP:
            push_fix(&lfix, &nlfix, &clfix, (Rv64Fix){ C->code.len, in->imm32, 0, 0 });
            emit32(C, enc_j(0, R_ZERO));
            break;
        case NIR_JZ:
            /* Emit 2-insn sequence (bne a, zero, +8; jal zero, target) so range is +-1MB! */
            emit32(C, enc_b(8, R_ZERO, a, 1)); /* bne a, x0, +8 */
            push_fix(&lfix, &nlfix, &clfix, (Rv64Fix){ C->code.len, in->imm32, 0, 0 });
            emit32(C, enc_j(0, R_ZERO));
            break;
        case NIR_JNZ:
            emit32(C, enc_b(8, R_ZERO, a, 0)); /* beq a, x0, +8 */
            push_fix(&lfix, &nlfix, &clfix, (Rv64Fix){ C->code.len, in->imm32, 0, 0 });
            emit32(C, enc_j(0, R_ZERO));
            break;
        case NIR_ARG:
            rv_sd64_off(C, a, R_SP, (int64_t)in->imm32 * 8);
            break;
        case NIR_CALL:
            push_fix(&C->fn_fix, &C->nfn_fix, &C->cfn_fix, (Rv64Fix){ C->code.len, in->imm32, 3, 0 });
            emit32(C, enc_j(0, R_RA));
            if (d != R_A0) rv_mov(C, d, R_A0);
            break;
        case NIR_RET:
            if (a != R_A0) rv_mov(C, R_A0, a);
            rv_mov(C, R_SP, R_FP);
            rv_ld64_off(C, R_RA, R_SP, 8);
            rv_ld64_off(C, R_FP, R_SP, 0);
            rv_addi(C, R_SP, R_SP, 16);
            emit32(C, enc_i(0, R_RA, 0, R_ZERO, 0x67)); /* jalr x0, ra, 0 */
            break;
        case NIR_MOV: rv_mov(C, d, a); break;
        case NIR_IMM64: rv_li64(C, d, (uint64_t)in->imm64); break;
        case NIR_RODATA_ADDR: rv_li64(C, d, rodata_vaddr + (uint64_t)(uint32_t)in->imm32); break;
        case NIR_BSS_ADDR: rv_addr_off(C, d, R_BSS, (int64_t)in->imm32); break;
        case NIR_LOAD_LOCAL:  rv_ld64_off(C, d, R_FP, -8 * ((int64_t)in->imm32 + 1)); break;
        case NIR_STORE_LOCAL: rv_sd64_off(C, a, R_FP, -8 * ((int64_t)in->imm32 + 1)); break;
        case NIR_LOAD_GLOBAL:  rv_ld64_off(C, d, R_BSS, (int64_t)NIR_BSS_GLOBALS + (int64_t)in->imm32 * 8); break;
        case NIR_STORE_GLOBAL: rv_sd64_off(C, a, R_BSS, (int64_t)NIR_BSS_GLOBALS + (int64_t)in->imm32 * 8); break;
        case NIR_LOAD8U:
            rv_addr_off(C, R_T0, a, in->imm32);
            emit32(C, enc_i(0, R_T0, 4, d, 0x03)); /* lbu */
            break;
        case NIR_LOAD32U:
            rv_addr_off(C, R_T0, a, in->imm32);
            emit32(C, enc_i(0, R_T0, 6, d, 0x03)); /* lwu */
            break;
        case NIR_LOAD64:  rv_ld64_off(C, d, a, in->imm32); break;
        case NIR_STORE8:
            rv_addr_off(C, R_T0, a, in->imm32);
            emit32(C, enc_s(0, b, R_T0, 0, 0x23)); /* sb */
            break;
        case NIR_STORE16:
            rv_addr_off(C, R_T0, a, in->imm32);
            emit32(C, enc_s(0, b, R_T0, 1, 0x23)); /* sh */
            break;
        case NIR_STORE32:
            rv_addr_off(C, R_T0, a, in->imm32);
            emit32(C, enc_s(0, b, R_T0, 2, 0x23)); /* sw */
            break;
        case NIR_STORE64: rv_sd64_off(C, b, a, in->imm32); break;

        /* 64-bit integer ALU (RV64IM) */
        case NIR_ADD:  emit32(C, enc_r(0x00, b, a, 0, d, 0x33)); break;
        case NIR_SUB:  emit32(C, enc_r(0x20, b, a, 0, d, 0x33)); break;
        case NIR_MUL:  emit32(C, enc_r(0x01, b, a, 0, d, 0x33)); break;
        case NIR_SDIV: emit32(C, enc_r(0x01, b, a, 4, d, 0x33)); break;
        case NIR_UDIV: emit32(C, enc_r(0x01, b, a, 5, d, 0x33)); break;
        case NIR_SMOD: emit32(C, enc_r(0x01, b, a, 6, d, 0x33)); break;
        case NIR_UMOD: emit32(C, enc_r(0x01, b, a, 7, d, 0x33)); break;
        case NIR_NEG:  emit32(C, enc_r(0x20, a, R_ZERO, 0, d, 0x33)); break;
        case NIR_AND:  emit32(C, enc_r(0x00, b, a, 7, d, 0x33)); break;
        case NIR_OR:   emit32(C, enc_r(0x00, b, a, 6, d, 0x33)); break;
        case NIR_XOR:  emit32(C, enc_r(0x00, b, a, 4, d, 0x33)); break;
        case NIR_NOT:  emit32(C, enc_i(-1, a, 4, d, 0x13)); break; /* xori d, a, -1 */
        case NIR_SHL:  emit32(C, enc_r(0x00, b, a, 1, d, 0x33)); break;
        case NIR_SHR:  emit32(C, enc_r(0x00, b, a, 5, d, 0x33)); break;
        case NIR_SAR:  emit32(C, enc_r(0x20, b, a, 5, d, 0x33)); break;
        case NIR_ROR32:
            /* 32-bit ror: srlw t0, a, b; subw t1, x0, b; sllw t1, a, t1; or d, t0, t1; mask low 32 */
            emit32(C, enc_r(0x00, b, a, 5, R_T0, 0x3B));        /* srlw t0, a, b */
            emit32(C, enc_r(0x20, b, R_ZERO, 0, R_T1, 0x3B));   /* subw t1, x0, b */
            emit32(C, enc_r(0x00, R_T1, a, 1, R_T1, 0x3B));     /* sllw t1, a, t1 */
            emit32(C, enc_r(0x00, R_T1, R_T0, 6, d, 0x33));     /* or d, t0, t1 */
            /* zero-extend 32 -> 64 */
            emit32(C, enc_i(32, d, 1, d, 0x13));                /* slli d, d, 32 */
            emit32(C, enc_i(32, d, 5, d, 0x13));                /* srli d, d, 32 */
            break;

        /* Integer comparisons (with compare+branch fusion when dst is dead) */
        case NIR_EQ: case NIR_NE: case NIR_LT: case NIR_LE: case NIR_GT: case NIR_GE: case NIR_ULT:
            if (ip + 1 < f->len) {
                const NirInst *nx = &f->code[ip + 1];
                if ((nx->op == NIR_JZ || nx->op == NIR_JNZ) && nx->a == in->dst &&
                    rv64_vreg_dead_after(f, ip + 1, in->dst)) {
                    int rs1 = a, rs2 = b;
                    uint32_t skip_f3 = 0; /* branch condition that SKIPS the JAL when JNZ */
                    switch (in->op) {
                        case NIR_EQ:  skip_f3 = 1; break; /* bne */
                        case NIR_NE:  skip_f3 = 0; break; /* beq */
                        case NIR_LT:  skip_f3 = 5; break; /* bge */
                        case NIR_GE:  skip_f3 = 4; break; /* blt */
                        case NIR_GT:  rs1 = b; rs2 = a; skip_f3 = 5; break; /* bge b,a */
                        case NIR_LE:  rs1 = b; rs2 = a; skip_f3 = 4; break; /* blt b,a */
                        case NIR_ULT: skip_f3 = 7; break; /* bgeu */
                        default: break;
                    }
                    if (nx->op == NIR_JZ) skip_f3 ^= 1u;
                    emit32(C, enc_b(8, rs2, rs1, skip_f3));
                    push_fix(&lfix, &nlfix, &clfix, (Rv64Fix){ C->code.len, nx->imm32, 0, 0 });
                    emit32(C, enc_j(0, R_ZERO));
                    ip++;
                    break;
                }
            }
            if (in->op == NIR_EQ) {
                emit32(C, enc_r(0x00, b, a, 4, d, 0x33));           /* xor d, a, b */
                emit32(C, enc_i(1, d, 3, d, 0x13));                 /* sltiu d, d, 1 */
            } else if (in->op == NIR_NE) {
                emit32(C, enc_r(0x00, b, a, 4, d, 0x33));
                emit32(C, enc_r(0x00, d, R_ZERO, 3, d, 0x33));      /* sltu d, x0, d */
            } else if (in->op == NIR_LT) {
                emit32(C, enc_r(0x00, b, a, 2, d, 0x33));           /* slt d, a, b */
            } else if (in->op == NIR_ULT) {
                emit32(C, enc_r(0x00, b, a, 3, d, 0x33));           /* sltu d, a, b */
            } else if (in->op == NIR_GT) {
                emit32(C, enc_r(0x00, a, b, 2, d, 0x33));           /* slt d, b, a */
            } else if (in->op == NIR_LE) {
                emit32(C, enc_r(0x00, a, b, 2, d, 0x33));           /* slt d, b, a */
                emit32(C, enc_i(1, d, 4, d, 0x13));                 /* xori d, d, 1 */
            } else {
                emit32(C, enc_r(0x00, b, a, 2, d, 0x33));           /* slt d, a, b */
                emit32(C, enc_i(1, d, 4, d, 0x13));                 /* xori d, d, 1 */
            }
            break;

        /* IEEE-754 Float64 (RV64D) */
        case NIR_FADD: case NIR_FSUB: case NIR_FMUL: case NIR_FDIV: {
            emit32(C, 0xF2000053u | ((uint32_t)a << 15) | 0u); /* fmv.d.x f0, a */
            emit32(C, 0xF2000053u | ((uint32_t)b << 15) | (1u << 7)); /* fmv.d.x f1, b */
            uint32_t fop = in->op == NIR_FADD ? 0x02000053u :
                           in->op == NIR_FSUB ? 0x0A000053u :
                           in->op == NIR_FMUL ? 0x12000053u : 0x1A000053u;
            emit32(C, fop | (1u << 20) | (0u << 15) | (0u << 7));
            emit32(C, 0xE2000053u | (0u << 15) | ((uint32_t)d << 7)); /* fmv.x.d d, f0 */
            break;
        }
        case NIR_FNEG:
            emit32(C, 0xF2000053u | ((uint32_t)a << 15) | 0u);
            emit32(C, 0x22001053u | (0u << 20) | (0u << 15) | 0u); /* fsgnjn.d f0, f0, f0 */
            emit32(C, 0xE2000053u | (0u << 15) | ((uint32_t)d << 7));
            break;
        case NIR_FSQRT:
            emit32(C, 0xF2000053u | ((uint32_t)a << 15) | 0u);
            emit32(C, 0x5A000053u | (0u << 15) | 0u); /* fsqrt.d f0, f0 */
            emit32(C, 0xE2000053u | (0u << 15) | ((uint32_t)d << 7));
            break;
        case NIR_I2F:
            emit32(C, 0xD2200053u | ((uint32_t)a << 15) | 0u); /* fcvt.d.l f0, a */
            emit32(C, 0xE2000053u | (0u << 15) | ((uint32_t)d << 7));
            break;
        case NIR_F2I:
            emit32(C, 0xF2000053u | ((uint32_t)a << 15) | 0u);
            emit32(C, 0xC2201053u | (0u << 15) | ((uint32_t)d << 7)); /* fcvt.l.d d, f0, rtz */
            break;
        case NIR_FEQ: case NIR_FNE: case NIR_FLT: case NIR_FLE: case NIR_FGT: case NIR_FGE:
            emit32(C, 0xF2000053u | ((uint32_t)a << 15) | 0u);
            emit32(C, 0xF2000053u | ((uint32_t)b << 15) | (1u << 7));
            if (in->op == NIR_FEQ)      emit32(C, 0xA2002053u | (1u << 20) | (0u << 15) | ((uint32_t)d << 7));
            else if (in->op == NIR_FNE) { emit32(C, 0xA2002053u | (1u << 20) | (0u << 15) | ((uint32_t)d << 7)); emit32(C, enc_i(1, d, 4, d, 0x13)); }
            else if (in->op == NIR_FLT) emit32(C, 0xA2001053u | (1u << 20) | (0u << 15) | ((uint32_t)d << 7));
            else if (in->op == NIR_FLE) emit32(C, 0xA2000053u | (1u << 20) | (0u << 15) | ((uint32_t)d << 7));
            else if (in->op == NIR_FGT) emit32(C, 0xA2001053u | (0u << 20) | (1u << 15) | ((uint32_t)d << 7));
            else                        emit32(C, 0xA2000053u | (0u << 20) | (1u << 15) | ((uint32_t)d << 7));
            break;

        /* Linux RISC-V Syscall: a7 = sysno, a0..a5 = args, ecall, result in a0 */
        case NIR_SYSCALL:
            for (int si = 0; si < in->sz && si < 6; si++)
                rv_ld64_off(C, R_A0 + si, R_SP, (int64_t)si * 8);
            rv_li64(C, R_A7, (uint64_t)rv_sysno((NirSyscallId)in->imm32));
            emit32(C, 0x00000073u); /* ecall */
            if (d != R_A0) rv_mov(C, d, R_A0);
            break;
        }
    }

    for (int i = 0; i < nlfix; i++) {
        int32_t delta = (int32_t)((int64_t)lbl_off[lfix[i].target] - (int64_t)lfix[i].pos);
        patch_u32(&C->code, lfix[i].pos, enc_j(delta, R_ZERO));
    }

    free(lbl_off);
    free(lfix);
}

int nir_emit_riscv64(const NirModule *m, const char *out_path, char *err, size_t err_size) {
    Rv64Ctx C;
    memset(&C, 0, sizeof(C));
    buf_init(&C.code);
    C.func_off = calloc((size_t)m->nfuncs, sizeof(size_t));

    C.rodata_off = 0;
    buf_bytes(&C.code, m->rodata.data, m->rodata.len);
    while (C.code.len & 7u) buf_u8(&C.code, 0);
    uint64_t rodata_vaddr = (uint64_t)NIR_TEXT_BASE + elf_text_offset_64() + C.rodata_off;

    size_t entry_off = C.code.len;
    rv_li64(&C, R_BSS, NIR_BSS_BASE);
    rv_ld64_off(&C, R_T0, R_SP, 0);
    rv_sd64_off(&C, R_T0, R_BSS, NIR_BSS_ARGC);
    rv_addi(&C, R_T0, R_SP, 8);
    rv_sd64_off(&C, R_T0, R_BSS, NIR_BSS_ARGV);
    push_fix(&C.fn_fix, &C.nfn_fix, &C.cfn_fix, (Rv64Fix){ C.code.len, m->entry_func, 3, 0 });
    emit32(&C, enc_j(0, R_RA));
    rv_addi(&C, R_A0, R_ZERO, 0);
    rv_addi(&C, R_A7, R_ZERO, 94); /* exit_group */
    emit32(&C, 0x00000073u);       /* ecall */

    for (int i = 0; i < m->nfuncs; i++) {
        if (!m->funcs[i].used) continue;
        C.func_off[i] = C.code.len;
        emit_func_rv64(&C, &m->funcs[i], rodata_vaddr);
    }

    for (int i = 0; i < C.nfn_fix; i++) {
        int32_t delta = (int32_t)((int64_t)C.func_off[C.fn_fix[i].target] - (int64_t)C.fn_fix[i].pos);
        patch_u32(&C.code, C.fn_fix[i].pos, enc_j(delta, R_RA));
    }

    int rc = elf_write_64(out_path, &C.code, entry_off,
                          SUB_EM_RISCV, SUB_EF_RISCV_FLOAT_ABI_DBL,
                          NIR_TEXT_BASE, NIR_BSS_BASE, NIR_BSS_SIZE);
    if (rc != 0 && err && err_size)
        snprintf(err, err_size, "riscv64 backend: failed to write ELF64 '%s'", out_path);

    free(C.func_off);
    free(C.fn_fix);
    buf_free(&C.code);
    return rc;
}

int rv64_native_compile(ASTNode *program, const char *out_path, char *err, size_t err_size) {
    NirModule m;
    if (nir_lower_program(program, &m) != 0) {
        if (err && err_size) snprintf(err, err_size, "riscv64 backend: %s", m.err);
        nir_module_free(&m);
        return 1;
    }
    int rc = nir_emit_riscv64(&m, out_path, err, err_size);
    nir_module_free(&m);
    return rc;
}
