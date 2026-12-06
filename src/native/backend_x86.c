/* ========================================
   SUB Language - Native x86-32 (i386 + SSE2) Linux Machine-Code Backend
   Lowers NIR directly to static ELF32 (EM_386) with zero GCC/as/ld.
   Supports full 64-bit integers and IEEE-754 float64 via (eax,edx) pairs + SSE2.
   ======================================== */

#include "nir.h"
#include "elf_writer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    X_EAX = 0, X_ECX = 1, X_EDX = 2, X_EBX = 3,
    X_ESP = 4, X_EBP = 5, X_ESI = 6, X_EDI = 7
};

typedef struct {
    size_t pos;
    int    target;
} X86Fix;

typedef struct {
    Buf     code;
    size_t  rodata_off;
    size_t *func_off;
    size_t  hlp_udivmod64;
    size_t  hlp_sdivmod64;
    size_t  hlp_i2f64;
    size_t  hlp_f2i64;
    uint32_t const_2p32_va; /* rodata address of double 4294967296.0 */
    uint32_t const_sign_va; /* rodata address of 0x8000000000000000 */
    X86Fix *fn_fix;  int nfn_fix, cfn_fix;
    X86Fix *hlp_fix; int nhlp_fix, chlp_fix;
} X86Ctx;

static void b8 (X86Ctx *C, uint8_t  v) { buf_u8 (&C->code, v); }
static void b32(X86Ctx *C, uint32_t v) { buf_u32(&C->code, v); }

static void push_fix(X86Fix **arr, int *n, int *cap, X86Fix fx) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *arr = realloc(*arr, (size_t)*cap * sizeof(X86Fix)); }
    (*arr)[(*n)++] = fx;
}
static void patch32(Buf *b, size_t pos, uint32_t val) {
    b->data[pos + 0] = (uint8_t)(val & 0xFFu);
    b->data[pos + 1] = (uint8_t)((val >> 8) & 0xFFu);
    b->data[pos + 2] = (uint8_t)((val >> 16) & 0xFFu);
    b->data[pos + 3] = (uint8_t)((val >> 24) & 0xFFu);
}

/* ModRM helper for [base + disp32] (always handles ESP SIB cleanly) */
static void emit_mem_disp32(X86Ctx *C, int reg, int base, int32_t disp) {
    b8(C, (uint8_t)(0x80 | ((reg & 7) << 3) | (base & 7)));
    if (base == X_ESP) b8(C, 0x24); /* SIB for [esp + disp32] */
    b32(C, (uint32_t)disp);
}

static void x_mov_r_imm(X86Ctx *C, int r, uint32_t imm) { b8(C, (uint8_t)(0xB8 + r)); b32(C, imm); }
static void x_mov_r_r  (X86Ctx *C, int d, int s)        { if (d != s) { b8(C, 0x89); b8(C, (uint8_t)(0xC0 | (s << 3) | d)); } }
static void x_mov_r_m  (X86Ctx *C, int r, int base, int32_t disp) { b8(C, 0x8B); emit_mem_disp32(C, r, base, disp); }
static void x_mov_m_r  (X86Ctx *C, int base, int32_t disp, int r) { b8(C, 0x89); emit_mem_disp32(C, r, base, disp); }
static void x_xor_r_r  (X86Ctx *C, int d, int s)        { b8(C, 0x31); b8(C, (uint8_t)(0xC0 | (s << 3) | d)); }
static void x_add_r_r  (X86Ctx *C, int d, int s)        { b8(C, 0x01); b8(C, (uint8_t)(0xC0 | (s << 3) | d)); }
static void x_adc_r_r  (X86Ctx *C, int d, int s)        { b8(C, 0x11); b8(C, (uint8_t)(0xC0 | (s << 3) | d)); }
static void x_sub_r_r  (X86Ctx *C, int d, int s)        { b8(C, 0x29); b8(C, (uint8_t)(0xC0 | (s << 3) | d)); }
static void x_sbb_r_r  (X86Ctx *C, int d, int s)        { b8(C, 0x19); b8(C, (uint8_t)(0xC0 | (s << 3) | d)); }
static void x_and_r_r  (X86Ctx *C, int d, int s)        { b8(C, 0x21); b8(C, (uint8_t)(0xC0 | (s << 3) | d)); }
static void x_or_r_r   (X86Ctx *C, int d, int s)        { b8(C, 0x09); b8(C, (uint8_t)(0xC0 | (s << 3) | d)); }
static void x_add_r_imm(X86Ctx *C, int r, int32_t imm)  { b8(C, 0x81); b8(C, (uint8_t)(0xC0 | r)); b32(C, (uint32_t)imm); }
static void x_sub_r_imm(X86Ctx *C, int r, int32_t imm)  { b8(C, 0x81); b8(C, (uint8_t)(0xE8 | r)); b32(C, (uint32_t)imm); }
static void x_and_r_imm(X86Ctx *C, int r, uint32_t imm) { b8(C, 0x81); b8(C, (uint8_t)(0xE0 | r)); b32(C, imm); }
static void x_push     (X86Ctx *C, int r)               { b8(C, (uint8_t)(0x50 + r)); }
static void x_pop      (X86Ctx *C, int r)               { b8(C, (uint8_t)(0x58 + r)); }

