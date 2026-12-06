/* ========================================
   SUB Language - Retargetable NIR Optimizer
   Performs dead runtime/function tree-shaking, intra-block constant
   propagation & folding, algebraic simplification, store-load forwarding,
   copy propagation, and dead-code / jump-to-next-label elimination.
   Benefits all NIR targets: AArch64, ARM32, RISC-V 64, RISC-V 32, x86-32.
   ======================================== */

#include "nir.h"
#include <stdlib.h>
#include <string.h>

#define MAX_TRACK_LOC 256

typedef struct {
    int     v_has_c[NIR_NUM_VREGS];
    int64_t v_cval[NIR_NUM_VREGS];
    int     v_alias[NIR_NUM_VREGS]; /* local slot mirrored in vreg, or -1 */
    int     l_has_c[MAX_TRACK_LOC];
    int64_t l_cval[MAX_TRACK_LOC];
    int     l_vreg[MAX_TRACK_LOC];  /* vreg holding current value of local, or -1 */
} BlockState;

static void bs_reset_vregs(BlockState *S) {
    for (int r = 0; r < NIR_NUM_VREGS; r++) {
        S->v_has_c[r] = 0;
        S->v_cval[r]  = 0;
        S->v_alias[r] = -1;
    }
    for (int l = 0; l < MAX_TRACK_LOC; l++) {
        S->l_vreg[l] = -1;
    }
}

static void bs_reset_all(BlockState *S) {
    bs_reset_vregs(S);
    for (int l = 0; l < MAX_TRACK_LOC; l++) {
        S->l_has_c[l] = 0;
        S->l_cval[l]  = 0;
    }
}

static void bs_kill_vreg(BlockState *S, uint8_t r) {
    if (r >= NIR_NUM_VREGS) return;
    int old_slot = S->v_alias[r];
    if (old_slot >= 0 && old_slot < MAX_TRACK_LOC && S->l_vreg[old_slot] == (int)r)
        S->l_vreg[old_slot] = -1;
    for (int l = 0; l < MAX_TRACK_LOC; l++) {
        if (S->l_vreg[l] == (int)r) S->l_vreg[l] = -1;
    }
    S->v_has_c[r] = 0;
    S->v_cval[r]  = 0;
    S->v_alias[r] = -1;
}

static void bs_kill_local(BlockState *S, int slot) {
    for (int r = 0; r < NIR_NUM_VREGS; r++) {
        if (S->v_alias[r] == slot) S->v_alias[r] = -1;
    }
    if (slot >= 0 && slot < MAX_TRACK_LOC) {
        S->l_has_c[slot] = 0;
        S->l_cval[slot]  = 0;
        S->l_vreg[slot]  = -1;
    }
}

static void make_nop(NirInst *in) {
    in->op = NIR_NOP; in->dst = 0; in->a = 0; in->b = 0; in->sz = 0; in->imm32 = 0; in->imm64 = 0;
}

static void make_imm(NirInst *in, uint8_t dst, int64_t v) {
    in->op = NIR_IMM64; in->dst = dst; in->a = 0; in->b = 0; in->sz = 0; in->imm32 = 0; in->imm64 = v;
}

static void make_mov(NirInst *in, uint8_t dst, uint8_t src) {
    if (dst == src) { make_nop(in); return; }
    in->op = NIR_MOV; in->dst = dst; in->a = src; in->b = 0; in->sz = 0; in->imm32 = 0; in->imm64 = 0;
}

