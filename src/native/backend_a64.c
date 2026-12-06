/* ========================================
   SUB Language - Native AArch64 (ARM64) Linux Machine-Code Backend
   Lowers NIR directly to static ELF64 (EM_AARCH64) with zero GCC/as/ld.
   ======================================== */

#include "nir.h"
#include "elf_writer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* AArch64 architectural registers:
   V0..V7 -> x0..x7
   Scratch -> x9..x15
   BSS base -> x28
   FP -> x29, LR -> x30, SP/XZR -> 31 */
enum {
    A_X0 = 0, A_X8 = 8,
    A_X9 = 9, A_X10 = 10, A_X11 = 11, A_X12 = 12, A_X13 = 13,
    A_BSS = 28, A_FP = 29, A_LR = 30, A_SP = 31, A_XZR = 31
};

/* Condition codes */
enum {
    AC_EQ = 0, AC_NE = 1, AC_LO = 3, AC_MI = 4, AC_LS = 9,
    AC_GE = 10, AC_LT = 11, AC_GT = 12, AC_LE = 13
};

typedef struct {
    size_t pos;
    int    target; /* label id or func id */
    int    kind;   /* 0=B(label), 1=CBZ(label), 2=CBNZ(label), 3=BL(func) */
    uint8_t reg;
} A64Fix;

typedef struct {
    Buf    code;
    size_t rodata_off;
    size_t *func_off;
    A64Fix *fn_fix; int nfn_fix, cfn_fix;
} A64Ctx;

static void emit32(A64Ctx *C, uint32_t ins) { buf_u32(&C->code, ins); }

static void a_mov_imm64(A64Ctx *C, int rd, uint64_t val) {
    uint64_t nval = ~val;
    if (nval <= 0xFFFFu) {
        /* MOVN Xd, #(~val), LSL #0 */
        emit32(C, 0x92800000u | ((uint32_t)(nval & 0xFFFFu) << 5) | (uint32_t)rd);
        return;
    }
    /* MOVZ Xd, imm16, LSL #0 */
    emit32(C, 0xD2800000u | ((uint32_t)(val & 0xFFFFu) << 5) | (uint32_t)rd);
    for (int hw = 1; hw < 4; hw++) {
        uint16_t part = (uint16_t)((val >> (hw * 16)) & 0xFFFFu);
        if (part)
            emit32(C, 0xF2800000u | ((uint32_t)hw << 21) | ((uint32_t)part << 5) | (uint32_t)rd);
    }
}