static void x_movsd_x_m(X86Ctx *C, int x, int base, int32_t disp) {
    b8(C, 0xF2); b8(C, 0x0F); b8(C, 0x10); emit_mem_disp32(C, x, base, disp);
}
static void x_movsd_m_x(X86Ctx *C, int base, int32_t disp, int x) {
    b8(C, 0xF2); b8(C, 0x0F); b8(C, 0x11); emit_mem_disp32(C, x, base, disp);
}
static void x_movsd_x_abs(X86Ctx *C, int x, uint32_t va) {
    b8(C, 0xF2); b8(C, 0x0F); b8(C, 0x10); b8(C, (uint8_t)((x << 3) | 5)); b32(C, va);
}
static void x_setcc_al(X86Ctx *C, uint8_t cc) { b8(C, 0x0F); b8(C, (uint8_t)(0x90 | cc)); b8(C, 0xC0); }
static void x_movzx_eax_al(X86Ctx *C) { b8(C, 0x0F); b8(C, 0xB6); b8(C, 0xC0); }

static inline int vreg_off(int v) { return -8 * (v + 1); }
static inline int loc_off(int s)  { return -64 - 8 * (s + 1); }

static void ld_v(X86Ctx *C, int rlo, int rhi, int v) {
    x_mov_r_m(C, rlo, X_EBP, vreg_off(v));
    x_mov_r_m(C, rhi, X_EBP, vreg_off(v) + 4);
}
static void st_v(X86Ctx *C, int v, int rlo, int rhi) {
    x_mov_m_r(C, X_EBP, vreg_off(v), rlo);
    x_mov_m_r(C, X_EBP, vreg_off(v) + 4, rhi);
}

static void emit_call_hlp(X86Ctx *C, int id) {
    b8(C, 0xE8);
    push_fix(&C->hlp_fix, &C->nhlp_fix, &C->chlp_fix, (X86Fix){ C->code.len, id });
    b32(C, 0);
}

static int x86_sysno(NirSyscallId id) {
    switch (id) {
        case NIR_SYS_READ:       return 3;
        case NIR_SYS_WRITE:      return 4;
        case NIR_SYS_OPENAT:     return 295;
        case NIR_SYS_CLOSE:      return 6;
        case NIR_SYS_EXIT_GROUP: return 252;
        case NIR_SYS_MKDIRAT:    return 296;
        case NIR_SYS_UNLINKAT:   return 301;
        case NIR_SYS_RENAMEAT:   return 302;
        case NIR_SYS_FCHMODAT:   return 306;
        case NIR_SYS_FSTATAT:    return 300;
        case NIR_SYS_GETDENTS64: return 220;
        case NIR_SYS_PIPE2:      return 331;
        case NIR_SYS_CLONE:      return 120;
        case NIR_SYS_DUP3:       return 330;
        case NIR_SYS_EXECVE:     return 11;
        case NIR_SYS_WAIT4:      return 114;
        case NIR_SYS_SOCKET:     return 359;
        case NIR_SYS_CONNECT:    return 362;
        default:                 return -1;
    }
}