static int fold_binop(uint16_t op, int64_t av, int64_t bv, int64_t *out) {
    uint64_t ua = (uint64_t)av, ub = (uint64_t)bv;
    switch (op) {
        case NIR_ADD:  *out = (int64_t)(ua + ub); return 1;
        case NIR_SUB:  *out = (int64_t)(ua - ub); return 1;
        case NIR_MUL:  *out = (int64_t)(ua * ub); return 1;
        case NIR_AND:  *out = (int64_t)(ua & ub); return 1;
        case NIR_OR:   *out = (int64_t)(ua | ub); return 1;
        case NIR_XOR:  *out = (int64_t)(ua ^ ub); return 1;
        case NIR_SHL:  *out = (int64_t)(ua << (ub & 63u)); return 1;
        case NIR_SHR:  *out = (int64_t)(ua >> (ub & 63u)); return 1;
        case NIR_SAR:  *out = av >> (ub & 63u); return 1;
        case NIR_EQ:   *out = (av == bv) ? 1 : 0; return 1;
        case NIR_NE:   *out = (av != bv) ? 1 : 0; return 1;
        case NIR_LT:   *out = (av <  bv) ? 1 : 0; return 1;
        case NIR_LE:   *out = (av <= bv) ? 1 : 0; return 1;
        case NIR_GT:   *out = (av >  bv) ? 1 : 0; return 1;
        case NIR_GE:   *out = (av >= bv) ? 1 : 0; return 1;
        case NIR_ULT:  *out = (ua <  ub) ? 1 : 0; return 1;
        default:       return 0;
    }
}