static void a_add(A64Ctx *C, int rd, int rn, int rm) {
    emit32(C, 0x8B000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}
static void a_sub(A64Ctx *C, int rd, int rn, int rm) {
    emit32(C, 0xCB000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}
static void a_add_imm(A64Ctx *C, int rd, int rn, uint32_t imm12) {
    emit32(C, 0x91000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
}
static void a_sub_imm(A64Ctx *C, int rd, int rn, uint32_t imm12) {
    emit32(C, 0xD1000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
}
static void a_mov(A64Ctx *C, int rd, int rm) {
    if (rd != rm) emit32(C, 0xAA0003E0u | ((uint32_t)rm << 16) | (uint32_t)rd);
}

/* Compute rd = base + signed_off (base may be SP/FP/GPR) */
static void a_addr_off(A64Ctx *C, int rd, int base, int64_t off) {
    if (off == 0) {
        if (base == A_SP) a_add_imm(C, rd, A_SP, 0);
        else a_mov(C, rd, base);
        return;
    }
    if (off > 0 && off <= 4095) { a_add_imm(C, rd, base, (uint32_t)off); return; }
    if (off < 0 && -off <= 4095) { a_sub_imm(C, rd, base, (uint32_t)(-off)); return; }
    int tmp = (rd == base) ? A_X12 : rd;
    a_mov_imm64(C, tmp, (uint64_t)off);
    if (base == A_SP) {
        /* ADD Xd, SP, Xm (extended register: UXTX) */
        emit32(C, 0x8B206000u | ((uint32_t)tmp << 16) | ((uint32_t)A_SP << 5) | (uint32_t)rd);
    } else {
        a_add(C, rd, base, tmp);
    }
}

static void a_ldr64_off(A64Ctx *C, int rt, int base, int64_t off) {
    if (off >= 0 && (off & 7) == 0 && (off / 8) <= 4095) {
        emit32(C, 0xF9400000u | (((uint32_t)(off / 8) & 0xFFFu) << 10) | ((uint32_t)base << 5) | (uint32_t)rt);
    } else {
        a_addr_off(C, A_X11, base, off);
        emit32(C, 0xF9400000u | ((uint32_t)A_X11 << 5) | (uint32_t)rt);
    }
}
static void a_str64_off(A64Ctx *C, int rt, int base, int64_t off) {
    if (off >= 0 && (off & 7) == 0 && (off / 8) <= 4095) {
        emit32(C, 0xF9000000u | (((uint32_t)(off / 8) & 0xFFFu) << 10) | ((uint32_t)base << 5) | (uint32_t)rt);
    } else {
        a_addr_off(C, A_X11, base, off);
        emit32(C, 0xF9000000u | ((uint32_t)A_X11 << 5) | (uint32_t)rt);
    }
}

static void push_fix(A64Fix **arr, int *n, int *cap, A64Fix fx) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *arr = realloc(*arr, (size_t)*cap * sizeof(A64Fix)); }
    (*arr)[(*n)++] = fx;
}

static void patch_u32(Buf *b, size_t pos, uint32_t val) {
    b->data[pos + 0] = (uint8_t)(val & 0xFFu);
    b->data[pos + 1] = (uint8_t)((val >> 8) & 0xFFu);
    b->data[pos + 2] = (uint8_t)((val >> 16) & 0xFFu);
    b->data[pos + 3] = (uint8_t)((val >> 24) & 0xFFu);
}

static int a64_sysno(NirSyscallId id) {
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

static int a64_vreg_dead_after(const NirFunc *f, size_t ip, uint8_t reg) {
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
            if (in->op == NIR_CALL || in->op == NIR_SYSCALL) return 1; /* caller-saved clobbered */
            break;
        default:
            if (in->a == reg || in->b == reg) return 0;
            if (in->dst == reg) return 1;
            break;
        }
    }
    return 1;
}

static void emit_func_a64(A64Ctx *C, const NirFunc *f, uint64_t rodata_vaddr) {
    size_t *lbl_off = calloc((size_t)(f->nlabels + 1), sizeof(size_t));
    A64Fix *lfix = NULL; int nlfix = 0, clfix = 0;

    /* Prologue: stp x29, x30, [sp, #-16]!; mov x29, sp */
    emit32(C, 0xA9BF7BFDu);
    a_add_imm(C, A_FP, A_SP, 0);

    int frame = ((f->nlocals + f->max_call_args) * 8 + 15) & ~15;
    if (frame > 0) {
        if (frame <= 4095) {
            a_sub_imm(C, A_SP, A_SP, (uint32_t)frame);
        } else {
            a_mov_imm64(C, A_X9, (uint64_t)frame);
            /* SUB SP, SP, X9 (UXTX) */
            emit32(C, 0xCB206000u | ((uint32_t)A_X9 << 16) | ((uint32_t)A_SP << 5) | (uint32_t)A_SP);
        }
    }

    /* Copy incoming stack params [x29 + 16 + i*8] into local slots [x29 - 8*(i+1)] */
    for (int i = 0; i < f->nparams; i++) {
        a_ldr64_off(C, A_X9, A_FP, 16 + (int64_t)i * 8);
        a_str64_off(C, A_X9, A_FP, -8 * ((int64_t)i + 1));
    }

    for (size_t ip = 0; ip < f->len; ip++) {
        const NirInst *in = &f->code[ip];
        int d = in->dst, a = in->a, b = in->b;
        switch (in->op) {
        case NIR_NOP: break;
        case NIR_LABEL:
            lbl_off[in->imm32] = C->code.len;
            break;
        case NIR_JMP:
            push_fix(&lfix, &nlfix, &clfix, (A64Fix){ C->code.len, in->imm32, 0, 0 });
            emit32(C, 0x14000000u);
            break;
        case NIR_JZ:
            push_fix(&lfix, &nlfix, &clfix, (A64Fix){ C->code.len, in->imm32, 1, (uint8_t)a });
            emit32(C, 0xB4000000u | (uint32_t)a);
            break;
        case NIR_JNZ:
            push_fix(&lfix, &nlfix, &clfix, (A64Fix){ C->code.len, in->imm32, 2, (uint8_t)a });
            emit32(C, 0xB5000000u | (uint32_t)a);
            break;
        case NIR_ARG:
            a_str64_off(C, a, A_SP, (int64_t)in->imm32 * 8);
            break;
        case NIR_CALL:
            push_fix(&C->fn_fix, &C->nfn_fix, &C->cfn_fix, (A64Fix){ C->code.len, in->imm32, 3, 0 });
            emit32(C, 0x94000000u);
            if (d != A_X0) a_mov(C, d, A_X0);
            break;
        case NIR_RET:
            if (a != A_X0) a_mov(C, A_X0, a);
            a_add_imm(C, A_SP, A_FP, 0);
            emit32(C, 0xA8C17BFDu); /* ldp x29, x30, [sp], #16 */
            emit32(C, 0xD65F03C0u); /* ret */
            break;
        case NIR_MOV:
            a_mov(C, d, a);
            break;
        case NIR_IMM64:
            a_mov_imm64(C, d, (uint64_t)in->imm64);
            break;
        case NIR_RODATA_ADDR:
            a_mov_imm64(C, d, rodata_vaddr + (uint64_t)(uint32_t)in->imm32);
            break;
        case NIR_BSS_ADDR:
            a_addr_off(C, d, A_BSS, (int64_t)in->imm32);
            break;
        case NIR_LOAD_LOCAL:
            a_ldr64_off(C, d, A_FP, -8 * ((int64_t)in->imm32 + 1));
            break;
        case NIR_STORE_LOCAL:
            a_str64_off(C, a, A_FP, -8 * ((int64_t)in->imm32 + 1));
            break;
        case NIR_LOAD_GLOBAL:
            a_ldr64_off(C, d, A_BSS, (int64_t)NIR_BSS_GLOBALS + (int64_t)in->imm32 * 8);
            break;
        case NIR_STORE_GLOBAL:
            a_str64_off(C, a, A_BSS, (int64_t)NIR_BSS_GLOBALS + (int64_t)in->imm32 * 8);
            break;
        case NIR_LOAD8U:
            a_addr_off(C, A_X9, a, in->imm32);
            emit32(C, 0x39400000u | ((uint32_t)A_X9 << 5) | (uint32_t)d);
            break;
        case NIR_LOAD32U:
            a_addr_off(C, A_X9, a, in->imm32);
            emit32(C, 0xB9400000u | ((uint32_t)A_X9 << 5) | (uint32_t)d);
            break;
        case NIR_LOAD64:
            a_ldr64_off(C, d, a, in->imm32);
            break;
        case NIR_STORE8:
            a_addr_off(C, A_X9, a, in->imm32);
            emit32(C, 0x39000000u | ((uint32_t)A_X9 << 5) | (uint32_t)b);
            break;
        case NIR_STORE16:
            a_addr_off(C, A_X9, a, in->imm32);
            emit32(C, 0x79000000u | ((uint32_t)A_X9 << 5) | (uint32_t)b);
            break;
        case NIR_STORE32:
            a_addr_off(C, A_X9, a, in->imm32);
            emit32(C, 0xB9000000u | ((uint32_t)A_X9 << 5) | (uint32_t)b);
            break;
        case NIR_STORE64:
            a_str64_off(C, b, a, in->imm32);
            break;

        /* 64-bit integer ALU */
        case NIR_ADD: a_add(C, d, a, b); break;
        case NIR_SUB: a_sub(C, d, a, b); break;
        case NIR_MUL: emit32(C, 0x9B007C00u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d); break;
        case NIR_SDIV: emit32(C, 0x9AC00C00u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d); break;
        case NIR_UDIV: emit32(C, 0x9AC00800u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d); break;
        case NIR_SMOD:
            emit32(C, 0x9AC00C00u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)A_X9);
            emit32(C, 0x9B008000u | ((uint32_t)b << 16) | ((uint32_t)a << 10) | ((uint32_t)A_X9 << 5) | (uint32_t)d);
            break;
        case NIR_UMOD:
            emit32(C, 0x9AC00800u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)A_X9);
            emit32(C, 0x9B008000u | ((uint32_t)b << 16) | ((uint32_t)a << 10) | ((uint32_t)A_X9 << 5) | (uint32_t)d);
            break;
        case NIR_NEG: a_sub(C, d, A_XZR, a); break;
        case NIR_AND: emit32(C, 0x8A000000u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d); break;
        case NIR_OR:  emit32(C, 0xAA000000u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d); break;
        case NIR_XOR: emit32(C, 0xCA000000u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d); break;
        case NIR_NOT: emit32(C, 0xAA2003E0u | ((uint32_t)a << 16) | (uint32_t)d); break;
        case NIR_SHL: emit32(C, 0x9AC02000u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d); break;
        case NIR_SHR: emit32(C, 0x9AC02400u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d); break;
        case NIR_SAR: emit32(C, 0x9AC02800u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d); break;
        case NIR_ROR32: emit32(C, 0x1AC02C00u | ((uint32_t)b << 16) | ((uint32_t)a << 5) | (uint32_t)d); break;

        /* Integer comparisons (with CMP + B.cond fusion when dst is dead) */
        case NIR_EQ: case NIR_NE: case NIR_LT: case NIR_LE: case NIR_GT: case NIR_GE: case NIR_ULT: {
            int cc = in->op == NIR_EQ ? AC_EQ : in->op == NIR_NE ? AC_NE :
                     in->op == NIR_LT ? AC_LT : in->op == NIR_LE ? AC_LE :
                     in->op == NIR_GT ? AC_GT : in->op == NIR_GE ? AC_GE : AC_LO;
            emit32(C, 0xEB00001Fu | ((uint32_t)b << 16) | ((uint32_t)a << 5)); /* cmp xa, xb */
            if (ip + 1 < f->len) {
                const NirInst *nx = &f->code[ip + 1];
                if ((nx->op == NIR_JZ || nx->op == NIR_JNZ) && nx->a == in->dst &&
                    a64_vreg_dead_after(f, ip + 1, in->dst)) {
                    int bcc = (nx->op == NIR_JNZ) ? cc : (cc ^ 1);
                    push_fix(&lfix, &nlfix, &clfix, (A64Fix){ C->code.len, nx->imm32, 4, (uint8_t)bcc });
                    emit32(C, 0x54000000u | (uint32_t)(bcc & 0xF)); /* b.cond */
                    ip++;
                    break;
                }
            }
            emit32(C, 0x9A9F07E0u | ((uint32_t)(cc ^ 1) << 12) | (uint32_t)d); /* cset xd, cc */
            break;
        }

        /* IEEE-754 Float64 */
        case NIR_FADD: case NIR_FSUB: case NIR_FMUL: case NIR_FDIV: {
            emit32(C, 0x9E670000u | ((uint32_t)a << 5) | 0u); /* fmov d0, xa */
            emit32(C, 0x9E670000u | ((uint32_t)b << 5) | 1u); /* fmov d1, xb */
            uint32_t fop = in->op == NIR_FADD ? 0x1E602800u :
                           in->op == NIR_FSUB ? 0x1E603800u :
                           in->op == NIR_FMUL ? 0x1E600800u : 0x1E601800u;
            emit32(C, fop | (1u << 16) | (0u << 5) | 0u);
            emit32(C, 0x9E660000u | (0u << 5) | (uint32_t)d); /* fmov xd, d0 */
            break;
        }
        case NIR_FNEG:
            emit32(C, 0x9E670000u | ((uint32_t)a << 5) | 0u);
            emit32(C, 0x1E614000u | (0u << 5) | 0u);
            emit32(C, 0x9E660000u | (0u << 5) | (uint32_t)d);
            break;
        case NIR_FSQRT:
            emit32(C, 0x9E670000u | ((uint32_t)a << 5) | 0u);
            emit32(C, 0x1E61C000u | (0u << 5) | 0u);
            emit32(C, 0x9E660000u | (0u << 5) | (uint32_t)d);
            break;
        case NIR_I2F:
            emit32(C, 0x9E620000u | ((uint32_t)a << 5) | 0u); /* scvtf d0, xa */
            emit32(C, 0x9E660000u | (0u << 5) | (uint32_t)d);
            break;
        case NIR_F2I:
            emit32(C, 0x9E670000u | ((uint32_t)a << 5) | 0u);
            emit32(C, 0x9E780000u | (0u << 5) | (uint32_t)d); /* fcvtzs xd, d0 */
            break;
        case NIR_FEQ: case NIR_FNE: case NIR_FLT: case NIR_FLE: case NIR_FGT: case NIR_FGE: {
            int cc = in->op == NIR_FEQ ? AC_EQ : in->op == NIR_FNE ? AC_NE :
                     in->op == NIR_FLT ? AC_MI : in->op == NIR_FLE ? AC_LS :
                     in->op == NIR_FGT ? AC_GT : AC_GE;
            emit32(C, 0x9E670000u | ((uint32_t)a << 5) | 0u);
            emit32(C, 0x9E670000u | ((uint32_t)b << 5) | 1u);
            emit32(C, 0x1E602000u | (1u << 16) | (0u << 5)); /* fcmp d0, d1 */
            emit32(C, 0x9A9F07E0u | ((uint32_t)(cc ^ 1) << 12) | (uint32_t)d);
            break;
        }

        /* Linux AArch64 Syscall: x8 = sysno, x0..x5 = args, svc #0, result in x0 */
        case NIR_SYSCALL: {
            for (int si = 0; si < in->sz && si < 6; si++)
                a_ldr64_off(C, si, A_SP, (int64_t)si * 8);
            a_mov_imm64(C, A_X8, (uint64_t)a64_sysno((NirSyscallId)in->imm32));
            emit32(C, 0xD4000001u); /* svc #0 */
            if (d != A_X0) a_mov(C, d, A_X0);
            break;
        }
        }
    }

    /* Patch intra-function branches */
    for (int i = 0; i < nlfix; i++) {
        int64_t delta = ((int64_t)lbl_off[lfix[i].target] - (int64_t)lfix[i].pos) / 4;
        uint32_t ins = 0;
        if (lfix[i].kind == 0)
            ins = 0x14000000u | ((uint32_t)delta & 0x3FFFFFFu);
        else if (lfix[i].kind == 1)
            ins = 0xB4000000u | (((uint32_t)delta & 0x7FFFFu) << 5) | lfix[i].reg;
        else if (lfix[i].kind == 2)
            ins = 0xB5000000u | (((uint32_t)delta & 0x7FFFFu) << 5) | lfix[i].reg;
        else
            ins = 0x54000000u | (((uint32_t)delta & 0x7FFFFu) << 5) | (lfix[i].reg & 0xFu);
        patch_u32(&C->code, lfix[i].pos, ins);
    }

    free(lbl_off);
    free(lfix);
}