/* Emit tiny x86-32 64-bit helpers */
static void emit_helpers_x86(X86Ctx *C) {
    /* 0: __hlp_udivmod64(eax=nlo, edx=nhi, ecx=dlo, ebx=dhi)
          -> quot in (eax, edx), rem in (ecx, ebx) */
    C->hlp_udivmod64 = C->code.len;
    x_push(C, X_ESI); x_push(C, X_EDI); x_push(C, X_EBP);
    /* stack: [esp+0]=ebp, [esp+4]=edi, [esp+8]=esi;
       allocate 16 bytes: [esp+0]=dlo, [esp+4]=dhi, [esp+8]=cnt */
    x_sub_r_imm(C, X_ESP, 16);
    x_mov_m_r(C, X_ESP, 0, X_ECX);
    x_mov_m_r(C, X_ESP, 4, X_EBX);
    x_mov_r_imm(C, X_EBP, 64);
    x_xor_r_r(C, X_ESI, X_ESI); /* rem_lo */
    x_xor_r_r(C, X_EDI, X_EDI); /* rem_hi */

    size_t uloop = C->code.len;
    /* shift (edi:esi:edx:eax) left by 1 */
    x_add_r_r(C, X_EAX, X_EAX);
    x_adc_r_r(C, X_EDX, X_EDX);
    x_adc_r_r(C, X_ESI, X_ESI);
    x_adc_r_r(C, X_EDI, X_EDI);
    /* trial subtract: (ecx, ebx) = (esi, edi) - (dlo, dhi) */
    x_mov_r_r(C, X_ECX, X_ESI);
    x_mov_r_r(C, X_EBX, X_EDI);
    b8(C, 0x2B); emit_mem_disp32(C, X_ECX, X_ESP, 0); /* sub ecx, [esp+0] */
    b8(C, 0x1B); emit_mem_disp32(C, X_EBX, X_ESP, 4); /* sbb ebx, [esp+4] */
    /* jc skip (if borrow, rem < den) */
    b8(C, 0x72); size_t j_skip = C->code.len; b8(C, 0);
    x_mov_r_r(C, X_ESI, X_ECX);
    x_mov_r_r(C, X_EDI, X_EBX);
    b8(C, 0x83); b8(C, 0xC8); b8(C, 1); /* or eax, 1 */
    C->code.data[j_skip] = (uint8_t)(C->code.len - (j_skip + 1));
    b8(C, 0x4D); /* dec ebp */
    b8(C, 0x0F); b8(C, 0x85); /* jnz uloop */
    b32(C, (uint32_t)((int32_t)uloop - (int32_t)(C->code.len + 4)));

    x_mov_r_r(C, X_ECX, X_ESI);
    x_mov_r_r(C, X_EBX, X_EDI);
    x_add_r_imm(C, X_ESP, 16);
    x_pop(C, X_EBP); x_pop(C, X_EDI); x_pop(C, X_ESI);
    b8(C, 0xC3); /* ret */

    /* 1: __hlp_sdivmod64(eax=nlo, edx=nhi, ecx=dlo, ebx=dhi) -> signed quot(eax,edx), rem(ecx,ebx) */
    C->hlp_sdivmod64 = C->code.len;
    x_push(C, X_ESI); x_push(C, X_EDI);
    /* esi = nhi (sign of rem), edi = nhi ^ dhi (sign of quot) */
    x_mov_r_r(C, X_ESI, X_EDX);
    x_mov_r_r(C, X_EDI, X_EDX);
    x_xor_r_r(C, X_EDI, X_EBX);
    /* if edx < 0: negate (eax, edx) */
    b8(C, 0x85); b8(C, 0xD2); /* test edx, edx */
    b8(C, 0x79); size_t j_np = C->code.len; b8(C, 0); /* jns + */
    b8(C, 0xF7); b8(C, 0xD8); /* neg eax */
    b8(C, 0x83); b8(C, 0xD2); b8(C, 0); /* adc edx, 0 */
    b8(C, 0xF7); b8(C, 0xDA); /* neg edx */
    C->code.data[j_np] = (uint8_t)(C->code.len - (j_np + 1));
    /* if ebx < 0: negate (ecx, ebx) */
    b8(C, 0x85); b8(C, 0xDB); /* test ebx, ebx */
    b8(C, 0x79); size_t j_dp = C->code.len; b8(C, 0);
    b8(C, 0xF7); b8(C, 0xD9); /* neg ecx */
    b8(C, 0x83); b8(C, 0xD3); b8(C, 0); /* adc ebx, 0 */
    b8(C, 0xF7); b8(C, 0xDB); /* neg ebx */
    C->code.data[j_dp] = (uint8_t)(C->code.len - (j_dp + 1));
    /* call udivmod64 */
    b8(C, 0xE8); b32(C, (uint32_t)((int32_t)C->hlp_udivmod64 - (int32_t)(C->code.len + 4)));
    /* if edi < 0: negate quot (eax, edx) */
    b8(C, 0x85); b8(C, 0xFF); /* test edi, edi */
    b8(C, 0x79); size_t j_qp = C->code.len; b8(C, 0);
    b8(C, 0xF7); b8(C, 0xD8);
    b8(C, 0x83); b8(C, 0xD2); b8(C, 0);
    b8(C, 0xF7); b8(C, 0xDA);
    C->code.data[j_qp] = (uint8_t)(C->code.len - (j_qp + 1));
    /* if esi < 0: negate rem (ecx, ebx) */
    b8(C, 0x85); b8(C, 0xF6); /* test esi, esi */
    b8(C, 0x79); size_t j_rp = C->code.len; b8(C, 0);
    b8(C, 0xF7); b8(C, 0xD9);
    b8(C, 0x83); b8(C, 0xD3); b8(C, 0);
    b8(C, 0xF7); b8(C, 0xDB);
    C->code.data[j_rp] = (uint8_t)(C->code.len - (j_rp + 1));
    x_pop(C, X_EDI); x_pop(C, X_ESI);
    b8(C, 0xC3);

    /* 2: __hlp_i2f64(eax=lo, edx=hi) -> double bits in (eax, edx) */
    C->hlp_i2f64 = C->code.len;
    x_sub_r_imm(C, X_ESP, 8);
    /* cvtsi2sd xmm0, edx (signed hi); mulsd xmm0, [2^32] */
    b8(C, 0xF2); b8(C, 0x0F); b8(C, 0x2A); b8(C, 0xC2); /* cvtsi2sd xmm0, edx */
    x_movsd_x_abs(C, 2, C->const_2p32_va);
    b8(C, 0xF2); b8(C, 0x0F); b8(C, 0x59); b8(C, 0xC2); /* mulsd xmm0, xmm2 */
    /* cvtsi2sd xmm1, eax; if eax < 0 addsd xmm1, xmm2 */
    b8(C, 0xF2); b8(C, 0x0F); b8(C, 0x2A); b8(C, 0xC8); /* cvtsi2sd xmm1, eax */
    b8(C, 0x85); b8(C, 0xC0); /* test eax, eax */
    b8(C, 0x79); size_t j_lo_pos = C->code.len; b8(C, 0);
    b8(C, 0xF2); b8(C, 0x0F); b8(C, 0x58); b8(C, 0xCA); /* addsd xmm1, xmm2 */
    C->code.data[j_lo_pos] = (uint8_t)(C->code.len - (j_lo_pos + 1));
    b8(C, 0xF2); b8(C, 0x0F); b8(C, 0x58); b8(C, 0xC1); /* addsd xmm0, xmm1 */
    x_movsd_m_x(C, X_ESP, 0, 0);
    x_mov_r_m(C, X_EAX, X_ESP, 0);
    x_mov_r_m(C, X_EDX, X_ESP, 4);
    x_add_r_imm(C, X_ESP, 8);
    b8(C, 0xC3);

    /* 3: __hlp_f2i64(eax=lo, edx=hi) -> int64 in (eax, edx) via IEEE-754 bit extraction */
    C->hlp_f2i64 = C->code.len;
    x_push(C, X_ESI);
    x_mov_r_r(C, X_ESI, X_EDX); /* save sign bit */
    /* ecx = exp = ((edx >> 20) & 0x7FF) - 1023 */
    x_mov_r_r(C, X_ECX, X_EDX);
    b8(C, 0xC1); b8(C, 0xE9); b8(C, 20); /* shr ecx, 20 */
    x_and_r_imm(C, X_ECX, 0x7FFu);
    x_sub_r_imm(C, X_ECX, 1023);
    b8(C, 0x0F); b8(C, 0x88); size_t j_zero = C->code.len; b32(C, 0); /* js zero */
    /* mant_hi = (edx & 0xFFFFF) | 0x100000 */
    x_and_r_imm(C, X_EDX, 0x000FFFFFu);
    b8(C, 0x81); b8(C, 0xCA); b32(C, 0x00100000u); /* or edx, 0x100000 */
    b8(C, 0x83); b8(C, 0xF9); b8(C, 52); /* cmp ecx, 52 */
    b8(C, 0x0F); b8(C, 0x8F); size_t j_shl = C->code.len; b32(C, 0); /* jg shl */
    /* sh = 52 - ecx */
    b8(C, 0xF7); b8(C, 0xD9); /* neg ecx */
    b8(C, 0x83); b8(C, 0xC1); b8(C, 52); /* add ecx, 52 */
    b8(C, 0x83); b8(C, 0xF9); b8(C, 32); /* cmp ecx, 32 */
    b8(C, 0x73); size_t j_rge32 = C->code.len; b8(C, 0); /* jae rge32 */
    b8(C, 0x0F); b8(C, 0xAD); b8(C, 0xD0); /* shrd eax, edx, cl */
    b8(C, 0xD3); b8(C, 0xEA);             /* shr edx, cl */
    b8(C, 0xE9); size_t j_sgn1 = C->code.len; b32(C, 0);
    /* rge32 */
    C->code.data[j_rge32] = (uint8_t)(C->code.len - (j_rge32 + 1));
    x_mov_r_r(C, X_EAX, X_EDX);
    b8(C, 0xD3); b8(C, 0xE8); /* shr eax, cl (x86 masks cl by 31 -> cl-32!) */
    x_xor_r_r(C, X_EDX, X_EDX);
    b8(C, 0xE9); size_t j_sgn2 = C->code.len; b32(C, 0);
    /* shl */
    patch32(&C->code, j_shl, (uint32_t)((int32_t)C->code.len - (int32_t)(j_shl + 4)));
    b8(C, 0x83); b8(C, 0xE9); b8(C, 52); /* sub ecx, 52 */
    b8(C, 0x0F); b8(C, 0xA5); b8(C, 0xC2); /* shld edx, eax, cl */
    b8(C, 0xD3); b8(C, 0xE0);             /* shl eax, cl */
    /* sign */
    size_t lbl_sgn = C->code.len;
    patch32(&C->code, j_sgn1, (uint32_t)((int32_t)lbl_sgn - (int32_t)(j_sgn1 + 4)));
    patch32(&C->code, j_sgn2, (uint32_t)((int32_t)lbl_sgn - (int32_t)(j_sgn2 + 4)));
    b8(C, 0x85); b8(C, 0xF6); /* test esi, esi */
    b8(C, 0x79); size_t j_pos = C->code.len; b8(C, 0);
    b8(C, 0xF7); b8(C, 0xD8);
    b8(C, 0x83); b8(C, 0xD2); b8(C, 0);
    b8(C, 0xF7); b8(C, 0xDA);
    C->code.data[j_pos] = (uint8_t)(C->code.len - (j_pos + 1));
    x_pop(C, X_ESI);
    b8(C, 0xC3);
    /* zero */
    patch32(&C->code, j_zero, (uint32_t)((int32_t)C->code.len - (int32_t)(j_zero + 4)));
    x_xor_r_r(C, X_EAX, X_EAX); x_xor_r_r(C, X_EDX, X_EDX);
    x_pop(C, X_ESI);
    b8(C, 0xC3);
}