static void opt_func_once(NirFunc *f) {
    BlockState S;
    bs_reset_all(&S);

    for (size_t i = 0; i < f->len; i++) {
        NirInst *in = &f->code[i];
        switch (in->op) {
        case NIR_NOP:
            break;

        case NIR_LABEL:
            bs_reset_all(&S);
            break;

        case NIR_JMP:
        case NIR_RET:
            bs_reset_all(&S);
            break;

        case NIR_JZ:
        case NIR_JNZ:
            if (in->a < NIR_NUM_VREGS && S.v_has_c[in->a]) {
                int taken = (in->op == NIR_JZ) ? (S.v_cval[in->a] == 0) : (S.v_cval[in->a] != 0);
                if (taken) {
                    in->op = NIR_JMP;
                    in->a  = 0;
                    bs_reset_all(&S);
                } else {
                    make_nop(in);
                }
            } else {
                bs_reset_all(&S);
            }
            break;

        case NIR_ARG:
            break;

        case NIR_CALL:
        case NIR_SYSCALL:
            /* Calls clobber all virtual registers, but cannot alias stack locals */
            bs_reset_vregs(&S);
            break;

        case NIR_IMM64:
            if (in->dst < NIR_NUM_VREGS && S.v_has_c[in->dst] && S.v_cval[in->dst] == in->imm64) {
                make_nop(in);
            } else if (in->dst < NIR_NUM_VREGS) {
                bs_kill_vreg(&S, in->dst);
                S.v_has_c[in->dst] = 1;
                S.v_cval[in->dst]  = in->imm64;
            }
            break;

        case NIR_MOV:
            if (in->dst == in->a) {
                make_nop(in);
            } else if (in->a < NIR_NUM_VREGS && S.v_has_c[in->a]) {
                int64_t cv = S.v_cval[in->a];
                if (S.v_has_c[in->dst] && S.v_cval[in->dst] == cv) {
                    make_nop(in);
                } else {
                    make_imm(in, in->dst, cv);
                    bs_kill_vreg(&S, in->dst);
                    S.v_has_c[in->dst] = 1;
                    S.v_cval[in->dst]  = cv;
                }
            } else if (in->dst < NIR_NUM_VREGS && in->a < NIR_NUM_VREGS) {
                int src_alias = S.v_alias[in->a];
                bs_kill_vreg(&S, in->dst);
                S.v_alias[in->dst] = src_alias;
            }
            break;

        case NIR_STORE_LOCAL: {
            int slot = in->imm32;
            uint8_t r = in->a;
            bs_kill_local(&S, slot);
            if (slot >= 0 && slot < MAX_TRACK_LOC && r < NIR_NUM_VREGS) {
                S.l_vreg[slot]  = (int)r;
                S.l_has_c[slot] = S.v_has_c[r];
                S.l_cval[slot]  = S.v_cval[r];
                S.v_alias[r]    = slot;
            }
            break;
        }

        case NIR_LOAD_LOCAL: {
            int slot = in->imm32;
            uint8_t d = in->dst;
            if (slot >= 0 && slot < MAX_TRACK_LOC && d < NIR_NUM_VREGS) {
                if (S.l_has_c[slot]) {
                    int64_t cv = S.l_cval[slot];
                    if (S.v_has_c[d] && S.v_cval[d] == cv) {
                        make_nop(in);
                    } else {
                        make_imm(in, d, cv);
                        bs_kill_vreg(&S, d);
                        S.v_has_c[d] = 1;
                        S.v_cval[d]  = cv;
                        S.v_alias[d] = slot;
                        S.l_vreg[slot] = (int)d;
                    }
                    break;
                }
                if (S.l_vreg[slot] >= 0) {
                    uint8_t vr = (uint8_t)S.l_vreg[slot];
                    if (vr == d) {
                        make_nop(in);
                    } else {
                        make_mov(in, d, vr);
                        bs_kill_vreg(&S, d);
                        S.v_alias[d] = slot;
                    }
                    break;
                }
            }
            bs_kill_vreg(&S, d);
            if (slot >= 0 && slot < MAX_TRACK_LOC && d < NIR_NUM_VREGS) {
                S.v_alias[d]   = slot;
                S.l_vreg[slot] = (int)d;
            }
            break;
        }

        case NIR_ADD: case NIR_SUB: case NIR_MUL:
        case NIR_AND: case NIR_OR:  case NIR_XOR:
        case NIR_SHL: case NIR_SHR: case NIR_SAR:
        case NIR_EQ:  case NIR_NE:  case NIR_LT:
        case NIR_LE:  case NIR_GT:  case NIR_GE:
        case NIR_ULT: {
            uint8_t d = in->dst, a = in->a, b = in->b;
            int ac = (a < NIR_NUM_VREGS) && S.v_has_c[a];
            int bc = (b < NIR_NUM_VREGS) && S.v_has_c[b];
            int64_t av = ac ? S.v_cval[a] : 0;
            int64_t bv = bc ? S.v_cval[b] : 0;
            int64_t res = 0;

            if (ac && bc && fold_binop(in->op, av, bv, &res)) {
                make_imm(in, d, res);
                bs_kill_vreg(&S, d);
                S.v_has_c[d] = 1;
                S.v_cval[d]  = res;
                break;
            }
            /* Algebraic simplifications */
            if (in->op == NIR_ADD) {
                if (bc && bv == 0) { make_mov(in, d, a); bs_kill_vreg(&S, d); break; }
                if (ac && av == 0) { make_mov(in, d, b); bs_kill_vreg(&S, d); break; }
            } else if (in->op == NIR_SUB) {
                if (bc && bv == 0) { make_mov(in, d, a); bs_kill_vreg(&S, d); break; }
                if (a == b) { make_imm(in, d, 0); bs_kill_vreg(&S, d); S.v_has_c[d] = 1; S.v_cval[d] = 0; break; }
            } else if (in->op == NIR_MUL) {
                if ((ac && av == 0) || (bc && bv == 0)) {
                    make_imm(in, d, 0); bs_kill_vreg(&S, d); S.v_has_c[d] = 1; S.v_cval[d] = 0; break;
                }
                if (bc && bv == 1) { make_mov(in, d, a); bs_kill_vreg(&S, d); break; }
                if (ac && av == 1) { make_mov(in, d, b); bs_kill_vreg(&S, d); break; }
            } else if (in->op == NIR_AND) {
                if ((ac && av == 0) || (bc && bv == 0)) {
                    make_imm(in, d, 0); bs_kill_vreg(&S, d); S.v_has_c[d] = 1; S.v_cval[d] = 0; break;
                }
                if (bc && bv == -1) { make_mov(in, d, a); bs_kill_vreg(&S, d); break; }
                if (ac && av == -1) { make_mov(in, d, b); bs_kill_vreg(&S, d); break; }
            } else if (in->op == NIR_OR) {
                if (bc && bv == 0) { make_mov(in, d, a); bs_kill_vreg(&S, d); break; }
                if (ac && av == 0) { make_mov(in, d, b); bs_kill_vreg(&S, d); break; }
            } else if (in->op == NIR_XOR) {
                if (bc && bv == 0) { make_mov(in, d, a); bs_kill_vreg(&S, d); break; }
                if (ac && av == 0) { make_mov(in, d, b); bs_kill_vreg(&S, d); break; }
                if (a == b) { make_imm(in, d, 0); bs_kill_vreg(&S, d); S.v_has_c[d] = 1; S.v_cval[d] = 0; break; }
            } else if (in->op == NIR_SHL || in->op == NIR_SHR || in->op == NIR_SAR) {
                if (bc && (bv & 63) == 0) { make_mov(in, d, a); bs_kill_vreg(&S, d); break; }
            }
            bs_kill_vreg(&S, d);
            break;
        }

        case NIR_NEG:
            if (in->a < NIR_NUM_VREGS && S.v_has_c[in->a]) {
                int64_t cv = (int64_t)(-(uint64_t)S.v_cval[in->a]);
                make_imm(in, in->dst, cv);
                bs_kill_vreg(&S, in->dst);
                S.v_has_c[in->dst] = 1;
                S.v_cval[in->dst]  = cv;
            } else {
                bs_kill_vreg(&S, in->dst);
            }
            break;

        case NIR_NOT:
            if (in->a < NIR_NUM_VREGS && S.v_has_c[in->a]) {
                int64_t cv = ~S.v_cval[in->a];
                make_imm(in, in->dst, cv);
                bs_kill_vreg(&S, in->dst);
                S.v_has_c[in->dst] = 1;
                S.v_cval[in->dst]  = cv;
            } else {
                bs_kill_vreg(&S, in->dst);
            }
            break;

        case NIR_STORE_GLOBAL:
        case NIR_STORE8:
        case NIR_STORE16:
        case NIR_STORE32:
        case NIR_STORE64:
            /* Does not write to any vreg */
            break;

        default:
            /* All remaining ops (loads, floats, div/mod, rodata/bss addr) write dst */
            bs_kill_vreg(&S, in->dst);
            break;
        }
    }

    /* Dead unreachable code after JMP / RET until next LABEL, plus jump-to-next-label */
    int dead = 0;
    for (size_t i = 0; i < f->len; i++) {
        NirInst *in = &f->code[i];
        if (in->op == NIR_LABEL) {
            dead = 0;
            continue;
        }
        if (dead) {
            make_nop(in);
            continue;
        }
        if (in->op == NIR_JMP || in->op == NIR_RET) {
            dead = 1;
        }
    }

    /* Compact NOPs */
    size_t w = 0;
    for (size_t i = 0; i < f->len; i++) {
        if (f->code[i].op != NIR_NOP)
            f->code[w++] = f->code[i];
    }
    f->len = w;

    /* Remove JMP L immediately followed by LABEL L */
    w = 0;
    for (size_t i = 0; i < f->len; i++) {
        if (f->code[i].op == NIR_JMP && i + 1 < f->len &&
            f->code[i + 1].op == NIR_LABEL && f->code[i].imm32 == f->code[i + 1].imm32) {
            continue;
        }
        f->code[w++] = f->code[i];
    }
    f->len = w;
}