static int nir_emit_aarch64_os(const NirModule *m, const char *out_path,
                               char *err, size_t err_size, int android) {
    A64Ctx C;
    memset(&C, 0, sizeof(C));
    buf_init(&C.code);
    C.func_off = calloc((size_t)m->nfuncs, sizeof(size_t));

    /* Emit rodata first (8-byte aligned) */
    C.rodata_off = 0;
    buf_bytes(&C.code, m->rodata.data, m->rodata.len);
    while (C.code.len & 7u) buf_u8(&C.code, 0);
    size_t hdr_off = android ? elf_text_offset_64_android() : elf_text_offset_64();
    uint64_t rodata_vaddr = (uint64_t)NIR_TEXT_BASE + hdr_off + C.rodata_off;

    /* Emit _start entry point */
    size_t entry_off = C.code.len;
    a_mov_imm64(&C, A_BSS, NIR_BSS_BASE);
    a_ldr64_off(&C, A_X9, A_SP, 0);                 /* argc */
    a_str64_off(&C, A_X9, A_BSS, NIR_BSS_ARGC);
    a_add_imm(&C, A_X9, A_SP, 8);                   /* argv */
    a_str64_off(&C, A_X9, A_BSS, NIR_BSS_ARGV);
    push_fix(&C.fn_fix, &C.nfn_fix, &C.cfn_fix, (A64Fix){ C.code.len, m->entry_func, 3, 0 });
    emit32(&C, 0x94000000u);                        /* bl _sub_main */
    a_mov_imm64(&C, A_X0, 0);
    a_mov_imm64(&C, A_X8, 94);                      /* exit_group */
    emit32(&C, 0xD4000001u);                        /* svc #0 */

    /* Emit reachable NIR functions only */
    for (int i = 0; i < m->nfuncs; i++) {
        if (!m->funcs[i].used) continue;
        C.func_off[i] = C.code.len;
        emit_func_a64(&C, &m->funcs[i], rodata_vaddr);
    }

    /* Patch inter-function BL calls */
    for (int i = 0; i < C.nfn_fix; i++) {
        int64_t delta = ((int64_t)C.func_off[C.fn_fix[i].target] - (int64_t)C.fn_fix[i].pos) / 4;
        patch_u32(&C.code, C.fn_fix[i].pos, 0x94000000u | ((uint32_t)delta & 0x3FFFFFFu));
    }

    int rc = android
        ? elf_write_64_android(out_path, &C.code, entry_off,
                               SUB_EM_AARCH64, 0,
                               NIR_TEXT_BASE, NIR_BSS_BASE, NIR_BSS_SIZE)
        : elf_write_64(out_path, &C.code, entry_off,
                       SUB_EM_AARCH64, 0,
                       NIR_TEXT_BASE, NIR_BSS_BASE, NIR_BSS_SIZE);
    if (rc != 0 && err && err_size)
        snprintf(err, err_size, "aarch64 backend: failed to write ELF64 '%s'", out_path);

    free(C.func_off);
    free(C.fn_fix);
    buf_free(&C.code);
    return rc;
}

int nir_emit_aarch64(const NirModule *m, const char *out_path, char *err, size_t err_size) {
    return nir_emit_aarch64_os(m, out_path, err, err_size, 0);
}

static int a64_native_compile_os(ASTNode *program, const char *out_path,
                                 char *err, size_t err_size, int android) {
    NirModule m;
    if (nir_lower_program(program, &m) != 0) {
        if (err && err_size) snprintf(err, err_size, "aarch64 backend: %s", m.err);
        nir_module_free(&m);
        return 1;
    }
    int rc = nir_emit_aarch64_os(&m, out_path, err, err_size, android);
    nir_module_free(&m);
    return rc;
}

int a64_native_compile(ASTNode *program, const char *out_path, char *err, size_t err_size) {
    return a64_native_compile_os(program, out_path, err, err_size, 0);
}

int a64_native_compile_android(ASTNode *program, const char *out_path, char *err, size_t err_size) {
    return a64_native_compile_os(program, out_path, err, err_size, 1);
}