static void emit_func_x86(X86Ctx *C, const NirFunc *f, uint32_t rodata_vaddr) {
    size_t *lbl_off = calloc((size_t)(f->nlabels + 1), sizeof(size_t));
    X86Fix *lfix = NULL; int nlfix = 0, clfix = 0;

    /* Prologue: push ebp; mov ebp, esp; sub esp, frame */
    x_push(C, X_EBP);
    x_mov_r_r(C, X_EBP, X_ESP);
    int frame = ((8 + f->nlocals + f->max_call_args) * 8 + 15) & ~15;
    if (frame > 0) x_sub_r_imm(C, X_ESP, frame);

    /* Copy incoming params [ebp + 8 + i*8] -> local [ebp - 64 - 8*(i+1)] */
    for (int i = 0; i < f->nparams; i++) {
        x_mov_r_m(C, X_EAX, X_EBP, 8 + i * 8);
        x_mov_r_m(C, X_EDX, X_EBP, 8 + i * 8 + 4);
        x_mov_m_r(C, X_EBP, loc_off(i),     X_EAX);
        x_mov_m_r(C, X_EBP, loc_off(i) + 4, X_EDX);
    }

    for (size_t ip = 0; ip < f->len; ip++) {
        const NirInst *in = &f->code[ip];
        int d = in->dst, a = in->a, b = in->b;
        switch (in->op) {
        case NIR_NOP: break;
        case NIR_LABEL: lbl_off[in->imm32] = C->code.len; break;
        case NIR_JMP:
            b8(C, 0xE9);
            push_fix(&lfix, &nlfix, &clfix, (X86Fix){ C->code.len, in->imm32 });
            b32(C, 0);
            break;
        case NIR_JZ:
            ld_v(C, X_EAX, X_EDX, a);
            x_or_r_r(C, X_EAX, X_EDX);
            b8(C, 0x0F); b8(C, 0x84);
            push_fix(&lfix, &nlfix, &clfix, (X86Fix){ C->code.len, in->imm32 });
            b32(C, 0);
            break;
        case NIR_JNZ:
            ld_v(C, X_EAX, X_EDX, a);
            x_or_r_r(C, X_EAX, X_EDX);
            b8(C, 0x0F); b8(C, 0x85);
            push_fix(&lfix, &nlfix, &clfix, (X86Fix){ C->code.len, in->imm32 });
            b32(C, 0);
            break;
        case NIR_ARG:
            ld_v(C, X_EAX, X_EDX, a);
            x_mov_m_r(C, X_ESP, in->imm32 * 8,     X_EAX);
            x_mov_m_r(C, X_ESP, in->imm32 * 8 + 4, X_EDX);
            break;
        case NIR_CALL:
            b8(C, 0xE8);
            push_fix(&C->fn_fix, &C->nfn_fix, &C->cfn_fix, (X86Fix){ C->code.len, in->imm32 });
            b32(C, 0);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_RET:
            ld_v(C, X_EAX, X_EDX, a);
            x_mov_r_r(C, X_ESP, X_EBP);
            x_pop(C, X_EBP);
            b8(C, 0xC3);
            break;
        case NIR_MOV:
            ld_v(C, X_EAX, X_EDX, a); st_v(C, d, X_EAX, X_EDX); break;
        case NIR_IMM64:
            x_mov_r_imm(C, X_EAX, (uint32_t)((uint64_t)in->imm64 & 0xFFFFFFFFu));
            x_mov_r_imm(C, X_EDX, (uint32_t)((uint64_t)in->imm64 >> 32));
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_RODATA_ADDR:
            x_mov_r_imm(C, X_EAX, rodata_vaddr + (uint32_t)in->imm32);
            x_xor_r_r(C, X_EDX, X_EDX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_BSS_ADDR:
            x_mov_r_imm(C, X_EAX, NIR_BSS_BASE + (uint32_t)in->imm32);
            x_xor_r_r(C, X_EDX, X_EDX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_LOAD_LOCAL:
            x_mov_r_m(C, X_EAX, X_EBP, loc_off(in->imm32));
            x_mov_r_m(C, X_EDX, X_EBP, loc_off(in->imm32) + 4);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_STORE_LOCAL:
            ld_v(C, X_EAX, X_EDX, a);
            x_mov_m_r(C, X_EBP, loc_off(in->imm32),     X_EAX);
            x_mov_m_r(C, X_EBP, loc_off(in->imm32) + 4, X_EDX);
            break;
        case NIR_LOAD_GLOBAL:
            x_mov_r_imm(C, X_ECX, NIR_BSS_BASE + NIR_BSS_GLOBALS + (uint32_t)in->imm32 * 8u);
            x_mov_r_m(C, X_EAX, X_ECX, 0);
            x_mov_r_m(C, X_EDX, X_ECX, 4);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_STORE_GLOBAL:
            ld_v(C, X_EAX, X_EDX, a);
            x_mov_r_imm(C, X_ECX, NIR_BSS_BASE + NIR_BSS_GLOBALS + (uint32_t)in->imm32 * 8u);
            x_mov_m_r(C, X_ECX, 0, X_EAX);
            x_mov_m_r(C, X_ECX, 4, X_EDX);
            break;
        case NIR_LOAD8U:
            x_mov_r_m(C, X_ECX, X_EBP, vreg_off(a));
            b8(C, 0x0F); b8(C, 0xB6); emit_mem_disp32(C, X_EAX, X_ECX, in->imm32);
            x_xor_r_r(C, X_EDX, X_EDX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_LOAD32U:
            x_mov_r_m(C, X_ECX, X_EBP, vreg_off(a));
            x_mov_r_m(C, X_EAX, X_ECX, in->imm32);
            x_xor_r_r(C, X_EDX, X_EDX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_LOAD64:
            x_mov_r_m(C, X_ECX, X_EBP, vreg_off(a));
            x_mov_r_m(C, X_EAX, X_ECX, in->imm32);
            x_mov_r_m(C, X_EDX, X_ECX, in->imm32 + 4);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_STORE8:
            x_mov_r_m(C, X_ECX, X_EBP, vreg_off(a));
            x_mov_r_m(C, X_EAX, X_EBP, vreg_off(b));
            b8(C, 0x88); emit_mem_disp32(C, X_EAX, X_ECX, in->imm32);
            break;
        case NIR_STORE16:
            x_mov_r_m(C, X_ECX, X_EBP, vreg_off(a));
            x_mov_r_m(C, X_EAX, X_EBP, vreg_off(b));
            b8(C, 0x66); b8(C, 0x89); emit_mem_disp32(C, X_EAX, X_ECX, in->imm32);
            break;
        case NIR_STORE32:
            x_mov_r_m(C, X_ECX, X_EBP, vreg_off(a));
            x_mov_r_m(C, X_EAX, X_EBP, vreg_off(b));
            x_mov_m_r(C, X_ECX, in->imm32, X_EAX);
            break;
        case NIR_STORE64:
            x_mov_r_m(C, X_ECX, X_EBP, vreg_off(a));
            ld_v(C, X_EAX, X_EDX, b);
            x_mov_m_r(C, X_ECX, in->imm32,     X_EAX);
            x_mov_m_r(C, X_ECX, in->imm32 + 4, X_EDX);
            break;

        /* 64-bit integer ALU */
        case NIR_ADD:
            ld_v(C, X_EAX, X_EDX, a); ld_v(C, X_ECX, X_EBX, b);
            x_add_r_r(C, X_EAX, X_ECX); x_adc_r_r(C, X_EDX, X_EBX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_SUB:
            ld_v(C, X_EAX, X_EDX, a); ld_v(C, X_ECX, X_EBX, b);
            x_sub_r_r(C, X_EAX, X_ECX); x_sbb_r_r(C, X_EDX, X_EBX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_MUL:
            ld_v(C, X_EAX, X_EDX, a); ld_v(C, X_ECX, X_EBX, b);
            /* imul edx, ecx; imul ebx, eax; add ebx, edx; mul ecx; add edx, ebx */
            b8(C, 0x0F); b8(C, 0xAF); b8(C, 0xD1); /* imul edx, ecx */
            b8(C, 0x0F); b8(C, 0xAF); b8(C, 0xD8); /* imul ebx, eax */
            x_add_r_r(C, X_EBX, X_EDX);
            b8(C, 0xF7); b8(C, 0xE1);             /* mul ecx -> edx:eax */
            x_add_r_r(C, X_EDX, X_EBX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_SDIV: ld_v(C, X_EAX, X_EDX, a); ld_v(C, X_ECX, X_EBX, b); emit_call_hlp(C, 1); st_v(C, d, X_EAX, X_EDX); break;
        case NIR_SMOD: ld_v(C, X_EAX, X_EDX, a); ld_v(C, X_ECX, X_EBX, b); emit_call_hlp(C, 1); st_v(C, d, X_ECX, X_EBX); break;
        case NIR_UDIV: ld_v(C, X_EAX, X_EDX, a); ld_v(C, X_ECX, X_EBX, b); emit_call_hlp(C, 0); st_v(C, d, X_EAX, X_EDX); break;
        case NIR_UMOD: ld_v(C, X_EAX, X_EDX, a); ld_v(C, X_ECX, X_EBX, b); emit_call_hlp(C, 0); st_v(C, d, X_ECX, X_EBX); break;
        case NIR_NEG:
            ld_v(C, X_EAX, X_EDX, a);
            b8(C, 0xF7); b8(C, 0xD8);             /* neg eax */
            b8(C, 0x83); b8(C, 0xD2); b8(C, 0);   /* adc edx, 0 */
            b8(C, 0xF7); b8(C, 0xDA);             /* neg edx */
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_AND:
            ld_v(C, X_EAX, X_EDX, a); ld_v(C, X_ECX, X_EBX, b);
            x_and_r_r(C, X_EAX, X_ECX); x_and_r_r(C, X_EDX, X_EBX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_OR:
            ld_v(C, X_EAX, X_EDX, a); ld_v(C, X_ECX, X_EBX, b);
            x_or_r_r(C, X_EAX, X_ECX); x_or_r_r(C, X_EDX, X_EBX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_XOR:
            ld_v(C, X_EAX, X_EDX, a); ld_v(C, X_ECX, X_EBX, b);
            x_xor_r_r(C, X_EAX, X_ECX); x_xor_r_r(C, X_EDX, X_EBX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_NOT:
            ld_v(C, X_EAX, X_EDX, a);
            b8(C, 0xF7); b8(C, 0xD0); /* not eax */
            b8(C, 0xF7); b8(C, 0xD2); /* not edx */
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_SHL:
            ld_v(C, X_EAX, X_EDX, a); x_mov_r_m(C, X_ECX, X_EBP, vreg_off(b));
            b8(C, 0x0F); b8(C, 0xA5); b8(C, 0xC2); /* shld edx, eax, cl */
            b8(C, 0xD3); b8(C, 0xE0);             /* shl eax, cl */
            b8(C, 0xF6); b8(C, 0xC1); b8(C, 32);  /* test cl, 32 */
            b8(C, 0x74); b8(C, 4);                /* jz +4 */
            x_mov_r_r(C, X_EDX, X_EAX);
            x_xor_r_r(C, X_EAX, X_EAX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_SHR:
            ld_v(C, X_EAX, X_EDX, a); x_mov_r_m(C, X_ECX, X_EBP, vreg_off(b));
            b8(C, 0x0F); b8(C, 0xAD); b8(C, 0xD0); /* shrd eax, edx, cl */
            b8(C, 0xD3); b8(C, 0xEA);             /* shr edx, cl */
            b8(C, 0xF6); b8(C, 0xC1); b8(C, 32);
            b8(C, 0x74); b8(C, 4);
            x_mov_r_r(C, X_EAX, X_EDX);
            x_xor_r_r(C, X_EDX, X_EDX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_SAR:
            ld_v(C, X_EAX, X_EDX, a); x_mov_r_m(C, X_ECX, X_EBP, vreg_off(b));
            b8(C, 0x0F); b8(C, 0xAD); b8(C, 0xD0); /* shrd eax, edx, cl */
            b8(C, 0xD3); b8(C, 0xFA);             /* sar edx, cl */
            b8(C, 0xF6); b8(C, 0xC1); b8(C, 32);
            b8(C, 0x74); b8(C, 5);
            x_mov_r_r(C, X_EAX, X_EDX);
            b8(C, 0xC1); b8(C, 0xFA); b8(C, 31);  /* sar edx, 31 */
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_ROR32:
            x_mov_r_m(C, X_EAX, X_EBP, vreg_off(a));
            x_mov_r_m(C, X_ECX, X_EBP, vreg_off(b));
            b8(C, 0xD3); b8(C, 0xC8); /* ror eax, cl */
            x_xor_r_r(C, X_EDX, X_EDX);
            st_v(C, d, X_EAX, X_EDX);
            break;

        /* 64-bit integer comparisons */
        case NIR_EQ: case NIR_NE:
            ld_v(C, X_EAX, X_EDX, a); ld_v(C, X_ECX, X_EBX, b);
            x_xor_r_r(C, X_EAX, X_ECX); x_xor_r_r(C, X_EDX, X_EBX);
            x_or_r_r(C, X_EAX, X_EDX);
            x_setcc_al(C, in->op == NIR_EQ ? 0x04 : 0x05);
            x_movzx_eax_al(C); x_xor_r_r(C, X_EDX, X_EDX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        case NIR_LT: case NIR_GE: case NIR_ULT: {
            ld_v(C, X_EAX, X_EDX, a); ld_v(C, X_ECX, X_EBX, b);
            x_sub_r_r(C, X_EAX, X_ECX); x_sbb_r_r(C, X_EDX, X_EBX);
            uint8_t cc = in->op == NIR_LT ? 0x0C : in->op == NIR_GE ? 0x0D : 0x02; /* L/GE/B */
            x_setcc_al(C, cc); x_movzx_eax_al(C); x_xor_r_r(C, X_EDX, X_EDX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        }
        case NIR_GT: case NIR_LE: {
            ld_v(C, X_EAX, X_EDX, b); ld_v(C, X_ECX, X_EBX, a);
            x_sub_r_r(C, X_EAX, X_ECX); x_sbb_r_r(C, X_EDX, X_EBX);
            x_setcc_al(C, in->op == NIR_GT ? 0x0C : 0x0D);
            x_movzx_eax_al(C); x_xor_r_r(C, X_EDX, X_EDX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        }

        /* IEEE-754 Float64 (SSE2 directly from vreg slots!) */
        case NIR_FADD: case NIR_FSUB: case NIR_FMUL: case NIR_FDIV: {
            x_movsd_x_m(C, 0, X_EBP, vreg_off(a));
            x_movsd_x_m(C, 1, X_EBP, vreg_off(b));
            uint8_t op = in->op == NIR_FADD ? 0x58 : in->op == NIR_FSUB ? 0x5C :
                         in->op == NIR_FMUL ? 0x59 : 0x5E;
            b8(C, 0xF2); b8(C, 0x0F); b8(C, op); b8(C, 0xC1); /* op xmm0, xmm1 */
            x_movsd_m_x(C, X_EBP, vreg_off(d), 0);
            break;
        }
        case NIR_FNEG:
            x_movsd_x_m(C, 0, X_EBP, vreg_off(a));
            x_movsd_x_abs(C, 1, C->const_sign_va);
            b8(C, 0x66); b8(C, 0x0F); b8(C, 0x57); b8(C, 0xC1); /* xorpd xmm0, xmm1 */
            x_movsd_m_x(C, X_EBP, vreg_off(d), 0);
            break;
        case NIR_FSQRT:
            x_movsd_x_m(C, 0, X_EBP, vreg_off(a));
            b8(C, 0xF2); b8(C, 0x0F); b8(C, 0x51); b8(C, 0xC0); /* sqrtsd xmm0, xmm0 */
            x_movsd_m_x(C, X_EBP, vreg_off(d), 0);
            break;
        case NIR_I2F:
            ld_v(C, X_EAX, X_EDX, a); emit_call_hlp(C, 2); st_v(C, d, X_EAX, X_EDX); break;
        case NIR_F2I:
            ld_v(C, X_EAX, X_EDX, a); emit_call_hlp(C, 3); st_v(C, d, X_EAX, X_EDX); break;
        case NIR_FEQ: case NIR_FNE: case NIR_FLT: case NIR_FLE: case NIR_FGT: case NIR_FGE: {
            int swap = (in->op == NIR_FLT || in->op == NIR_FLE);
            x_movsd_x_m(C, 0, X_EBP, vreg_off(swap ? b : a));
            x_movsd_x_m(C, 1, X_EBP, vreg_off(swap ? a : b));
            b8(C, 0x66); b8(C, 0x0F); b8(C, 0x2E); b8(C, 0xC1); /* ucomisd xmm0, xmm1 */
            if (in->op == NIR_FEQ) {
                x_setcc_al(C, 0x04); /* sete al */
                b8(C, 0x0F); b8(C, 0x9B); b8(C, 0xC1); /* setnp cl */
                b8(C, 0x20); b8(C, 0xC8); /* and al, cl */
            } else if (in->op == NIR_FNE) {
                x_setcc_al(C, 0x05); /* setne al */
                b8(C, 0x0F); b8(C, 0x9A); b8(C, 0xC1); /* setp cl */
                b8(C, 0x08); b8(C, 0xC8); /* or al, cl */
            } else if (in->op == NIR_FLT || in->op == NIR_FGT) {
                x_setcc_al(C, 0x07); /* seta al (CF=0 && ZF=0 -> strictly greater & ordered!) */
            } else {
                x_setcc_al(C, 0x03); /* setae al (CF=0 -> >= & ordered!) */
            }
            x_movzx_eax_al(C); x_xor_r_r(C, X_EDX, X_EDX);
            st_v(C, d, X_EAX, X_EDX);
            break;
        }

        /* Linux i386 Syscall: eax=sysno, ebx,ecx,edx,esi,edi,ebp = args[0..5], int 0x80 */
        case NIR_SYSCALL: {
            x_push(C, X_EBP);
            int sys_regs[5] = { X_EBX, X_ECX, X_EDX, X_ESI, X_EDI };
            for (int si = 0; si < in->sz && si < 5; si++)
                x_mov_r_m(C, sys_regs[si], X_ESP, 4 + si * 8);
            if (in->sz >= 6)
                x_mov_r_m(C, X_EBP, X_ESP, 4 + 5 * 8);
            x_mov_r_imm(C, X_EAX, (uint32_t)x86_sysno((NirSyscallId)in->imm32));
            b8(C, 0xCD); b8(C, 0x80); /* int 0x80 */
            x_pop(C, X_EBP);
            b8(C, 0x99); /* cdq (sign-extend eax into edx:eax) */
            st_v(C, d, X_EAX, X_EDX);
            break;
        }
        }
    }

    for (int i = 0; i < nlfix; i++) {
        int32_t rel = (int32_t)((int64_t)lbl_off[lfix[i].target] - (int64_t)(lfix[i].pos + 4));
        patch32(&C->code, lfix[i].pos, (uint32_t)rel);
    }

    free(lbl_off);
    free(lfix);
}

static int nir_emit_x86_os(const NirModule *m, const char *out_path,
                           char *err, size_t err_size, int android) {
    X86Ctx C;
    memset(&C, 0, sizeof(C));
    buf_init(&C.code);
    C.func_off = calloc((size_t)m->nfuncs, sizeof(size_t));

    C.rodata_off = 0;
    buf_bytes(&C.code, m->rodata.data, m->rodata.len);
    while (C.code.len & 7u) buf_u8(&C.code, 0);
    size_t hdr_off = android ? elf_text_offset_32_android() : elf_text_offset_32();
    uint32_t text_va = NIR_TEXT_BASE + (uint32_t)hdr_off;
    uint32_t rodata_vaddr = text_va + (uint32_t)C.rodata_off;

    /* Append 2 SSE2 double constants to rodata */
    C.const_2p32_va = text_va + (uint32_t)C.code.len;
    buf_u64(&C.code, 0x41F0000000000000ULL); /* 4294967296.0 */
    C.const_sign_va = text_va + (uint32_t)C.code.len;
    buf_u64(&C.code, 0x8000000000000000ULL); /* -0.0 sign mask */

    /* _start */
    size_t entry_off = C.code.len;
    x_mov_r_imm(&C, X_ECX, NIR_BSS_BASE);
    x_mov_r_m(&C, X_EAX, X_ESP, 0);
    x_xor_r_r(&C, X_EDX, X_EDX);
    x_mov_m_r(&C, X_ECX, NIR_BSS_ARGC,     X_EAX);
    x_mov_m_r(&C, X_ECX, NIR_BSS_ARGC + 4, X_EDX);
    x_mov_r_r(&C, X_EAX, X_ESP); x_add_r_imm(&C, X_EAX, 4);
    x_mov_m_r(&C, X_ECX, NIR_BSS_ARGV,     X_EAX);
    x_mov_m_r(&C, X_ECX, NIR_BSS_ARGV + 4, X_EDX);
    b8(&C, 0xE8);
    push_fix(&C.fn_fix, &C.nfn_fix, &C.cfn_fix, (X86Fix){ C.code.len, m->entry_func });
    b32(&C, 0);
    x_xor_r_r(&C, X_EBX, X_EBX);
    x_mov_r_imm(&C, X_EAX, 252); /* exit_group */
    b8(&C, 0xCD); b8(&C, 0x80);

    for (int i = 0; i < m->nfuncs; i++) {
        if (!m->funcs[i].used) continue;
        C.func_off[i] = C.code.len;
        emit_func_x86(&C, &m->funcs[i], rodata_vaddr);
    }

    emit_helpers_x86(&C);

    for (int i = 0; i < C.nfn_fix; i++) {
        int32_t rel = (int32_t)((int64_t)C.func_off[C.fn_fix[i].target] - (int64_t)(C.fn_fix[i].pos + 4));
        patch32(&C.code, C.fn_fix[i].pos, (uint32_t)rel);
    }
    size_t hlps[4] = { C.hlp_udivmod64, C.hlp_sdivmod64, C.hlp_i2f64, C.hlp_f2i64 };
    for (int i = 0; i < C.nhlp_fix; i++) {
        int32_t rel = (int32_t)((int64_t)hlps[C.hlp_fix[i].target] - (int64_t)(C.hlp_fix[i].pos + 4));
        patch32(&C.code, C.hlp_fix[i].pos, (uint32_t)rel);
    }

    int rc = android
        ? elf_write_32_android(out_path, &C.code, entry_off,
                               SUB_EM_386, 0,
                               NIR_TEXT_BASE, NIR_BSS_BASE, NIR_BSS_SIZE)
        : elf_write_32(out_path, &C.code, entry_off,
                       SUB_EM_386, 0,
                       NIR_TEXT_BASE, NIR_BSS_BASE, NIR_BSS_SIZE);
    if (rc != 0 && err && err_size)
        snprintf(err, err_size, "x86-32 backend: failed to write ELF32 '%s'", out_path);

    free(C.func_off);
    free(C.fn_fix);
    free(C.hlp_fix);
    buf_free(&C.code);
    return rc;
}

int nir_emit_x86(const NirModule *m, const char *out_path, char *err, size_t err_size) {
    return nir_emit_x86_os(m, out_path, err, err_size, 0);
}

static int x86_native_compile_os(ASTNode *program, const char *out_path,
                                 char *err, size_t err_size, int android) {
    NirModule m;
    if (nir_lower_program(program, &m) != 0) {
        if (err && err_size) snprintf(err, err_size, "x86-32 backend: %s", m.err);
        nir_module_free(&m);
        return 1;
    }
    int rc = nir_emit_x86_os(&m, out_path, err, err_size, android);
    nir_module_free(&m);
    return rc;
}

int x86_native_compile(ASTNode *program, const char *out_path, char *err, size_t err_size) {
    return x86_native_compile_os(program, out_path, err, err_size, 0);
}

int x86_native_compile_android(ASTNode *program, const char *out_path, char *err, size_t err_size) {
    return x86_native_compile_os(program, out_path, err, err_size, 1);
}