static void mark_reachable(NirModule *m) {
    for (int i = 0; i < m->nfuncs; i++) m->funcs[i].used = 0;
    if (m->entry_func < 0 || m->entry_func >= m->nfuncs) return;

    int *q = malloc((size_t)m->nfuncs * sizeof(int));
    if (!q) {
        for (int i = 0; i < m->nfuncs; i++) m->funcs[i].used = 1;
        return;
    }
    int head = 0, tail = 0;
    m->funcs[m->entry_func].used = 1;
    q[tail++] = m->entry_func;

    while (head < tail) {
        NirFunc *f = &m->funcs[q[head++]];
        for (size_t i = 0; i < f->len; i++) {
            if (f->code[i].op == NIR_CALL) {
                int tid = f->code[i].imm32;
                if (tid >= 0 && tid < m->nfuncs && !m->funcs[tid].used) {
                    m->funcs[tid].used = 1;
                    q[tail++] = tid;
                }
            }
        }
    }
    free(q);
}

void nir_optimize(NirModule *m) {
    if (!m || m->failed) return;
    mark_reachable(m);
    for (int i = 0; i < m->nfuncs; i++) {
        if (!m->funcs[i].used) continue;
        opt_func_once(&m->funcs[i]);
        opt_func_once(&m->funcs[i]);
    }
    /* Re-run reachability in case constant-folded branches dropped calls */
    mark_reachable(m);
}
