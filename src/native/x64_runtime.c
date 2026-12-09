#define _GNU_SOURCE
/* ========================================
   SUB Language - native runtime, emitted as machine code
   ----------------------------------------
   A binary produced by this backend links against nothing. Everything a SUB
   program needs at runtime - allocation, writing to stdout, turning numbers
   into text, string handling - is emitted here as x86-64 instructions and
   copied into the executable ahead of the user's own code.

   The routines follow the SUB native ABI described in x64_internal.h. They
   are written against a deliberately small instruction repertoire and use no
   libc, so the only thing between a running SUB program and the kernel is a
   `syscall`.
   ======================================== */

#include "x64_internal.h"
#include "native_asm.h"
#include "windows_compat.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T (&c->text)

/* ----------------------------------------------------------------
   Context bookkeeping
   ---------------------------------------------------------------- */

static void *grow(void *p, int *cap, size_t elem) {
    int n = *cap ? *cap * 2 : 16;
    void *q = realloc(p, (size_t)n * elem);
    if (!q) abort();
    *cap = n;
    return q;
}

void nc_call_rt(NCtx *c, RtId id) {
    size_t site = e_call(T);
    if (c->rtfix_n == c->rtfix_cap)
        c->rtfix = grow(c->rtfix, &c->rtfix_cap, sizeof(RtFix));
    c->rtfix[c->rtfix_n].site = site;
    c->rtfix[c->rtfix_n].id   = (int)id;
    c->rtfix_n++;
}

void nc_call_fn(NCtx *c, const char *name) {
    size_t site = e_call(T);
    if (c->fnfix_n == c->fnfix_cap)
        c->fnfix = grow(c->fnfix, &c->fnfix_cap, sizeof(FnFix));
    c->fnfix[c->fnfix_n].site = site;
    c->fnfix[c->fnfix_n].name = strdup(name ? name : "");
    c->fnfix_n++;
}

void nc_call_win(NCtx *c, int win_api_id) {
    size_t site = e_call_rip_rel32(T);
    if (c->winfix_n == c->winfix_cap)
        c->winfix = grow(c->winfix, &c->winfix_cap, sizeof(RtFix));
    c->winfix[c->winfix_n].site = site;
    c->winfix[c->winfix_n].id   = win_api_id;
    c->winfix_n++;
}

void nc_define_fn(NCtx *c, const char *name) {
    if (c->fns_n == c->fns_cap)
        c->fns = grow(c->fns, &c->fns_cap, sizeof(FnDef));
    c->fns[c->fns_n].name = strdup(name ? name : "");
    c->fns[c->fns_n].off  = c->text.len;
    c->fns_n++;
}

typedef struct { size_t off; size_t len; uint32_t hash; } InternSlot;
static InternSlot *g_intern_tab = NULL;
static int g_intern_len = 0, g_intern_cap = 0;
static const NCtx *g_intern_owner = NULL;

static uint32_t fnv_bytes(const void *p, size_t n) {
    uint32_t h = sub_asm_fnv1a_32(p, n);
    return h ? h : 1;
}

static void nc_intern_reset_if_needed(const NCtx *c) {
    if (g_intern_owner != c || c->rodata.len == 0) {
        g_intern_owner = c;
        g_intern_len = 0;
        if (g_intern_tab && g_intern_cap > 0)
            memset(g_intern_tab, 0, (size_t)g_intern_cap * sizeof(InternSlot));
    }
}

static void nc_intern_grow(void) {
    int ncap = g_intern_cap ? g_intern_cap * 2 : 256;
    InternSlot *nt = calloc((size_t)ncap, sizeof(InternSlot));
    if (!nt) abort();
    for (int i = 0; i < g_intern_cap; i++) {
        if (!g_intern_tab[i].hash) continue;
        uint32_t idx = g_intern_tab[i].hash & (uint32_t)(ncap - 1);
        while (nt[idx].hash) idx = (idx + 1) & (uint32_t)(ncap - 1);
        nt[idx] = g_intern_tab[i];
    }
    free(g_intern_tab);
    g_intern_tab = nt;
    g_intern_cap = ncap;
}

size_t nc_intern(NCtx *c, const void *bytes, size_t n) {
    nc_intern_reset_if_needed(c);
    if (g_intern_cap == 0 || g_intern_len * 4 >= g_intern_cap * 3)
        nc_intern_grow();
    uint32_t h = fnv_bytes(bytes, n);
    uint32_t mask = (uint32_t)(g_intern_cap - 1);
    uint32_t idx = h & mask;
    while (g_intern_tab[idx].hash) {
        if (g_intern_tab[idx].hash == h && g_intern_tab[idx].len == n &&
            sub_asm_memeq_fast(c->rodata.data + g_intern_tab[idx].off, bytes, n))
            return g_intern_tab[idx].off;
        idx = (idx + 1) & mask;
    }
    size_t off = c->rodata.len;
    buf_bytes(&c->rodata, bytes, n);
    g_intern_tab[idx].off = off;
    g_intern_tab[idx].len = n;
    g_intern_tab[idx].hash = h;
    g_intern_len++;
    return off;
}

size_t nc_intern_str(NCtx *c, const char *s) {
    return nc_intern(c, s, strlen(s) + 1);
}

void nc_load_data(NCtx *c, int reg, size_t rodata_off) {
    e_mov_r_imm64(T, reg, 0);
    size_t site = c->text.len - 8;
    if (c->dfix_n == c->dfix_cap)
        c->dfix = grow(c->dfix, &c->dfix_cap, sizeof(DataFix));
    c->dfix[c->dfix_n].site = site;
    c->dfix[c->dfix_n].off  = rodata_off;
    c->dfix_n++;
}

void nc_load_bss(NCtx *c, int reg, size_t bss_off) {
    e_mov_r_imm64(T, reg, 0);
    size_t site = c->text.len - 8;
    if (c->bfix_n == c->bfix_cap)
        c->bfix = grow(c->bfix, &c->bfix_cap, sizeof(DataFix));
    c->bfix[c->bfix_n].site = site;
    c->bfix[c->bfix_n].off  = bss_off;
    c->bfix_n++;
}

void nc_load_cstr(NCtx *c, int reg, const char *s) {
    nc_load_data(c, reg, nc_intern_str(c, s));
}

void nc_fail(NCtx *c, const char *fmt, ...) {
    if (c->failed) return;           /* keep the first reason, not the last */
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->err, sizeof(c->err), fmt, ap);
    va_end(ap);
    c->failed = 1;
}

void nc_resolve(NCtx *c, size_t rodata_off) {
    for (int i = 0; i < c->rtfix_n; i++)
        e_patch_rel32(T, c->rtfix[i].site, c->rt_off[c->rtfix[i].id]);

    int fcap = 64;
    while (fcap < c->fns_n * 2) fcap *= 2;
    int *ftab = calloc((size_t)fcap, sizeof(int)); /* stores index+1 */
    uint32_t fmask = (uint32_t)(fcap - 1);
    for (int j = 0; j < c->fns_n; j++) {
        uint32_t h = fnv_bytes(c->fns[j].name, strlen(c->fns[j].name)) & fmask;
        while (ftab[h]) h = (h + 1) & fmask;
        ftab[h] = j + 1;
    }

    for (int i = 0; i < c->fnfix_n; i++) {
        size_t target = 0;
        int found = 0;
        const char *name = c->fnfix[i].name;
        uint32_t h = fnv_bytes(name, strlen(name)) & fmask;
        while (ftab[h]) {
            int j = ftab[h] - 1;
            if (strcmp(c->fns[j].name, name) == 0) {
                target = c->fns[j].off; found = 1; break;
            }
            h = (h + 1) & fmask;
        }
        if (!found) nc_fail(c, "call to undefined function '%s'", name);
        e_patch_rel32(T, c->fnfix[i].site, target);
    }
    free(ftab);

    if (c->os != X64_OS_WINDOWS) {
        size_t hdr_off = (c->os == X64_OS_ANDROID)
                             ? elf64_android_text_offset()
                             : elf64_text_offset();
        uint64_t base = X64_TEXT_BASE + hdr_off + rodata_off;
        for (int i = 0; i < c->dfix_n; i++) {
            uint64_t addr = base + c->dfix[i].off;
            memcpy(c->text.data + c->dfix[i].site, &addr, 8);
        }
        for (int i = 0; i < c->bfix_n; i++) {
            uint64_t addr = X64_BSS_BASE + c->bfix[i].off;
            memcpy(c->text.data + c->bfix[i].site, &addr, 8);
        }
    }
}

/* ----------------------------------------------------------------
   Small emit helpers used by several routines
   ---------------------------------------------------------------- */

/* Store the literal byte `ch` at [cursor] and advance cursor. Clobbers RDX. */
static void put_char(NCtx *c, int cursor, int ch) {
    e_mov_r_imm64(T, RDX, (uint64_t)ch);
    e_mov_mem8_r(T, cursor, 0, RDX);
    e_add_r_imm(T, cursor, 1);
}

/* Jump target bookkeeping. A "site" is the offset of a rel32 to be filled in
   once the destination is known; `here` closes it at the current position. */
static void here(NCtx *c, size_t site) { e_patch_rel32(T, site, c->text.len); }

/* ----------------------------------------------------------------
   RT_ALLOC - bump allocator over the BSS heap
   ---------------------------------------------------------------- */

static void emit_alloc(NCtx *c) {
    /* Nothing is ever freed. SUB programs are short-lived and the heap is
       64 MB of lazily-faulted zero pages, so a bump pointer buys simplicity
       at a cost that has not yet mattered. */
    nc_load_bss(c, R11, 0);
    e_mov_r_mem(T, RAX, R11, 0);
    e_add_r_imm(T, RDI, 15);
    e_and_r_imm(T, RDI, -16);
    e_add_r_r(T, RDI, RAX);
    e_mov_mem_r(T, R11, 0, RDI);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_WRITE / RT_EWRITE / RT_PUTSN / RT_PUTS / RT_EPUTSN / RT_EPUTS
   ---------------------------------------------------------------- */

static void emit_write_fd(NCtx *c, int fd) {
    e_mov_r_r(T, RDX, RSI);
    e_mov_r_r(T, RSI, RDI);
    e_mov_r_imm64(T, RDI, (uint64_t)fd);
    e_mov_r_imm64(T, RAX, 1);
    e_syscall(T);
    e_ret(T);
}

static void emit_write(NCtx *c)  { emit_write_fd(c, 1); }
static void emit_ewrite(NCtx *c) { emit_write_fd(c, 2); }

/* ----------------------------------------------------------------
   RT_STRLEN
   ---------------------------------------------------------------- */

static void emit_strlen(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    e_xor_r_r(T, RAX, RAX);
    e_ret(T);
    here(c, nonnull);
    e_mov_r_r(T, RCX, RDI);

    /* Byte-scan until RCX is 16-byte aligned so aligned SSE2 loads never cross a page. */
    size_t align_loop = T->len;
    e_mov_r_r(T, RDX, RCX);
    e_and_r_imm(T, RDX, 15);
    size_t aligned = e_jcc(T, CC_E);
    e_movzx_r_mem8(T, RDX, RCX, 0);
    e_test_r_r(T, RDX, RDX);
    size_t done_align = e_jcc(T, CC_E);
    e_add_r_imm(T, RCX, 1);
    size_t back_align = e_jmp(T); e_patch_rel32(T, back_align, align_loop);
    here(c, aligned);

    /* 16-byte baseline SSE2 NUL scan: movdqa + pcmpeqb + pmovmskb + bsf. */
    e_pxor(T, XMM0, XMM0);
    size_t vec_loop = T->len;
    e_movdqa_x_mem(T, XMM1, RCX, 0);
    e_pcmpeqb_x_x(T, XMM1, XMM0);
    e_pmovmskb_r_x(T, RAX, XMM1);
    e_test_r_r(T, RAX, RAX);
    size_t has_zero = e_jcc(T, CC_NE);
    e_add_r_imm(T, RCX, 16);
    size_t back_vec = e_jmp(T); e_patch_rel32(T, back_vec, vec_loop);

    here(c, has_zero);
    e_bsf_r_r(T, RAX, RAX);
    e_add_r_r(T, RCX, RAX);

    here(c, done_align);
    e_mov_r_r(T, RAX, RCX);
    e_sub_r_r(T, RAX, RDI);
    e_ret(T);
}

static void emit_puts_fd(NCtx *c, RtId write_id, int newline) {
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    nc_load_cstr(c, RDI, "null");
    here(c, nonnull);
    e_push(T, RDI);
    nc_call_rt(c, RT_STRLEN);
    e_pop(T, RDI);
    e_mov_r_r(T, RSI, RAX);
    nc_call_rt(c, write_id);
    if (newline) {
        nc_load_cstr(c, RDI, "\n");
        e_mov_r_imm64(T, RSI, 1);
        nc_call_rt(c, write_id);
    }
    e_ret(T);
}

static void emit_putsn(NCtx *c)  { emit_puts_fd(c, RT_WRITE, 0); }
static void emit_puts(NCtx *c)   { emit_puts_fd(c, RT_WRITE, 1); }
static void emit_eputsn(NCtx *c) { emit_puts_fd(c, RT_EWRITE, 0); }
static void emit_eputs(NCtx *c)  { emit_puts_fd(c, RT_EWRITE, 1); }

/* ----------------------------------------------------------------
   RT_I2S - signed 64-bit integer to decimal
   ---------------------------------------------------------------- */

static void emit_i2s(NCtx *c) {
    e_push(T, RBX);
    e_push(T, R12);
    e_mov_r_r(T, R12, RDI);              /* value */
    e_mov_r_imm64(T, RDI, 32);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, RBX, RAX);              /* buffer */

    e_mov_r_r(T, RCX, RBX);
    e_add_r_imm(T, RCX, 31);
    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, RCX, 0, RDX);        /* terminating NUL */

    e_xor_r_r(T, R8, R8);                /* negative? */
    e_mov_r_r(T, RAX, R12);
    e_test_r_r(T, RAX, RAX);
    size_t pos = e_jcc(T, CC_NS);
    e_mov_r_imm64(T, R8, 1);
    e_neg_r(T, RAX);
    here(c, pos);

    e_mov_r_imm64(T, R10, 10);
    size_t loop = T->len;
    e_xor_r_r(T, RDX, RDX);
    e_div_r(T, R10);                     /* rax = q, rdx = digit */
    e_add_r_imm(T, RDX, '0');
    e_sub_r_imm(T, RCX, 1);
    e_mov_mem8_r(T, RCX, 0, RDX);
    e_test_r_r(T, RAX, RAX);
    size_t again = e_jcc(T, CC_NE);
    e_patch_rel32(T, again, loop);

    e_test_r_r(T, R8, R8);
    size_t done = e_jcc(T, CC_E);
    e_sub_r_imm(T, RCX, 1);
    e_mov_r_imm64(T, RDX, '-');
    e_mov_mem8_r(T, RCX, 0, RDX);
    here(c, done);

    e_mov_r_r(T, RAX, RCX);
    e_pop(T, R12);
    e_pop(T, RBX);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_B2S
   ---------------------------------------------------------------- */

static void emit_b2s(NCtx *c) {
    nc_load_cstr(c, RAX, "false");
    nc_load_cstr(c, RCX, "true");
    e_test_r_r(T, RDI, RDI);
    e_cmovcc_r_r(T, CC_NE, RAX, RCX);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_CONCAT
   ---------------------------------------------------------------- */

static void emit_concat(NCtx *c) {
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_r(T, R13, RSI);

    e_mov_r_r(T, RDI, R12); nc_call_rt(c, RT_STRLEN); e_mov_r_r(T, R14, RAX);
    e_mov_r_r(T, RDI, R13); nc_call_rt(c, RT_STRLEN); e_mov_r_r(T, R15, RAX);

    e_mov_r_r(T, RDI, R14);
    e_add_r_r(T, RDI, R15);
    e_add_r_imm(T, RDI, 1);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, RBX, RAX);              /* destination base */
    e_mov_r_r(T, RDI, RBX);

    /* Inline rep movsb copies without extra call overhead; RDI advances automatically. */
    e_test_r_r(T, R14, R14);
    size_t skip1 = e_jcc(T, CC_E);
    e_mov_r_r(T, RSI, R12);
    e_mov_r_r(T, RCX, R14);
    e_rep_movsb(T);
    here(c, skip1);

    e_test_r_r(T, R15, R15);
    size_t skip2 = e_jcc(T, CC_E);
    e_mov_r_r(T, RSI, R13);
    e_mov_r_r(T, RCX, R15);
    e_rep_movsb(T);
    here(c, skip2);

    /* NUL terminator at RDI (RBX + R14 + R15) */
    e_xor_r_r(T, R8, R8);
    e_mov_mem8_r(T, RDI, 0, R8);

    e_mov_r_r(T, RAX, RBX);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_STRCMP
   ---------------------------------------------------------------- */

static void emit_strcmp(NCtx *c) {
    e_cmp_r_r(T, RDI, RSI);
    size_t same = e_jcc(T, CC_E);
    e_test_r_r(T, RDI, RDI);
    size_t a_null = e_jcc(T, CC_E);
    e_test_r_r(T, RSI, RSI);
    size_t b_null = e_jcc(T, CC_E);

    size_t top = T->len;
    e_movzx_r_mem8(T, RAX, RDI, 0);
    e_movzx_r_mem8(T, RCX, RSI, 0);
    e_cmp_r_r(T, RAX, RCX);
    size_t diff = e_jcc(T, CC_NE);
    e_test_r_r(T, RAX, RAX);
    size_t eq = e_jcc(T, CC_E);
    e_add_r_imm(T, RDI, 1);
    e_add_r_imm(T, RSI, 1);
    size_t back = e_jmp(T); e_patch_rel32(T, back, top);

    here(c, diff);
    e_sub_r_r(T, RAX, RCX);
    e_ret(T);

    here(c, same); here(c, eq);
    e_xor_r_r(T, RAX, RAX);
    e_ret(T);

    here(c, a_null);
    e_mov_r_imm64(T, RAX, (uint64_t)-1);
    e_ret(T);

    here(c, b_null);
    e_mov_r_imm64(T, RAX, 1);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_STRCASE - upper (rsi=1) / lower (rsi=0)
   ---------------------------------------------------------------- */

static void emit_strcase(NCtx *c) {
    e_push(T, R12); e_push(T, R13);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_r(T, R13, RSI);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, RDI, RAX);
    e_add_r_imm(T, RDI, 1);
    nc_call_rt(c, RT_ALLOC);

    e_mov_r_r(T, RCX, RAX);
    e_mov_r_r(T, RDX, R12);
    size_t top = T->len;
    e_movzx_r_mem8(T, R8, RDX, 0);
    e_test_r_r(T, R8, R8);
    size_t out = e_jcc(T, CC_E);

    e_test_r_r(T, R13, R13);
    size_t to_lower = e_jcc(T, CC_E);
    /* upper: 'a'..'z' -> subtract 32 */
    e_cmp_r_imm(T, R8, 'a');
    size_t u1 = e_jcc(T, CC_L);
    e_cmp_r_imm(T, R8, 'z');
    size_t u2 = e_jcc(T, CC_G);
    e_sub_r_imm(T, R8, 32);
    size_t to_store = e_jmp(T);
    here(c, u1); here(c, u2);
    size_t to_store2 = e_jmp(T);
    /* lower: 'A'..'Z' -> add 32 */
    here(c, to_lower);
    e_cmp_r_imm(T, R8, 'A');
    size_t l1 = e_jcc(T, CC_L);
    e_cmp_r_imm(T, R8, 'Z');
    size_t l2 = e_jcc(T, CC_G);
    e_add_r_imm(T, R8, 32);
    here(c, l1); here(c, l2);
    here(c, to_store); here(c, to_store2);

    e_mov_mem8_r(T, RCX, 0, R8);
    e_add_r_imm(T, RCX, 1);
    e_add_r_imm(T, RDX, 1);
    size_t back = e_jmp(T); e_patch_rel32(T, back, top);

    here(c, out);
    e_xor_r_r(T, R8, R8);
    e_mov_mem8_r(T, RCX, 0, R8);
    e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_TRIM
   ---------------------------------------------------------------- */

/* Emits: compare the byte in `reg` against space/tab/newline/CR and jump to
   the collected sites when it is whitespace. */
static void ws_checks(NCtx *c, int reg, size_t *sites, int *n) {
    static const int ws[] = { ' ', '\t', '\n', '\r' };
    for (int i = 0; i < 4; i++) {
        e_cmp_r_imm(T, reg, ws[i]);
        sites[(*n)++] = e_jcc(T, CC_E);
    }
}

static void emit_trim(NCtx *c) {
    e_push(T, R12); e_push(T, R13);

    e_mov_r_r(T, RCX, RDI);
    size_t lead = T->len;
    e_movzx_r_mem8(T, RDX, RCX, 0);
    size_t sites[4]; int n = 0;
    ws_checks(c, RDX, sites, &n);
    size_t lead_done = e_jmp(T);
    for (int i = 0; i < n; i++) here(c, sites[i]);
    e_add_r_imm(T, RCX, 1);
    size_t back = e_jmp(T); e_patch_rel32(T, back, lead);
    here(c, lead_done);

    e_mov_r_r(T, RSI, RCX);
    size_t find = T->len;
    e_movzx_r_mem8(T, RDX, RSI, 0);
    e_test_r_r(T, RDX, RDX);
    size_t found = e_jcc(T, CC_E);
    e_add_r_imm(T, RSI, 1);
    back = e_jmp(T); e_patch_rel32(T, back, find);
    here(c, found);

    size_t bk = T->len;
    e_cmp_r_r(T, RSI, RCX);
    size_t len_done = e_jcc(T, CC_BE);
    e_movzx_r_mem8(T, RDX, RSI, -1);
    n = 0;
    ws_checks(c, RDX, sites, &n);
    size_t len_done2 = e_jmp(T);
    for (int i = 0; i < n; i++) here(c, sites[i]);
    e_sub_r_imm(T, RSI, 1);
    back = e_jmp(T); e_patch_rel32(T, back, bk);
    here(c, len_done); here(c, len_done2);

    e_mov_r_r(T, R12, RCX);              /* start */
    e_mov_r_r(T, R13, RSI);
    e_sub_r_r(T, R13, R12);              /* length */

    e_mov_r_r(T, RDI, R13);
    e_add_r_imm(T, RDI, 1);
    nc_call_rt(c, RT_ALLOC);

    e_mov_r_r(T, RCX, RAX);
    e_mov_r_r(T, RDX, R12);
    size_t top = T->len;
    e_test_r_r(T, R13, R13);
    size_t out = e_jcc(T, CC_E);
    e_movzx_r_mem8(T, R8, RDX, 0);
    e_mov_mem8_r(T, RCX, 0, R8);
    e_add_r_imm(T, RCX, 1);
    e_add_r_imm(T, RDX, 1);
    e_sub_r_imm(T, R13, 1);
    back = e_jmp(T); e_patch_rel32(T, back, top);
    here(c, out);
    e_xor_r_r(T, R8, R8);
    e_mov_mem8_r(T, RCX, 0, R8);

    e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* ----------------------------------------------------------------
   Integer division and modulo
   ----------------------------------------------------------------
   SUB's `/` on two integers truncates toward zero, matching the interpreter.
   Division by zero yields 0 rather than trapping, so a SUB program cannot be
   killed by SIGFPE; and `x / -1` is special-cased because IDIV raises #DE on
   LLONG_MIN / -1. */

/* ----------------------------------------------------------------
   RT_FIND, RT_SUBSTR, RT_CHARAT, RT_CONTAINS, RT_REPLACE, RT_SPLIT, RT_JOIN

   The character-level string builtins. The interpreter is the specification
   for all of them, and it is stricter than the obvious implementation in
   several places: substring clamps both bounds into the string rather than
   counting a negative one from the end, replace leaves the string alone when
   the pattern is empty, split keeps empty fields and always yields at least
   one, and char_at counts a negative index from the end but stops the
   program when the result is still outside.
   ---------------------------------------------------------------- */

/* rdi=haystack, rsi=needle, rdx=start -> rax = index, or -1.
   An empty needle matches at `start`, which is what makes contains(s, "")
   true the way strstr does. */
static void emit_find(NCtx *c) {
    e_push(T, R12); e_push(T, R13); e_push(T, R14);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_r(T, R13, RSI);
    e_mov_r_r(T, R14, RDX);              /* i */

    size_t loop = T->len;
    e_mov_r_r(T, RCX, R12);
    e_add_r_r(T, RCX, R14);              /* p = hay + i */
    e_mov_r_r(T, RDX, R13);              /* q = needle */

    size_t inner = T->len;
    e_movzx_r_mem8(T, R8, RDX, 0);
    e_test_r_r(T, R8, R8);
    size_t found = e_jcc(T, CC_E);       /* needle ran out: a match */
    e_movzx_r_mem8(T, R9, RCX, 0);
    e_test_r_r(T, R9, R9);
    size_t missing = e_jcc(T, CC_E);     /* haystack ran out: no match */
    e_cmp_r_r(T, R8, R9);
    size_t advance = e_jcc(T, CC_NE);
    e_add_r_imm(T, RCX, 1);
    e_add_r_imm(T, RDX, 1);
    size_t back = e_jmp(T); e_patch_rel32(T, back, inner);

    here(c, advance);
    e_add_r_imm(T, R14, 1);
    size_t again = e_jmp(T); e_patch_rel32(T, again, loop);

    here(c, found);
    e_mov_r_r(T, RAX, R14);
    size_t out = e_jmp(T);

    here(c, missing);
    e_mov_r_imm64(T, RAX, (uint64_t)-1);

    here(c, out);
    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* rdi=ptr, rsi=start, rdx=end -> rax = a fresh copy of [start, end) */
static void emit_substr(NCtx *c) {
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_r(T, R13, RSI);              /* start */
    e_mov_r_r(T, R14, RDX);              /* end */

    e_mov_r_r(T, RDI, R12);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, RBX, RAX);              /* n */

    /* Both bounds into [0, n], then start no further along than end. */
    e_xor_r_r(T, RCX, RCX);
    e_cmp_r_r(T, R13, RCX);
    e_cmovcc_r_r(T, CC_L, R13, RCX);
    e_cmp_r_r(T, R14, RCX);
    e_cmovcc_r_r(T, CC_L, R14, RCX);
    e_cmp_r_r(T, R13, RBX);
    e_cmovcc_r_r(T, CC_G, R13, RBX);
    e_cmp_r_r(T, R14, RBX);
    e_cmovcc_r_r(T, CC_G, R14, RBX);
    e_cmp_r_r(T, R13, R14);
    e_cmovcc_r_r(T, CC_G, R13, R14);

    e_sub_r_r(T, R14, R13);              /* length */
    e_mov_r_r(T, RDI, R14);
    e_add_r_imm(T, RDI, 1);
    nc_call_rt(c, RT_ALLOC);

    e_mov_r_r(T, RCX, RAX);              /* write cursor; rax is the answer */
    e_mov_r_r(T, RDX, R12);
    e_add_r_r(T, RDX, R13);              /* read cursor */
    e_xor_r_r(T, R9, R9);
    size_t top = T->len;
    e_cmp_r_r(T, R9, R14);
    size_t done = e_jcc(T, CC_GE);
    e_movzx_r_mem8(T, R8, RDX, 0);
    e_mov_mem8_r(T, RCX, 0, R8);
    e_add_r_imm(T, RCX, 1);
    e_add_r_imm(T, RDX, 1);
    e_add_r_imm(T, R9, 1);
    size_t back = e_jmp(T); e_patch_rel32(T, back, top);
    here(c, done);
    e_xor_r_r(T, R8, R8);
    e_mov_mem8_r(T, RCX, 0, R8);

    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_ret(T);
}

/* rdi=ptr, rsi=index -> rax = a one-character string. A negative index
   counts from the end; anything still outside stops the program. */
static void emit_charat(NCtx *c) {
    e_push(T, R12); e_push(T, R13); e_push(T, R14);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_r(T, R13, RSI);

    e_mov_r_r(T, RDI, R12);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, R14, RAX);              /* n */

    e_xor_r_r(T, RCX, RCX);
    e_cmp_r_r(T, R13, RCX);
    size_t nonneg = e_jcc(T, CC_GE);
    e_add_r_r(T, R13, R14);
    here(c, nonneg);

    e_xor_r_r(T, RCX, RCX);
    e_cmp_r_r(T, R13, RCX);
    size_t low = e_jcc(T, CC_L);
    e_cmp_r_r(T, R13, R14);
    size_t high = e_jcc(T, CC_GE);
    size_t ok = e_jmp(T);
    here(c, low); here(c, high);
    nc_load_cstr(c, RDI, "char_at index out of range");
    nc_call_rt(c, RT_DIE);
    here(c, ok);

    e_mov_r_imm64(T, RDI, 2);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, RCX, R12);
    e_add_r_r(T, RCX, R13);
    e_movzx_r_mem8(T, R8, RCX, 0);
    e_mov_mem8_r(T, RAX, 0, R8);
    e_xor_r_r(T, R8, R8);
    e_mov_mem8_r(T, RAX, 1, R8);

    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* rdi=haystack, rsi=needle -> rax = 0 or 1 */
static void emit_contains(NCtx *c) {
    e_xor_r_r(T, RDX, RDX);
    nc_call_rt(c, RT_FIND);
    e_mov_r_imm64(T, RCX, (uint64_t)-1);
    e_cmp_r_r(T, RAX, RCX);
    e_setcc(T, CC_NE, RAX);
    e_movzx_r_r8(T, RAX, RAX);
    e_ret(T);
}

/* rdi=ptr, rsi=old, rdx=new -> rax = ptr. An empty pattern gives the string
   back unchanged rather than being inserted between every character.

   Built by concatenation -- the run before each hit, then the replacement.
   That allocates more than a counted single pass would, and it is a great
   deal easier to be sure of; RBP is pressed into service as a sixth
   callee-saved register to hold the search position across the calls. */
static void emit_replace(NCtx *c) {
    e_push(T, RBX); e_push(T, RBP); e_push(T, R12);
    e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, R12, RDI);              /* s */
    e_mov_r_r(T, R13, RSI);              /* old */
    e_mov_r_r(T, R14, RDX);              /* new */

    e_mov_r_r(T, RDI, R13);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, R15, RAX);              /* old length */
    e_test_r_r(T, R15, R15);
    size_t nonempty = e_jcc(T, CC_NE);
    e_mov_r_r(T, RAX, R12);
    size_t bail = e_jmp(T);
    here(c, nonempty);

    nc_load_cstr(c, RBX, "");            /* result so far */
    e_xor_r_r(T, RBP, RBP);              /* pos */

    size_t loop = T->len;
    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, R13);
    e_mov_r_r(T, RDX, RBP);
    nc_call_rt(c, RT_FIND);
    e_mov_r_imm64(T, RCX, (uint64_t)-1);
    e_cmp_r_r(T, RAX, RCX);
    size_t tail = e_jcc(T, CC_E);
    e_mov_r_r(T, R9, RAX);               /* hit */

    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, RBP);
    e_mov_r_r(T, RDX, R9);
    e_mov_r_r(T, RBP, R9);
    e_add_r_r(T, RBP, R15);              /* pos = hit + old length */
    nc_call_rt(c, RT_SUBSTR);
    e_mov_r_r(T, RSI, RAX);
    e_mov_r_r(T, RDI, RBX);
    nc_call_rt(c, RT_CONCAT);
    e_mov_r_r(T, RDI, RAX);
    e_mov_r_r(T, RSI, R14);
    nc_call_rt(c, RT_CONCAT);
    e_mov_r_r(T, RBX, RAX);
    size_t again = e_jmp(T); e_patch_rel32(T, again, loop);

    here(c, tail);
    e_mov_r_r(T, RDI, R12);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, RDX, RAX);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, RBP);
    nc_call_rt(c, RT_SUBSTR);
    e_mov_r_r(T, RSI, RAX);
    e_mov_r_r(T, RDI, RBX);
    nc_call_rt(c, RT_CONCAT);

    here(c, bail);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13);
    e_pop(T, R12); e_pop(T, RBP); e_pop(T, RBX);
    e_ret(T);
}

/* rdi=ptr, rsi=sep -> rax = array of strings. Every field is kept, and the
   result always has at least one element. An empty separator cuts the string
   into single characters. */
static void emit_split(NCtx *c) {
    e_push(T, RBX); e_push(T, RBP); e_push(T, R12);
    e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, R12, RDI);              /* s */
    e_mov_r_r(T, R13, RSI);              /* sep */

    e_mov_r_imm64(T, RDI, 4);
    e_mov_r_imm64(T, RSI, AK_STRING);
    nc_call_rt(c, RT_ARR_NEW);
    e_mov_r_r(T, RBX, RAX);              /* the array */

    e_mov_r_r(T, RDI, R13);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, R15, RAX);              /* separator length */
    e_test_r_r(T, R15, R15);
    size_t by_sep = e_jcc(T, CC_NE);

    /* No separator: one element per character. */
    e_xor_r_r(T, R14, R14);
    size_t ch_loop = T->len;
    e_mov_r_r(T, RCX, R12);
    e_add_r_r(T, RCX, R14);
    e_movzx_r_mem8(T, R8, RCX, 0);
    e_test_r_r(T, R8, R8);
    size_t ch_done = e_jcc(T, CC_E);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, R14);
    e_mov_r_r(T, RDX, R14);
    e_add_r_imm(T, RDX, 1);
    nc_call_rt(c, RT_SUBSTR);
    e_mov_r_r(T, RSI, RAX);
    e_mov_r_r(T, RDI, RBX);
    e_mov_r_imm64(T, RDX, VK_STRING);
    nc_call_rt(c, RT_ARR_PUSH);
    e_add_r_imm(T, R14, 1);
    size_t ch_back = e_jmp(T); e_patch_rel32(T, ch_back, ch_loop);
    here(c, ch_done);
    size_t finish = e_jmp(T);

    here(c, by_sep);
    e_xor_r_r(T, RBP, RBP);              /* pos */
    size_t loop = T->len;
    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, R13);
    e_mov_r_r(T, RDX, RBP);
    nc_call_rt(c, RT_FIND);
    e_mov_r_imm64(T, RCX, (uint64_t)-1);
    e_cmp_r_r(T, RAX, RCX);
    size_t last = e_jcc(T, CC_E);
    e_mov_r_r(T, R14, RAX);              /* hit */

    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, RBP);
    e_mov_r_r(T, RDX, R14);
    nc_call_rt(c, RT_SUBSTR);
    e_mov_r_r(T, RSI, RAX);
    e_mov_r_r(T, RDI, RBX);
    e_mov_r_imm64(T, RDX, VK_STRING);
    nc_call_rt(c, RT_ARR_PUSH);
    e_mov_r_r(T, RBP, R14);
    e_add_r_r(T, RBP, R15);              /* pos = hit + separator length */
    size_t again = e_jmp(T); e_patch_rel32(T, again, loop);

    here(c, last);
    e_mov_r_r(T, RDI, R12);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, RDX, RAX);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, RBP);
    nc_call_rt(c, RT_SUBSTR);
    e_mov_r_r(T, RSI, RAX);
    e_mov_r_r(T, RDI, RBX);
    e_mov_r_imm64(T, RDX, VK_STRING);
    nc_call_rt(c, RT_ARR_PUSH);

    here(c, finish);
    e_mov_r_r(T, RAX, RBX);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13);
    e_pop(T, R12); e_pop(T, RBP); e_pop(T, RBX);
    e_ret(T);
}

/* rdi=array, rsi=separator -> rax = ptr. Delegates to RT_ARR_FORMAT (O(N)). */
static void emit_join(NCtx *c) {
    e_xor_r_r(T, RDX, RDX);
    nc_call_rt(c, RT_ARR_FORMAT);
    e_ret(T);
}

/* RT_DIE - report a runtime error the way the interpreter does and stop.
   The interpreter exits 70 on `7 / 0`; a compiled program that returned 0
   and carried on would be a different language.

   The writes go straight to fd 2 rather than through RT_WRITE, which is
   hard-wired to stdout. Nothing here returns, so the register discipline
   only has to hold until the exit syscall. */
static void emit_die(NCtx *c) {
    e_mov_r_r(T, R12, RDI);              /* the message */

    nc_load_cstr(c, RSI, "RuntimeError: ");
    e_mov_r_imm64(T, RDX, 14);
    e_mov_r_imm64(T, RDI, 2);
    e_mov_r_imm64(T, RAX, 1);
    e_syscall(T);

    e_mov_r_r(T, RDI, R12);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, RDX, RAX);
    e_mov_r_r(T, RSI, R12);
    e_mov_r_imm64(T, RDI, 2);
    e_mov_r_imm64(T, RAX, 1);
    e_syscall(T);

    nc_load_cstr(c, RSI, "\n");
    e_mov_r_imm64(T, RDX, 1);
    e_mov_r_imm64(T, RDI, 2);
    e_mov_r_imm64(T, RAX, 1);
    e_syscall(T);

    e_mov_r_imm64(T, RAX, 60);           /* exit_group */
    e_mov_r_imm64(T, RDI, 70);
    e_syscall(T);
    e_ret(T);                            /* unreachable */
}

static void emit_idiv(NCtx *c) {
    e_test_r_r(T, RSI, RSI);
    size_t zero = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RSI, -1);
    size_t neg1 = e_jcc(T, CC_E);
    e_mov_r_r(T, RAX, RDI);
    e_cqo(T);
    e_idiv_r(T, RSI);
    e_ret(T);
    here(c, neg1);
    e_mov_r_r(T, RAX, RDI);
    e_neg_r(T, RAX);
    e_ret(T);
    here(c, zero);
    nc_load_cstr(c, RDI, "division by zero");
    nc_call_rt(c, RT_DIE);
    e_ret(T);
}

static void emit_imod(NCtx *c) {
    e_test_r_r(T, RSI, RSI);
    size_t zero = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RSI, -1);
    size_t neg1 = e_jcc(T, CC_E);
    e_mov_r_r(T, RAX, RDI);
    e_cqo(T);
    e_idiv_r(T, RSI);
    e_mov_r_r(T, RAX, RDX);
    e_ret(T);
    here(c, neg1);
    e_xor_r_r(T, RAX, RAX);
    e_ret(T);
    here(c, zero);
    nc_load_cstr(c, RDI, "modulo by zero");
    nc_call_rt(c, RT_DIE);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_IPOW - integer exponentiation by repeated multiplication
   ---------------------------------------------------------------- */

static void emit_ipow(NCtx *c) {
    e_mov_r_imm64(T, RAX, 1);
    e_cmp_r_imm(T, RSI, 0);
    size_t done = e_jcc(T, CC_LE);
    size_t loop = T->len;
    e_imul_r_r(T, RAX, RDI);
    e_sub_r_imm(T, RSI, 1);
    size_t again = e_jcc(T, CC_NE);
    e_patch_rel32(T, again, loop);
    here(c, done);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_FMOD - fmod(a, b) = a - trunc(a/b)*b
   ---------------------------------------------------------------- */

/* Dividing by zero is a runtime error whatever the operand types, so the
   float path checks for it too rather than quietly producing an infinity. */
static void emit_fzero_check(NCtx *c, const char *what) {
    e_mov_r_r(T, RCX, RSI);
    e_mov_r_imm64(T, RDX, 0x7FFFFFFFFFFFFFFFULL);
    e_and_r_r(T, RCX, RDX);              /* strip the sign, so -0.0 counts */
    e_test_r_r(T, RCX, RCX);
    size_t ok = e_jcc(T, CC_NE);
    e_push(T, RDI);
    nc_load_cstr(c, RDI, what);
    nc_call_rt(c, RT_DIE);
    e_pop(T, RDI);
    here(c, ok);
}

static void emit_fdiv(NCtx *c) {
    emit_fzero_check(c, "division by zero");
    e_movq_x_r(T, XMM0, RDI);
    e_movq_x_r(T, XMM1, RSI);
    e_divsd(T, XMM0, XMM1);
    e_movq_r_x(T, RAX, XMM0);
    e_ret(T);
}

static void emit_fmod(NCtx *c) {
    emit_fzero_check(c, "modulo by zero");
    e_movq_x_r(T, XMM0, RDI);
    e_movq_x_r(T, XMM1, RSI);
    e_movsd_x_x(T, XMM2, XMM0);
    e_divsd(T, XMM2, XMM1);
    e_cvttsd2si(T, RAX, XMM2);
    e_cvtsi2sd(T, XMM2, RAX);
    e_mulsd(T, XMM2, XMM1);
    e_subsd(T, XMM0, XMM2);
    e_movq_r_x(T, RAX, XMM0);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_FPOW
   ----------------------------------------------------------------
   An exponent that happens to be a whole number - which covers nearly every
   `**` a SUB program writes, including the negative ones - is done by
   repeated multiplication, so `2 ** 10` is exactly 1024 and a negative base
   keeps its sign. Anything else falls back to the x87 identity
   2^(y*log2(x)), which is how pow() has classically been computed and needs
   no library. */

static void emit_fpow(NCtx *c) {
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_sub_r_imm(T, RSP, 32);

    e_movq_x_r(T, XMM0, RDI);            /* base */
    e_movq_x_r(T, XMM1, RSI);            /* exponent */

    e_cvttsd2si(T, RAX, XMM1);
    e_cvtsi2sd(T, XMM2, RAX);
    e_ucomisd(T, XMM2, XMM1);
    size_t g1 = e_jcc(T, CC_NE);
    size_t g2 = e_jcc(T, CC_P);

    e_mov_r_r(T, RCX, RAX);
    e_test_r_r(T, RCX, RCX);
    size_t absok = e_jcc(T, CC_NS);
    e_neg_r(T, RCX);
    here(c, absok);
    e_cmp_r_imm(T, RCX, 4096);
    size_t g3 = e_jcc(T, CC_G);

    e_mov_r_imm64(T, RDX, 1);
    e_cvtsi2sd(T, XMM3, RDX);            /* 1.0 */
    e_test_r_r(T, RCX, RCX);
    size_t intdone = e_jcc(T, CC_E);
    size_t iloop = T->len;
    e_mulsd(T, XMM3, XMM0);
    e_sub_r_imm(T, RCX, 1);
    size_t iagain = e_jcc(T, CC_NE);
    e_patch_rel32(T, iagain, iloop);
    here(c, intdone);

    e_test_r_r(T, RAX, RAX);
    size_t nonneg = e_jcc(T, CC_NS);
    e_mov_r_imm64(T, RDX, 1);
    e_cvtsi2sd(T, XMM4, RDX);
    e_divsd(T, XMM4, XMM3);
    e_movsd_x_x(T, XMM3, XMM4);
    here(c, nonneg);
    e_movq_r_x(T, RAX, XMM3);
    e_leave(T);
    e_ret(T);

    here(c, g1); here(c, g2); here(c, g3);
    e_movsd_mem_x(T, RBP, -8,  XMM0);
    e_movsd_mem_x(T, RBP, -16, XMM1);
    e_fld_mem64(T, RBP, -16);            /* y            */
    e_fld_mem64(T, RBP, -8);             /* x            */
    e_f_op(T, 0xD9, 0xF1);               /* fyl2x        -> t = y*log2(x) */
    e_f_op(T, 0xD9, 0xC0);               /* fld st0      */
    e_f_op(T, 0xD9, 0xFC);               /* frndint      -> i */
    e_f_op(T, 0xDC, 0xE9);               /* fsub st1,st0 -> st1 = frac */
    e_f_op(T, 0xD9, 0xC9);               /* fxch st1     */
    e_f_op(T, 0xD9, 0xF0);               /* f2xm1        */
    e_f_op(T, 0xD9, 0xE8);               /* fld1         */
    e_f_op(T, 0xDE, 0xC1);               /* faddp st1,st0 -> 2^frac */
    e_f_op(T, 0xD9, 0xFD);               /* fscale       -> 2^t */
    e_f_op(T, 0xDD, 0xD9);               /* fstp st1     */
    e_fstp_mem64(T, RBP, -8);
    e_mov_r_mem(T, RAX, RBP, -8);
    e_leave(T);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_F2S - the %g formatter
   ----------------------------------------------------------------
   The interpreter prints floats with printf's %g, so every other backend
   does too and this one has to as well: six significant digits, trailing
   zeros removed, and a switch to exponent form outside 1e-4 .. 1e+6.

   The value is scaled into [1, 10) to recover its decimal exponent, the six
   digits are read out with integer division, and the result is laid out
   according to that exponent. Repeated scaling by ten is not exact for
   extreme magnitudes, so the last of the six digits can differ from glibc
   near the edges of the double range; within the range programs actually
   print, the output matches.
   ---------------------------------------------------------------- */

/* Copy `count` (RDI) bytes from digits[index] (RSI) to the cursor in R12.
   Digit array base is in R9. */
static void copy_digits(NCtx *c) {
    size_t top = T->len;
    e_test_r_r(T, RDI, RDI);
    size_t out = e_jcc(T, CC_E);
    e_mov_r_r(T, R8, R9);
    e_add_r_r(T, R8, RSI);
    e_movzx_r_mem8(T, RDX, R8, 0);
    e_mov_mem8_r(T, R12, 0, RDX);
    e_add_r_imm(T, R12, 1);
    e_add_r_imm(T, RSI, 1);
    e_sub_r_imm(T, RDI, 1);
    size_t back = e_jmp(T); e_patch_rel32(T, back, top);
    here(c, out);
}

/* Emit `count` (RDI) '0' characters at the cursor in R12. */
static void pad_zeros(NCtx *c) {
    size_t top = T->len;
    e_test_r_r(T, RDI, RDI);
    size_t out = e_jcc(T, CC_E);
    e_mov_r_imm64(T, RDX, '0');
    e_mov_mem8_r(T, R12, 0, RDX);
    e_add_r_imm(T, R12, 1);
    e_sub_r_imm(T, RDI, 1);
    size_t back = e_jmp(T); e_patch_rel32(T, back, top);
    here(c, out);
}

static void emit_f2s(NCtx *c) {
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_sub_r_imm(T, RSP, 64);
    e_push(T, RBX); e_push(T, R12); e_push(T, R13);
    e_push(T, R14); e_push(T, R15);

    /* sign from bit 63, so -0.0 still prints as "-0" like printf does */
    e_mov_r_r(T, R13, RDI);
    e_sar_r_imm8(T, R13, 63);
    e_and_r_imm(T, R13, 1);

    e_mov_r_r(T, RCX, RDI);
    e_mov_r_imm64(T, RDX, 0x7FFFFFFFFFFFFFFFULL);
    e_and_r_r(T, RCX, RDX);              /* |bits| */

    e_mov_r_imm64(T, RDX, 0x7FF0000000000000ULL);
    e_cmp_r_r(T, RCX, RDX);
    size_t is_nan = e_jcc(T, CC_A);
    size_t is_inf = e_jcc(T, CC_E);

    e_push(T, RCX);
    e_mov_r_imm64(T, RDI, 48);
    nc_call_rt(c, RT_ALLOC);
    e_pop(T, RCX);
    e_mov_r_r(T, RBX, RAX);
    e_mov_r_r(T, R12, RAX);              /* cursor */

    e_test_r_r(T, R13, R13);
    size_t no_sign = e_jcc(T, CC_E);
    put_char(c, R12, '-');
    here(c, no_sign);

    e_test_r_r(T, RCX, RCX);
    size_t nonzero = e_jcc(T, CC_NE);
    put_char(c, R12, '0');
    size_t zero_done = e_jmp(T);
    here(c, nonzero);

    e_movq_x_r(T, XMM0, RCX);            /* |x| */

    /* Estimate the decimal exponent by scaling a copy into [1, 10). */
    e_xor_r_r(T, R14, R14);
    e_mov_r_imm64(T, RAX, 10);
    e_cvtsi2sd(T, XMM2, RAX);            /* 10.0 */
    e_mov_r_imm64(T, RAX, 1);
    e_cvtsi2sd(T, XMM3, RAX);            /* 1.0  */
    e_movsd_x_x(T, XMM1, XMM0);

    size_t up = T->len;
    e_ucomisd(T, XMM1, XMM2);
    size_t up_done = e_jcc(T, CC_B);
    e_divsd(T, XMM1, XMM2);
    e_add_r_imm(T, R14, 1);
    size_t back = e_jmp(T); e_patch_rel32(T, back, up);
    here(c, up_done);

    size_t down = T->len;
    e_ucomisd(T, XMM1, XMM3);
    size_t down_done = e_jcc(T, CC_AE);
    e_mulsd(T, XMM1, XMM2);
    e_sub_r_imm(T, R14, 1);
    back = e_jmp(T); e_patch_rel32(T, back, down);
    here(c, down_done);

    /* The digits themselves come from the original value scaled by a single
       power of ten, not from the repeatedly-divided copy above. 10^k is
       exact through k = 22, so a value sitting exactly on a rounding
       boundary - 999999.5, which printf renders as 1e+06 - lands on the same
       side as printf instead of drifting down with each division. */
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RBP, -24, RAX);       /* exponent-adjustment counter */
    size_t redo = T->len;

    e_mov_r_imm64(T, R10, 5);
    e_sub_r_r(T, R10, R14);              /* k = 5 - e10 */

    /* 10^|k| is only exact through k = 22, and beyond k = 308 it is simply
       infinity, so the scaling is applied in chunks of 10^22 first. Each
       chunk is an exact power of two times an exact power of five, so a
       value in the ordinary range is scaled without any rounding at all. */
    e_movsd_x_x(T, XMM5, XMM0);
    e_mov_r_imm64(T, RAX, 1);
    e_cvtsi2sd(T, XMM7, RAX);
    e_mov_r_imm64(T, RCX, 22);
    size_t bigloop = T->len;
    e_mulsd(T, XMM7, XMM2);
    e_sub_r_imm(T, RCX, 1);
    size_t bigagain = e_jcc(T, CC_NE);
    e_patch_rel32(T, bigagain, bigloop);   /* xmm7 = 1e22 */

    size_t up22 = T->len;
    e_cmp_r_imm(T, R10, 22);
    size_t up22_done = e_jcc(T, CC_LE);
    e_mulsd(T, XMM5, XMM7);
    e_sub_r_imm(T, R10, 22);
    back = e_jmp(T); e_patch_rel32(T, back, up22);
    here(c, up22_done);

    size_t dn22 = T->len;
    e_cmp_r_imm(T, R10, -22);
    size_t dn22_done = e_jcc(T, CC_GE);
    e_divsd(T, XMM5, XMM7);
    e_add_r_imm(T, R10, 22);
    back = e_jmp(T); e_patch_rel32(T, back, dn22);
    here(c, dn22_done);

    e_mov_r_r(T, RCX, R10);
    e_test_r_r(T, RCX, RCX);
    size_t kpos2 = e_jcc(T, CC_NS);
    e_neg_r(T, RCX);
    here(c, kpos2);
    e_mov_r_imm64(T, RAX, 1);
    e_cvtsi2sd(T, XMM4, RAX);
    size_t sloop2 = T->len;
    e_test_r_r(T, RCX, RCX);
    size_t sdone2 = e_jcc(T, CC_E);
    e_mulsd(T, XMM4, XMM2);
    e_sub_r_imm(T, RCX, 1);
    back = e_jmp(T); e_patch_rel32(T, back, sloop2);
    here(c, sdone2);

    /* The final scaling and rounding happen on the x87 stack rather than in
       SSE. Both round to nearest with ties to even, which is what printf
       does - but x87 carries a 64-bit mantissa where a double carries 53,
       and those eleven bits decide the cases that sit on a boundary. In SSE,
       2.305 * 25.010 scaled by 10^4 rounds to exactly 576480.5 and the tie
       breaks to even, printing 57.648; the wider intermediate keeps enough
       of the product to see that it is above the halfway point and print
       57.6481, as printf does. */
    e_movsd_mem_x(T, RBP, -32, XMM5);
    e_movsd_mem_x(T, RBP, -40, XMM4);
    e_fld_mem64(T, RBP, -32);            /* value */
    e_fld_mem64(T, RBP, -40);            /* scale */
    e_test_r_r(T, R10, R10);
    size_t kneg = e_jcc(T, CC_S);
    e_f_op(T, 0xDE, 0xC9);               /* fmulp st1, st0 */
    size_t scaled = e_jmp(T);
    here(c, kneg);
    e_f_op(T, 0xDE, 0xF9);               /* fdivp st1, st0 */
    here(c, scaled);
    e_fistp_mem64(T, RBP, -32);
    e_mov_r_mem(T, R15, RBP, -32);

    /* Rounding can push the result out of [100000, 1000000); nudge the
       exponent and rescale. One step in each direction is always enough -
       the counter is only there so no input can spin here forever. */
    e_mov_r_mem(T, RAX, RBP, -24);
    e_cmp_r_imm(T, RAX, 4);
    size_t give_up = e_jcc(T, CC_GE);
    e_add_r_imm(T, RAX, 1);
    e_mov_mem_r(T, RBP, -24, RAX);

    e_mov_r_imm64(T, RAX, 1000000);
    e_cmp_r_r(T, R15, RAX);
    size_t not_high = e_jcc(T, CC_L);
    e_add_r_imm(T, R14, 1);
    back = e_jmp(T); e_patch_rel32(T, back, redo);
    here(c, not_high);

    e_mov_r_imm64(T, RAX, 100000);
    e_cmp_r_r(T, R15, RAX);
    size_t not_low = e_jcc(T, CC_GE);
    e_sub_r_imm(T, R14, 1);
    back = e_jmp(T); e_patch_rel32(T, back, redo);
    here(c, not_low);

    /* Final clamp. In range this is a no-op; it exists so the digit loop
       below can rely on having exactly six digits to read. */
    here(c, give_up);
    e_mov_r_imm64(T, RAX, 1000000);
    e_cmp_r_r(T, R15, RAX);
    size_t clamp1 = e_jcc(T, CC_L);
    e_mov_r_r(T, RAX, R15);
    e_xor_r_r(T, RDX, RDX);
    e_mov_r_imm64(T, R10, 10);
    e_div_r(T, R10);
    e_mov_r_r(T, R15, RAX);
    e_add_r_imm(T, R14, 1);
    here(c, clamp1);
    e_mov_r_imm64(T, RAX, 100000);
    e_cmp_r_r(T, R15, RAX);
    size_t clamp2 = e_jcc(T, CC_GE);
    e_mov_r_r(T, R15, RAX);
    here(c, clamp2);

    /* write the six digits, most significant first, at [rbp-16 .. rbp-11] */
    e_mov_r_r(T, R9, RBP);
    e_sub_r_imm(T, R9, 16);
    e_mov_r_r(T, R8, R9);
    e_add_r_imm(T, R8, 6);
    e_mov_r_r(T, RAX, R15);
    e_mov_r_imm64(T, RSI, 6);
    size_t dloop = T->len;
    e_xor_r_r(T, RDX, RDX);
    e_mov_r_imm64(T, R10, 10);
    e_div_r(T, R10);
    e_add_r_imm(T, RDX, '0');
    e_sub_r_imm(T, R8, 1);
    e_mov_mem8_r(T, R8, 0, RDX);
    e_sub_r_imm(T, RSI, 1);
    size_t dagain = e_jcc(T, CC_NE);
    e_patch_rel32(T, dagain, dloop);

    /* drop trailing zeros; RCX becomes the significant-digit count */
    e_mov_r_imm64(T, RCX, 6);
    size_t strip = T->len;
    e_cmp_r_imm(T, RCX, 1);
    size_t strip_done = e_jcc(T, CC_LE);
    e_mov_r_r(T, R8, R9);
    e_add_r_r(T, R8, RCX);
    e_sub_r_imm(T, R8, 1);
    e_movzx_r_mem8(T, RDX, R8, 0);
    e_cmp_r_imm(T, RDX, '0');
    size_t strip_done2 = e_jcc(T, CC_NE);
    e_sub_r_imm(T, RCX, 1);
    back = e_jmp(T); e_patch_rel32(T, back, strip);
    here(c, strip_done); here(c, strip_done2);

    /* fixed notation for exponents in [-4, 6), scientific otherwise */
    e_cmp_r_imm(T, R14, -4);
    size_t sci1 = e_jcc(T, CC_L);
    e_cmp_r_imm(T, R14, 6);
    size_t sci2 = e_jcc(T, CC_GE);

    e_cmp_r_imm(T, R14, 0);
    size_t frac_only = e_jcc(T, CC_L);

    /* ---- fixed, exponent >= 0 ---- */
    e_mov_r_r(T, R10, R14);
    e_add_r_imm(T, R10, 1);              /* digits before the point */
    e_cmp_r_r(T, RCX, R10);
    size_t has_frac = e_jcc(T, CC_G);
    /* all significant digits are integral; pad out to the exponent */
    e_push(T, R10); e_push(T, RCX);
    e_xor_r_r(T, RSI, RSI);
    e_mov_r_r(T, RDI, RCX);
    copy_digits(c);
    e_pop(T, RCX); e_pop(T, R10);
    e_mov_r_r(T, RDI, R10);
    e_sub_r_r(T, RDI, RCX);
    pad_zeros(c);
    size_t fixed_done = e_jmp(T);

    here(c, has_frac);
    e_push(T, R10); e_push(T, RCX);
    e_xor_r_r(T, RSI, RSI);
    e_mov_r_r(T, RDI, R10);
    copy_digits(c);
    e_pop(T, RCX); e_pop(T, R10);
    put_char(c, R12, '.');
    e_mov_r_r(T, RSI, R10);
    e_mov_r_r(T, RDI, RCX);
    e_sub_r_r(T, RDI, R10);
    copy_digits(c);
    size_t fixed_done2 = e_jmp(T);

    /* ---- fixed, exponent < 0: 0.000ddd ---- */
    here(c, frac_only);
    put_char(c, R12, '0');
    put_char(c, R12, '.');
    e_push(T, RCX);
    e_xor_r_r(T, RDI, RDI);
    e_sub_r_r(T, RDI, R14);
    e_sub_r_imm(T, RDI, 1);
    pad_zeros(c);
    e_pop(T, RCX);
    e_xor_r_r(T, RSI, RSI);
    e_mov_r_r(T, RDI, RCX);
    copy_digits(c);
    size_t fixed_done3 = e_jmp(T);

    /* ---- scientific ---- */
    here(c, sci1); here(c, sci2);
    e_push(T, RCX);
    e_xor_r_r(T, RSI, RSI);
    e_mov_r_imm64(T, RDI, 1);
    copy_digits(c);
    e_pop(T, RCX);
    e_cmp_r_imm(T, RCX, 1);
    size_t no_point = e_jcc(T, CC_LE);
    put_char(c, R12, '.');
    e_push(T, RCX);
    e_mov_r_imm64(T, RSI, 1);
    e_mov_r_r(T, RDI, RCX);
    e_sub_r_imm(T, RDI, 1);
    copy_digits(c);
    e_pop(T, RCX);
    here(c, no_point);
    put_char(c, R12, 'e');
    e_cmp_r_imm(T, R14, 0);
    size_t exp_pos = e_jcc(T, CC_GE);
    put_char(c, R12, '-');
    e_neg_r(T, R14);
    size_t exp_sign_done = e_jmp(T);
    here(c, exp_pos);
    put_char(c, R12, '+');
    here(c, exp_sign_done);

    /* at least two exponent digits, three when the value needs it */
    e_cmp_r_imm(T, R14, 100);
    size_t exp_two = e_jcc(T, CC_L);
    e_mov_r_r(T, RAX, R14);
    e_xor_r_r(T, RDX, RDX);
    e_mov_r_imm64(T, R10, 100);
    e_div_r(T, R10);
    e_add_r_imm(T, RAX, '0');
    e_mov_mem8_r(T, R12, 0, RAX);
    e_add_r_imm(T, R12, 1);
    e_mov_r_r(T, R14, RDX);
    here(c, exp_two);
    e_mov_r_r(T, RAX, R14);
    e_xor_r_r(T, RDX, RDX);
    e_mov_r_imm64(T, R10, 10);
    e_div_r(T, R10);
    e_add_r_imm(T, RAX, '0');
    e_mov_mem8_r(T, R12, 0, RAX);
    e_add_r_imm(T, R12, 1);
    e_add_r_imm(T, RDX, '0');
    e_mov_mem8_r(T, R12, 0, RDX);
    e_add_r_imm(T, R12, 1);

    here(c, fixed_done); here(c, fixed_done2); here(c, fixed_done3);
    here(c, zero_done);
    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, R12, 0, RDX);
    e_mov_r_r(T, RAX, RBX);
    size_t ret_site = e_jmp(T);

    here(c, is_nan);
    nc_load_cstr(c, RAX, "nan");
    size_t ret2 = e_jmp(T);

    here(c, is_inf);
    nc_load_cstr(c, RAX, "inf");
    nc_load_cstr(c, RCX, "-inf");
    e_test_r_r(T, R13, R13);
    e_cmovcc_r_r(T, CC_NE, RAX, RCX);

    here(c, ret_site); here(c, ret2);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13);
    e_pop(T, R12); e_pop(T, RBX);
    e_leave(T);
    e_ret(T);
}


/* ----------------------------------------------------------------
   Arrays
   ----------------------------------------------------------------
   The header holds count, capacity, element kind and a pointer to the
   elements. Keeping the elements in a separate block means growing an array
   never moves its header, so a variable that holds one still points at it
   after a push - which is what `push(a, x); println(a)` requires.
   ---------------------------------------------------------------- */

/* rdi=val, rsi=VK_* -> rax=NUL-terminated string. Handles null pointers as "null". */
static void emit_val_str(NCtx *c) {
    e_push(T, R12);
    e_mov_r_r(T, R12, RDI);

    e_cmp_r_imm(T, RSI, VK_NULL);
    size_t is_null = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RSI, VK_FLOAT);
    size_t is_flt = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RSI, VK_STRING);
    size_t is_str = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RSI, VK_BOOL);
    size_t is_bool = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RSI, VK_ARRAY);
    size_t is_arr = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RSI, VK_OBJECT);
    size_t is_obj = e_jcc(T, CC_E);

    nc_call_rt(c, RT_I2S);
    size_t done = e_jmp(T);

    here(c, is_flt);
    nc_call_rt(c, RT_F2S);
    size_t done_f = e_jmp(T);

    here(c, is_bool);
    nc_call_rt(c, RT_B2S);
    size_t done_b = e_jmp(T);

    here(c, is_str);
    e_test_r_r(T, R12, R12);
    size_t str_null = e_jcc(T, CC_E);
    e_mov_r_r(T, RAX, R12);
    size_t done_s = e_jmp(T);

    here(c, is_arr);
    e_test_r_r(T, R12, R12);
    size_t arr_null = e_jcc(T, CC_E);
    nc_call_rt(c, RT_ARR_STR);
    size_t done_a = e_jmp(T);

    here(c, is_obj);
    e_test_r_r(T, R12, R12);
    size_t obj_null = e_jcc(T, CC_E);
    nc_call_rt(c, RT_OBJ_STR);
    size_t done_o = e_jmp(T);

    here(c, is_null);
    here(c, str_null);
    here(c, arr_null);
    here(c, obj_null);
    nc_load_cstr(c, RAX, "null");

    here(c, done); here(c, done_f); here(c, done_b);
    here(c, done_s); here(c, done_a); here(c, done_o);
    e_pop(T, R12);
    e_ret(T);
}

static void emit_arr_new(NCtx *c) {
    e_push(T, R12); e_push(T, R13);
    e_mov_r_r(T, R12, RDI);              /* capacity */
    e_mov_r_r(T, R13, RSI);              /* element kind */

    e_mov_r_imm64(T, RDI, ARR_HEADER);
    nc_call_rt(c, RT_ALLOC);
    e_push(T, RAX);                      /* header */

    e_mov_r_r(T, RDI, R12);
    e_test_r_r(T, RDI, RDI);
    size_t have_cap = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, RDI, 4);
    e_mov_r_r(T, R12, RDI);
    here(c, have_cap);
    e_shl_r_imm8(T, RDI, 3);             /* capacity * 8 bytes */
    nc_call_rt(c, RT_ALLOC);
    e_push(T, RAX);                      /* data block */

    e_xor_r_r(T, RAX, RAX);
    e_cmp_r_imm(T, R13, AK_DYNAMIC);
    size_t not_dyn = e_jcc(T, CC_NE);
    e_mov_r_r(T, RDI, R12);
    nc_call_rt(c, RT_ALLOC);
    here(c, not_dyn);

    e_mov_r_r(T, R8, RAX);               /* kinds block or 0 */
    e_pop(T, RCX);                       /* data block */
    e_pop(T, RAX);                       /* header */

    e_xor_r_r(T, RDX, RDX);
    e_mov_mem_r(T, RAX, ARR_COUNT, RDX);
    e_mov_mem_r(T, RAX, ARR_CAP,   R12);
    e_mov_mem_r(T, RAX, ARR_KIND,  R13);
    e_mov_mem_r(T, RAX, ARR_DATA,  RCX);
    e_mov_mem_r(T, RAX, ARR_KINDS, R8);

    e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* Shared bounds check: index in RSI against the count of the array in RDI. */
static void emit_arr_bounds(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    nc_load_cstr(c, RDI, "array is null");
    nc_call_rt(c, RT_DIE);
    here(c, nonnull);

    e_mov_r_mem(T, RCX, RDI, ARR_COUNT);
    e_test_r_r(T, RSI, RSI);
    size_t nonneg = e_jcc(T, CC_NS);
    e_add_r_r(T, RSI, RCX);
    here(c, nonneg);
    e_cmp_r_imm(T, RSI, 0);
    size_t low = e_jcc(T, CC_L);
    e_cmp_r_r(T, RSI, RCX);
    size_t high = e_jcc(T, CC_GE);
    size_t ok = e_jmp(T);
    here(c, low); here(c, high);
    e_push(T, R12);
    e_mov_r_r(T, R12, RCX);              /* count */
    e_mov_r_r(T, RDI, RSI);
    nc_call_rt(c, RT_I2S);
    e_mov_r_r(T, RSI, RAX);
    nc_load_cstr(c, RDI, "array index ");
    nc_call_rt(c, RT_CONCAT);
    e_mov_r_r(T, RDI, RAX);
    nc_load_cstr(c, RSI, " out of bounds [0, ");
    nc_call_rt(c, RT_CONCAT);
    e_push(T, RAX);
    e_mov_r_r(T, RDI, R12);
    nc_call_rt(c, RT_I2S);
    e_mov_r_r(T, RSI, RAX);
    e_pop(T, RDI);
    nc_call_rt(c, RT_CONCAT);
    e_mov_r_r(T, RDI, RAX);
    nc_load_cstr(c, RSI, ")");
    nc_call_rt(c, RT_CONCAT);
    e_mov_r_r(T, RDI, RAX);
    nc_call_rt(c, RT_DIE);
    e_pop(T, R12);
    here(c, ok);
}

static void emit_arr_get(NCtx *c) {
    emit_arr_bounds(c);
    e_mov_r_mem(T, RCX, RDI, ARR_DATA);
    e_mov_r_r(T, RDX, RSI);
    e_shl_r_imm8(T, RDX, 3);
    e_add_r_r(T, RCX, RDX);
    e_mov_r_mem(T, RAX, RCX, 0);
    e_ret(T);
}

/* rdi=arr, rsi=idx, rdx=val, rcx=VK_* */
static void emit_arr_set(NCtx *c) {
    e_push(T, RDX);
    e_push(T, RCX);
    emit_arr_bounds(c);
    e_pop(T, R8);                        /* VK_* */
    e_pop(T, RDX);                       /* val */
    e_mov_r_mem(T, RCX, RDI, ARR_DATA);
    e_mov_r_r(T, RAX, RSI);
    e_shl_r_imm8(T, RAX, 3);
    e_add_r_r(T, RCX, RAX);
    e_mov_mem_r(T, RCX, 0, RDX);
    e_mov_r_mem(T, RAX, RDI, ARR_KIND);
    e_cmp_r_imm(T, RAX, AK_DYNAMIC);
    size_t not_dyn = e_jcc(T, CC_NE);
    e_mov_r_mem(T, RCX, RDI, ARR_KINDS);
    e_test_r_r(T, RCX, RCX);
    size_t no_k = e_jcc(T, CC_E);
    e_add_r_r(T, RCX, RSI);
    e_mov_mem8_r(T, RCX, 0, R8);
    here(c, no_k);
    here(c, not_dyn);
    e_ret(T);
}

/* rdi=arr, rsi=val, rdx=VK_* */
static void emit_arr_push(NCtx *c) {
    /* Leaf fast path: count < cap and non-dynamic array (zero callee-saved spills) */
    e_mov_r_mem(T, RCX, RDI, ARR_COUNT);
    e_mov_r_mem(T, R8,  RDI, ARR_CAP);
    e_cmp_r_r(T, RCX, R8);
    size_t slow1 = e_jcc(T, CC_GE);
    e_mov_r_mem(T, R9, RDI, ARR_KIND);
    e_cmp_r_imm(T, R9, AK_DYNAMIC);
    size_t slow2 = e_jcc(T, CC_E);
    e_mov_r_mem(T, R8, RDI, ARR_DATA);
    e_mov_r_r(T, RAX, RCX);
    e_shl_r_imm8(T, RAX, 3);
    e_add_r_r(T, R8, RAX);
    e_mov_mem_r(T, R8, 0, RSI);
    e_add_r_imm(T, RCX, 1);
    e_mov_mem_r(T, RDI, ARR_COUNT, RCX);
    e_ret(T);

    here(c, slow1);
    here(c, slow2);
    e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, R12, RDI);              /* array */
    e_mov_r_r(T, R13, RSI);              /* value */
    e_mov_r_r(T, R15, RDX);              /* VK_*  */

    e_mov_r_mem(T, RCX, R12, ARR_COUNT);
    e_mov_r_mem(T, RDX, R12, ARR_CAP);
    e_cmp_r_r(T, RCX, RDX);
    size_t fits = e_jcc(T, CC_L);

    e_mov_r_r(T, R14, RDX);
    e_shl_r_imm8(T, R14, 1);
    e_test_r_r(T, R14, R14);
    size_t nonzero = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, R14, 4);
    here(c, nonzero);

    /* Zero-copy in-place bump-heap extension (Linux/Android): if this non-dynamic
       array's backing buffer sits at the top of the bump heap, advance the heap
       pointer directly instead of allocating + memcpying the whole array. */
    if (c->os != X64_OS_WINDOWS) {
        e_mov_r_mem(T, RAX, R12, ARR_KIND);
        e_cmp_r_imm(T, RAX, AK_DYNAMIC);
        size_t need_copy0 = e_jcc(T, CC_E);
        e_test_r_r(T, RDX, RDX);
        size_t need_copy1 = e_jcc(T, CC_LE);
        e_mov_r_r(T, RCX, RDX);
        e_shl_r_imm8(T, RCX, 3);
        e_add_r_imm(T, RCX, 15);
        e_and_r_imm(T, RCX, -16);
        e_mov_r_mem(T, RAX, R12, ARR_DATA);
        e_add_r_r(T, RAX, RCX);
        nc_load_bss(c, R11, 0);
        e_mov_r_mem(T, R8, R11, 0);
        e_cmp_r_r(T, RAX, R8);
        size_t need_copy2 = e_jcc(T, CC_NE);

        /* Extend in place! */
        e_mov_r_r(T, RCX, R14);
        e_shl_r_imm8(T, RCX, 3);
        e_add_r_imm(T, RCX, 15);
        e_and_r_imm(T, RCX, -16);
        e_mov_r_mem(T, RAX, R12, ARR_DATA);
        e_add_r_r(T, RAX, RCX);
        e_mov_mem_r(T, R11, 0, RAX);
        e_mov_mem_r(T, R12, ARR_CAP, R14);
        size_t extended_ok = e_jmp(T);

        here(c, need_copy0);
        here(c, need_copy1);
        here(c, need_copy2);

        e_mov_r_r(T, RDI, R14);
        e_shl_r_imm8(T, RDI, 3);
        nc_call_rt(c, RT_ALLOC);
        e_push(T, RAX);                      /* new data block */
        e_mov_r_r(T, RDI, RAX);
        e_mov_r_mem(T, RSI, R12, ARR_DATA);
        e_mov_r_mem(T, RDX, R12, ARR_COUNT);
        e_shl_r_imm8(T, RDX, 3);
        nc_call_rt(c, RT_MEMCPY);
        e_pop(T, RAX);
        e_mov_mem_r(T, R12, ARR_DATA, RAX);
        e_mov_r_mem(T, RAX, R12, ARR_KIND);
        e_cmp_r_imm(T, RAX, AK_DYNAMIC);
        size_t not_dyn_grow = e_jcc(T, CC_NE);
        e_mov_r_r(T, RDI, R14);
        nc_call_rt(c, RT_ALLOC);
        e_push(T, RAX);
        e_mov_r_mem(T, RSI, R12, ARR_KINDS);
        e_test_r_r(T, RSI, RSI);
        size_t no_old_k = e_jcc(T, CC_E);
        e_mov_r_r(T, RDI, RAX);
        e_mov_r_mem(T, RDX, R12, ARR_COUNT);
        nc_call_rt(c, RT_MEMCPY);
        here(c, no_old_k);
        e_pop(T, RAX);
        e_mov_mem_r(T, R12, ARR_KINDS, RAX);
        here(c, not_dyn_grow);
        e_mov_mem_r(T, R12, ARR_CAP, R14);
        here(c, extended_ok);
    } else {
        e_mov_r_r(T, RDI, R14);
        e_shl_r_imm8(T, RDI, 3);
        nc_call_rt(c, RT_ALLOC);
        e_push(T, RAX);                      /* new data block */
        e_mov_r_r(T, RDI, RAX);
        e_mov_r_mem(T, RSI, R12, ARR_DATA);
        e_mov_r_mem(T, RDX, R12, ARR_COUNT);
        e_shl_r_imm8(T, RDX, 3);
        nc_call_rt(c, RT_MEMCPY);
        e_pop(T, RAX);
        e_mov_mem_r(T, R12, ARR_DATA, RAX);
        e_mov_r_mem(T, RAX, R12, ARR_KIND);
        e_cmp_r_imm(T, RAX, AK_DYNAMIC);
        size_t not_dyn_grow = e_jcc(T, CC_NE);
        e_mov_r_r(T, RDI, R14);
        nc_call_rt(c, RT_ALLOC);
        e_push(T, RAX);
        e_mov_r_mem(T, RSI, R12, ARR_KINDS);
        e_test_r_r(T, RSI, RSI);
        size_t no_old_k = e_jcc(T, CC_E);
        e_mov_r_r(T, RDI, RAX);
        e_mov_r_mem(T, RDX, R12, ARR_COUNT);
        nc_call_rt(c, RT_MEMCPY);
        here(c, no_old_k);
        e_pop(T, RAX);
        e_mov_mem_r(T, R12, ARR_KINDS, RAX);
        here(c, not_dyn_grow);
        e_mov_mem_r(T, R12, ARR_CAP, R14);
    }
    here(c, fits);

    e_mov_r_mem(T, RCX, R12, ARR_DATA);
    e_mov_r_mem(T, RDX, R12, ARR_COUNT);
    e_mov_r_r(T, RAX, RDX);
    e_shl_r_imm8(T, RAX, 3);
    e_add_r_r(T, RCX, RAX);
    e_mov_mem_r(T, RCX, 0, R13);

    e_mov_r_mem(T, RAX, R12, ARR_KIND);
    e_cmp_r_imm(T, RAX, AK_DYNAMIC);
    size_t not_dyn_st = e_jcc(T, CC_NE);
    e_mov_r_mem(T, RCX, R12, ARR_KINDS);
    e_test_r_r(T, RCX, RCX);
    size_t no_k_st = e_jcc(T, CC_E);
    e_add_r_r(T, RCX, RDX);
    e_mov_mem8_r(T, RCX, 0, R15);
    here(c, no_k_st);
    here(c, not_dyn_st);

    e_add_r_imm(T, RDX, 1);
    e_mov_mem_r(T, R12, ARR_COUNT, RDX);

    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

static void emit_arr_pop(NCtx *c) {
    e_mov_r_mem(T, RCX, RDI, ARR_COUNT);
    e_test_r_r(T, RCX, RCX);
    size_t nonempty = e_jcc(T, CC_NE);
    e_push(T, RDI);
    nc_load_cstr(c, RDI, "pop from empty array");
    nc_call_rt(c, RT_DIE);
    e_pop(T, RDI);
    here(c, nonempty);
    e_sub_r_imm(T, RCX, 1);
    e_mov_mem_r(T, RDI, ARR_COUNT, RCX);
    e_mov_r_mem(T, RDX, RDI, ARR_DATA);
    e_shl_r_imm8(T, RCX, 3);
    e_add_r_r(T, RDX, RCX);
    e_mov_r_mem(T, RAX, RDX, 0);
    e_ret(T);
}

static void emit_arr_copy(NCtx *c) {
    e_push(T, R12); e_push(T, R13);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_mem(T, RDI, R12, ARR_COUNT);
    e_mov_r_mem(T, RSI, R12, ARR_KIND);
    nc_call_rt(c, RT_ARR_NEW);
    e_mov_r_r(T, R13, RAX);

    e_mov_r_mem(T, RDX, R12, ARR_COUNT);
    e_mov_mem_r(T, R13, ARR_COUNT, RDX);
    e_test_r_r(T, RDX, RDX);
    size_t empty = e_jcc(T, CC_E);

    e_mov_r_mem(T, RDI, R13, ARR_DATA);
    e_mov_r_mem(T, RSI, R12, ARR_DATA);
    e_shl_r_imm8(T, RDX, 3);
    nc_call_rt(c, RT_MEMCPY);

    e_mov_r_mem(T, RAX, R12, ARR_KIND);
    e_cmp_r_imm(T, RAX, AK_DYNAMIC);
    size_t not_dyn = e_jcc(T, CC_NE);
    e_mov_r_mem(T, RDI, R13, ARR_KINDS);
    e_mov_r_mem(T, RSI, R12, ARR_KINDS);
    e_mov_r_mem(T, RDX, R12, ARR_COUNT);
    e_test_r_r(T, RDI, RDI);
    size_t k_skip = e_jcc(T, CC_E);
    e_test_r_r(T, RSI, RSI);
    size_t k_skip2 = e_jcc(T, CC_E);
    nc_call_rt(c, RT_MEMCPY);
    here(c, k_skip); here(c, k_skip2); here(c, not_dyn);
    here(c, empty);

    e_mov_r_r(T, RAX, R13);
    e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* O(N) two-pass array formatter shared by RT_ARR_STR and RT_JOIN.
   rdi=array, rsi=sep, rdx=brackets (1 for [..], 0 for join) -> rax=str. */
static void emit_arr_format(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    nc_load_cstr(c, RAX, "null");
    e_ret(T);
    here(c, nonnull);

    e_push(T, RBX); e_push(T, R12); e_push(T, R13);
    e_push(T, R14); e_push(T, R15); e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_sub_r_imm(T, RSP, 40);

    e_mov_r_r(T, R12, RDI);              /* array */
    e_mov_r_r(T, R13, RSI);              /* sep */
    e_mov_r_r(T, R14, RDX);              /* brackets */

    e_mov_r_mem(T, RAX, R12, ARR_COUNT);
    e_mov_mem_r(T, RBP, -24, RAX);       /* count */
    e_test_r_r(T, RAX, RAX);
    size_t nonempty = e_jcc(T, CC_NE);
    e_test_r_r(T, R14, R14);
    size_t empty_join = e_jcc(T, CC_E);
    nc_load_cstr(c, RAX, "[]");
    size_t done_empty = e_jmp(T);
    here(c, empty_join);
    nc_load_cstr(c, RAX, "");
    size_t done_empty2 = e_jmp(T);

    here(c, nonempty);
    e_xor_r_r(T, RAX, RAX);
    e_test_r_r(T, R13, R13);
    size_t no_sep = e_jcc(T, CC_E);
    e_mov_r_r(T, RDI, R13);
    nc_call_rt(c, RT_STRLEN);
    here(c, no_sep);
    e_mov_mem_r(T, RBP, -16, RAX);       /* sep_len */

    e_mov_r_mem(T, RDI, RBP, -24);
    e_shl_r_imm8(T, RDI, 4);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R15, RAX);              /* pairs ptr */

    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RBP, -8, RAX);        /* total_len = 0 */

    e_xor_r_r(T, RBX, RBX);
    size_t p0_loop = T->len;
    e_mov_r_mem(T, RCX, RBP, -24);
    e_cmp_r_r(T, RBX, RCX);
    size_t p0_done = e_jcc(T, CC_GE);

    e_mov_r_mem(T, RCX, R12, ARR_DATA);
    e_mov_r_r(T, RDX, RBX);
    e_shl_r_imm8(T, RDX, 3);
    e_add_r_r(T, RCX, RDX);
    e_mov_r_mem(T, RDI, RCX, 0);         /* element val */

    e_mov_r_mem(T, RSI, R12, ARR_KIND);
    e_cmp_r_imm(T, RSI, AK_DYNAMIC);
    size_t p0_static_k = e_jcc(T, CC_NE);
    e_mov_r_mem(T, RCX, R12, ARR_KINDS);
    e_test_r_r(T, RCX, RCX);
    size_t p0_k_zero = e_jcc(T, CC_E);
    e_add_r_r(T, RCX, RBX);
    e_movzx_r_mem8(T, RSI, RCX, 0);
    size_t p0_k_have = e_jmp(T);
    here(c, p0_k_zero);
    e_xor_r_r(T, RSI, RSI);
    here(c, p0_k_have);
    here(c, p0_static_k);

    nc_call_rt(c, RT_VAL_STR);
    e_push(T, RAX);
    e_mov_r_r(T, RDI, RAX);
    nc_call_rt(c, RT_STRLEN);
    e_pop(T, RDI);

    e_mov_r_r(T, RCX, RBX);
    e_shl_r_imm8(T, RCX, 4);
    e_add_r_r(T, RCX, R15);
    e_mov_mem_r(T, RCX, 0, RDI);
    e_mov_mem_r(T, RCX, 8, RAX);

    e_mov_r_mem(T, RDX, RBP, -8);
    e_add_r_r(T, RDX, RAX);
    e_mov_mem_r(T, RBP, -8, RDX);

    e_add_r_imm(T, RBX, 1);
    size_t p0_back = e_jmp(T); e_patch_rel32(T, p0_back, p0_loop);
    here(c, p0_done);

    e_mov_r_mem(T, RAX, RBP, -24);
    e_sub_r_imm(T, RAX, 1);
    e_mov_r_mem(T, RCX, RBP, -16);
    e_imul_r_r(T, RAX, RCX);
    e_mov_r_mem(T, RDI, RBP, -8);
    e_add_r_r(T, RDI, RAX);
    e_add_r_imm(T, RDI, 1);
    e_test_r_r(T, R14, R14);
    size_t no_br = e_jcc(T, CC_E);
    e_add_r_imm(T, RDI, 2);
    here(c, no_br);
    nc_call_rt(c, RT_ALLOC);
    e_mov_mem_r(T, RBP, -32, RAX);       /* out_buf */
    e_mov_r_r(T, R12, RAX);              /* cursor */

    e_test_r_r(T, R14, R14);
    size_t skip_open = e_jcc(T, CC_E);
    put_char(c, R12, '[');
    here(c, skip_open);

    e_xor_r_r(T, RBX, RBX);
    size_t p1_loop = T->len;
    e_mov_r_mem(T, RCX, RBP, -24);
    e_cmp_r_r(T, RBX, RCX);
    size_t p1_done = e_jcc(T, CC_GE);

    e_test_r_r(T, RBX, RBX);
    size_t p1_first = e_jcc(T, CC_E);
    e_mov_r_mem(T, RDX, RBP, -16);
    e_test_r_r(T, RDX, RDX);
    size_t p1_nosep = e_jcc(T, CC_E);
    e_push(T, RDX);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, R13);
    nc_call_rt(c, RT_MEMCPY);
    e_pop(T, RDX);
    e_add_r_r(T, R12, RDX);
    here(c, p1_first); here(c, p1_nosep);

    e_mov_r_r(T, RCX, RBX);
    e_shl_r_imm8(T, RCX, 4);
    e_add_r_r(T, RCX, R15);
    e_mov_r_mem(T, RSI, RCX, 0);
    e_mov_r_mem(T, RDX, RCX, 8);
    e_test_r_r(T, RDX, RDX);
    size_t p1_empty_el = e_jcc(T, CC_E);
    e_push(T, RDX);
    e_mov_r_r(T, RDI, R12);
    nc_call_rt(c, RT_MEMCPY);
    e_pop(T, RDX);
    e_add_r_r(T, R12, RDX);
    here(c, p1_empty_el);

    e_add_r_imm(T, RBX, 1);
    size_t p1_back = e_jmp(T); e_patch_rel32(T, p1_back, p1_loop);
    here(c, p1_done);

    e_test_r_r(T, R14, R14);
    size_t skip_close = e_jcc(T, CC_E);
    put_char(c, R12, ']');
    here(c, skip_close);

    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, R12, 0, RDX);
    e_mov_r_mem(T, RAX, RBP, -32);

    here(c, done_empty); here(c, done_empty2);
    e_leave(T);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_ret(T);
}

static void emit_arr_str(NCtx *c) {
    nc_load_cstr(c, RSI, ", ");
    e_mov_r_imm64(T, RDX, 1);
    nc_call_rt(c, RT_ARR_FORMAT);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_MEMCPY - bulk memory copy.
   Copies rdx bytes from rsi to rdi using 64-bit moves where possible, then
   byte moves for the tail. This beats calling out to libc memcpy because the
   routine is already resident and no PLT indirection is involved.
   ---------------------------------------------------------------- */

static void emit_memcpy(NCtx *c) {
    e_push(T, RDI); e_push(T, RSI); e_push(T, RCX);
    e_mov_r_r(T, RCX, RDX);
    e_rep_movsb(T);
    e_pop(T, RCX); e_pop(T, RSI); e_pop(T, RDI);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_STRTOL - parse a decimal integer from a NUL-terminated string.
   Returns the value in RAX. Stops at the first non-digit (like atoi),
   which is what int("42abc") should do in SUB: 42.
   ---------------------------------------------------------------- */

static void emit_strtol(NCtx *c) {
    e_push(T, RBX); e_push(T, RCX);
    e_xor_r_r(T, RAX, RAX);       /* accumulator */
    e_test_r_r(T, RDI, RDI);
    size_t is_null = e_jcc(T, CC_E);
    e_mov_r_r(T, RBX, RDI);       /* cursor */
    e_xor_r_r(T, R8, R8);         /* negative flag */

    /* Optional leading sign. */
    e_movzx_r_mem8(T, RDX, RBX, 0);
    e_cmp_r_imm(T, RDX, '-');
    size_t has_minus = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RDX, '+');
    size_t has_plus = e_jcc(T, CC_E);
    size_t no_sign = e_jmp(T);
    here(c, has_minus);
    e_mov_r_imm64(T, R8, 1);
    here(c, has_plus);
    e_add_r_imm(T, RBX, 1);
    here(c, no_sign);

    size_t loop = T->len;
    e_movzx_r_mem8(T, RDX, RBX, 0);
    e_cmp_r_imm(T, RDX, '0');
    size_t nd1 = e_jcc(T, CC_L);
    e_cmp_r_imm(T, RDX, '9');
    size_t nd2 = e_jcc(T, CC_G);
    e_sub_r_imm(T, RDX, '0');
    e_mov_r_imm64(T, RCX, 10);
    e_imul_r_r(T, RAX, RCX);
    e_add_r_r(T, RAX, RDX);
    e_add_r_imm(T, RBX, 1);
    size_t again = e_jmp(T); e_patch_rel32(T, again, loop);
    here(c, nd1);
    here(c, nd2);

    e_test_r_r(T, R8, R8);
    size_t pos_done = e_jcc(T, CC_E);
    e_neg_r(T, RAX);
    here(c, pos_done);
    here(c, is_null);

    e_pop(T, RCX); e_pop(T, RBX);
    e_ret(T);
}

/* ----------------------------------------------------------------
   RT_ARR_CONTAINS - linear search for a value in an array.
   rdi=array, rsi=value -> rax=0/1. Uses the same tagged-slot representation
   as the rest of the array runtime, so an int compares as an int and a
   pointer as a pointer.
   ---------------------------------------------------------------- */

static void emit_arr_contains(NCtx *c) {
    e_push(T, R12); e_push(T, R13); e_push(T, R14);
    e_mov_r_r(T, R12, RDI);   /* array */
    e_mov_r_r(T, R13, RSI);   /* value to find */
    e_xor_r_r(T, R14, R14);   /* index */

    e_mov_r_mem(T, RCX, R12, ARR_COUNT);
    e_mov_r_mem(T, R8,  R12, ARR_DATA);

    size_t loop = T->len;
    e_cmp_r_r(T, R14, RCX);
    size_t not_found = e_jcc(T, CC_GE);
    e_mov_r_mem(T, RDX, R8, 0);
    e_cmp_r_r(T, RDX, R13);
    size_t found = e_jcc(T, CC_E);
    e_add_r_imm(T, R8, 8);
    e_add_r_imm(T, R14, 1);
    size_t again = e_jmp(T); e_patch_rel32(T, again, loop);

    here(c, found);
    e_mov_r_imm64(T, RAX, 1);
    size_t out = e_jmp(T);
    here(c, not_found);
    e_xor_r_r(T, RAX, RAX);
    here(c, out);

    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* ----------------------------------------------------------------
   Objects: RT_OBJ_NEW / RT_OBJ_SET / RT_OBJ_GET / RT_OBJ_LEN
   Header: count, capacity, slots pointer. Slot: key ptr, value, kind.
   Same shape the C backend emits, so both backends mean the same thing.
   ---------------------------------------------------------------- */

static void emit_obj_new(NCtx *c) {
    e_push(T, R12); e_push(T, R13);
    e_mov_r_r(T, R12, RDI);              /* capacity hint */

    e_mov_r_imm64(T, RDI, OBJ_HEADER);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R13, RAX);              /* header */

    /* At least 4 slots, so the first set needs no null check. */
    e_mov_r_r(T, RDI, R12);
    e_test_r_r(T, RDI, RDI);
    size_t have_cap = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, RDI, 4);
    e_mov_r_r(T, R12, RDI);
    here(c, have_cap);
    e_imul_r_r_imm(T, RDI, RDI, SLOT_SIZE); /* capacity * 24 bytes */
    nc_call_rt(c, RT_ALLOC);
    e_mov_mem_r(T, R13, OBJ_SLOTS, RAX);

    e_xor_r_r(T, RDX, RDX);
    e_mov_mem_r(T, R13, OBJ_COUNT, RDX);
    e_mov_mem_r(T, R13, OBJ_CAP, R12);
    e_mov_r_r(T, RAX, R13);

    e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* rdi=obj, rsi=key -> rax = slot ptr or 0. Preserves callee-saved regs. */
static void emit_obj_find(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    e_xor_r_r(T, RAX, RAX);
    e_ret(T);
    here(c, nonnull);

    /* Fast leaf pass: check interned key pointer equality without spilling callee-saved regs. */
    e_mov_r_mem(T, RCX, RDI, OBJ_COUNT);
    e_test_r_r(T, RCX, RCX);
    size_t empty = e_jcc(T, CC_LE);
    e_mov_r_mem(T, RAX, RDI, OBJ_SLOTS);
    e_mov_r_r(T, R8, RCX);
    size_t fast_loop = T->len;
    e_mov_r_mem(T, RDX, RAX, SLOT_KEY);
    e_cmp_r_r(T, RDX, RSI);
    size_t fast_hit = e_jcc(T, CC_E);
    e_add_r_imm(T, RAX, SLOT_SIZE);
    e_sub_r_imm(T, R8, 1);
    size_t fast_back = e_jcc(T, CC_NE);
    e_patch_rel32(T, fast_back, fast_loop);

    /* Fallback pass: string-content comparison via RT_STRCMP (for dynamically built keys). */
    e_push(T, R12); e_push(T, R13); e_push(T, R14);
    e_mov_r_mem(T, R14, RDI, OBJ_SLOTS); /* slot cursor */
    e_mov_r_r(T, R12, RCX);              /* remaining count */
    e_mov_r_r(T, R13, RSI);              /* key */

    size_t loop = T->len;
    e_mov_r_mem(T, RDI, R14, SLOT_KEY);
    e_mov_r_r(T, RSI, R13);
    nc_call_rt(c, RT_STRCMP);
    e_test_r_r(T, RAX, RAX);
    size_t match = e_jcc(T, CC_E);
    e_add_r_imm(T, R14, SLOT_SIZE);
    e_sub_r_imm(T, R12, 1);
    size_t back = e_jcc(T, CC_NE);
    e_patch_rel32(T, back, loop);

    e_xor_r_r(T, RAX, RAX);
    size_t done = e_jmp(T);

    here(c, match);
    e_mov_r_r(T, RAX, R14);
    here(c, done);
    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);

    here(c, empty);
    e_xor_r_r(T, RAX, RAX);
    here(c, fast_hit);
    e_ret(T);
}

/* rdi=obj, rsi=key, rdx=val, rcx=kind. Uses RT_OBJ_FIND & RT_MEMCPY cleanly. */
static void emit_obj_set(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    nc_load_cstr(c, RDI, "cannot set property of null");
    nc_call_rt(c, RT_DIE);
    here(c, nonnull);

    /* Leaf fast path: update existing slot by interned key pointer equality without spills. */
    e_mov_r_mem(T, R8, RDI, OBJ_COUNT);
    e_test_r_r(T, R8, R8);
    size_t fast_miss1 = e_jcc(T, CC_LE);
    e_mov_r_mem(T, RAX, RDI, OBJ_SLOTS);
    size_t fast_loop = T->len;
    e_mov_r_mem(T, R9, RAX, SLOT_KEY);
    e_cmp_r_r(T, R9, RSI);
    size_t fast_hit = e_jcc(T, CC_E);
    e_add_r_imm(T, RAX, SLOT_SIZE);
    e_sub_r_imm(T, R8, 1);
    size_t fast_back = e_jcc(T, CC_NE);
    e_patch_rel32(T, fast_back, fast_loop);
    size_t fast_miss2 = e_jmp(T);

    here(c, fast_hit);
    e_mov_mem_r(T, RAX, SLOT_VAL, RDX);
    e_mov_mem_r(T, RAX, SLOT_KIND, RCX);
    e_ret(T);

    here(c, fast_miss1);
    here(c, fast_miss2);
    e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, R12, RDI);              /* obj  */
    e_mov_r_r(T, R13, RSI);              /* key  */
    e_mov_r_r(T, R14, RDX);              /* val  */
    e_mov_r_r(T, R15, RCX);              /* kind */

    nc_call_rt(c, RT_OBJ_FIND);
    e_test_r_r(T, RAX, RAX);
    size_t no_match = e_jcc(T, CC_E);
    e_mov_mem_r(T, RAX, SLOT_VAL, R14);
    e_mov_mem_r(T, RAX, SLOT_KIND, R15);
    size_t done = e_jmp(T);

    here(c, no_match);
    e_mov_r_mem(T, RAX, R12, OBJ_COUNT);
    e_mov_r_mem(T, RDX, R12, OBJ_CAP);
    e_cmp_r_r(T, RAX, RDX);
    size_t fits = e_jcc(T, CC_L);

    e_mov_r_mem(T, RDI, R12, OBJ_CAP);
    e_test_r_r(T, RDI, RDI);
    size_t cap_nz = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, RDI, 4);
    size_t cap_have = e_jmp(T);
    here(c, cap_nz);
    e_shl_r_imm8(T, RDI, 1);
    here(c, cap_have);
    e_mov_mem_r(T, R12, OBJ_CAP, RDI);
    e_imul_r_r_imm(T, RDI, RDI, SLOT_SIZE);
    nc_call_rt(c, RT_ALLOC);
    e_push(T, RAX);                      /* new slots block */

    e_mov_r_r(T, RDI, RAX);
    e_mov_r_mem(T, RSI, R12, OBJ_SLOTS);
    e_mov_r_mem(T, RDX, R12, OBJ_COUNT);
    e_imul_r_r_imm(T, RDX, RDX, SLOT_SIZE);
    nc_call_rt(c, RT_MEMCPY);
    e_pop(T, RAX);
    e_mov_mem_r(T, R12, OBJ_SLOTS, RAX);

    here(c, fits);
    e_mov_r_mem(T, RAX, R12, OBJ_SLOTS);
    e_mov_r_mem(T, RCX, R12, OBJ_COUNT);
    e_imul_r_r_imm(T, RDX, RCX, SLOT_SIZE);
    e_add_r_r(T, RAX, RDX);
    e_mov_mem_r(T, RAX, SLOT_KEY, R13);
    e_mov_mem_r(T, RAX, SLOT_VAL, R14);
    e_mov_mem_r(T, RAX, SLOT_KIND, R15);
    e_add_r_imm(T, RCX, 1);
    e_mov_mem_r(T, R12, OBJ_COUNT, RCX);

    here(c, done);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

static void emit_obj_lookup_or_die(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    nc_load_cstr(c, RDI, "cannot access property of null");
    nc_call_rt(c, RT_DIE);
    here(c, nonnull);
    nc_call_rt(c, RT_OBJ_FIND);
    e_test_r_r(T, RAX, RAX);
    size_t found = e_jcc(T, CC_NE);
    nc_load_cstr(c, RDI, "object property read before assignment");
    nc_call_rt(c, RT_DIE);
    here(c, found);
}

/* Fused leaf in-place integer add: rdi=obj, rsi=key, rdx=delta -> rax=new val.
   Halves lookup and call overhead for obj.k = obj.k + delta / obj.k += delta. */
static void emit_obj_add_int(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t slow0 = e_jcc(T, CC_E);
    e_mov_r_mem(T, R8, RDI, OBJ_COUNT);
    e_test_r_r(T, R8, R8);
    size_t slow1 = e_jcc(T, CC_LE);
    e_mov_r_mem(T, RAX, RDI, OBJ_SLOTS);
    size_t fast_loop = T->len;
    e_mov_r_mem(T, R9, RAX, SLOT_KEY);
    e_cmp_r_r(T, R9, RSI);
    size_t fast_hit = e_jcc(T, CC_E);
    e_add_r_imm(T, RAX, SLOT_SIZE);
    e_sub_r_imm(T, R8, 1);
    size_t fast_back = e_jcc(T, CC_NE);
    e_patch_rel32(T, fast_back, fast_loop);
    size_t slow2 = e_jmp(T);

    here(c, fast_hit);
    e_mov_r_mem(T, R9, RAX, SLOT_KIND);
    e_cmp_r_imm(T, R9, VK_INT);
    size_t slow3 = e_jcc(T, CC_NE);
    e_add_mem_r(T, RAX, SLOT_VAL, RDX);
    e_mov_r_mem(T, RAX, RAX, SLOT_VAL);
    e_ret(T);

    here(c, slow0);
    here(c, slow1);
    here(c, slow2);
    here(c, slow3);
    e_push(T, R12); e_push(T, R13); e_push(T, R14);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_r(T, R13, RSI);
    e_mov_r_r(T, R14, RDX);
    nc_call_rt(c, RT_OBJ_GET);
    e_add_r_r(T, R14, RAX);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, R13);
    e_mov_r_r(T, RDX, R14);
    e_mov_r_imm64(T, RCX, VK_INT);
    nc_call_rt(c, RT_OBJ_SET);
    e_mov_r_r(T, RAX, R14);
    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

static void emit_obj_get(NCtx *c) {
    /* Leaf fast path: interned key pointer equality scan */
    e_test_r_r(T, RDI, RDI);
    size_t slow0 = e_jcc(T, CC_E);
    e_mov_r_mem(T, RCX, RDI, OBJ_COUNT);
    e_test_r_r(T, RCX, RCX);
    size_t slow1 = e_jcc(T, CC_LE);
    e_mov_r_mem(T, RAX, RDI, OBJ_SLOTS);
    size_t fast_loop = T->len;
    e_mov_r_mem(T, RDX, RAX, SLOT_KEY);
    e_cmp_r_r(T, RDX, RSI);
    size_t fast_hit = e_jcc(T, CC_E);
    e_add_r_imm(T, RAX, SLOT_SIZE);
    e_sub_r_imm(T, RCX, 1);
    size_t fast_back = e_jcc(T, CC_NE);
    e_patch_rel32(T, fast_back, fast_loop);

    here(c, slow0);
    here(c, slow1);
    emit_obj_lookup_or_die(c);
    here(c, fast_hit);
    e_mov_r_mem(T, RAX, RAX, SLOT_VAL);
    e_ret(T);
}

static void emit_obj_get_kind(NCtx *c) {
    emit_obj_lookup_or_die(c);
    e_mov_r_mem(T, RAX, RAX, SLOT_KIND);
    e_ret(T);
}

static void emit_obj_gets(NCtx *c) {
    emit_obj_lookup_or_die(c);
    e_mov_r_mem(T, RDI, RAX, SLOT_VAL);
    e_mov_r_mem(T, RSI, RAX, SLOT_KIND);
    nc_call_rt(c, RT_VAL_STR);
    e_ret(T);
}

static void emit_obj_has(NCtx *c) {
    nc_call_rt(c, RT_OBJ_FIND);
    e_test_r_r(T, RAX, RAX);
    e_setcc(T, CC_NE, RAX);
    e_movzx_r_r8(T, RAX, RAX);
    e_ret(T);
}

static void emit_obj_keys(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    nc_load_cstr(c, RDI, "keys needs an object");
    nc_call_rt(c, RT_DIE);
    here(c, nonnull);

    e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, R12, RDI);              /* obj */
    e_mov_r_mem(T, R14, R12, OBJ_COUNT);
    e_mov_r_r(T, RDI, R14);
    e_mov_r_imm64(T, RSI, AK_STRING);
    nc_call_rt(c, RT_ARR_NEW);
    e_mov_r_r(T, R13, RAX);              /* keys array */

    e_xor_r_r(T, R15, R15);
    size_t loop = T->len;
    e_cmp_r_r(T, R15, R14);
    size_t done = e_jcc(T, CC_GE);
    e_mov_r_mem(T, RAX, R12, OBJ_SLOTS);
    e_mov_r_imm64(T, RDX, SLOT_SIZE);
    e_imul_r_r(T, RDX, R15);
    e_add_r_r(T, RAX, RDX);
    e_mov_r_mem(T, RSI, RAX, SLOT_KEY);
    e_mov_r_r(T, RDI, R13);
    e_mov_r_imm64(T, RDX, VK_STRING);
    nc_call_rt(c, RT_ARR_PUSH);
    e_add_r_imm(T, R15, 1);
    size_t back = e_jmp(T); e_patch_rel32(T, back, loop);
    here(c, done);

    e_mov_r_r(T, RAX, R13);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

static void emit_obj_len(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    e_xor_r_r(T, RAX, RAX);
    e_ret(T);
    here(c, nonnull);
    e_mov_r_mem(T, RAX, RDI, OBJ_COUNT);
    e_ret(T);
}

static void emit_obj_str(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    nc_load_cstr(c, RAX, "null");
    e_ret(T);
    here(c, nonnull);

    e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15); e_push(T, RBX);
    e_mov_r_r(T, R12, RDI);              /* obj */

    nc_load_cstr(c, RDI, "{");
    nc_load_cstr(c, RSI, "");
    nc_call_rt(c, RT_CONCAT);
    e_mov_r_r(T, R13, RAX);
    e_mov_r_mem(T, R15, R12, OBJ_COUNT);
    e_xor_r_r(T, R14, R14);
    size_t loop = T->len;
    e_cmp_r_r(T, R14, R15);
    size_t done = e_jcc(T, CC_GE);

    e_mov_r_mem(T, RAX, R12, OBJ_SLOTS);
    e_mov_r_imm64(T, RDI, SLOT_SIZE);
    e_imul_r_r(T, RDI, R14);
    e_add_r_r(T, RAX, RDI);
    e_mov_r_r(T, RBX, RAX);
    e_mov_r_mem(T, RSI, RBX, SLOT_KEY);
    e_mov_r_r(T, RDI, R13);
    nc_call_rt(c, RT_CONCAT);
    e_mov_r_r(T, R13, RAX);

    e_mov_r_r(T, RDI, R13);
    nc_load_cstr(c, RSI, ": ");
    nc_call_rt(c, RT_CONCAT);
    e_mov_r_r(T, R13, RAX);

    e_mov_r_mem(T, RDI, RBX, SLOT_VAL);
    e_mov_r_mem(T, RSI, RBX, SLOT_KIND);
    nc_call_rt(c, RT_VAL_STR);

    e_mov_r_r(T, RSI, RAX);
    e_mov_r_r(T, RDI, R13);
    nc_call_rt(c, RT_CONCAT);
    e_mov_r_r(T, R13, RAX);

    e_add_r_imm(T, R14, 1);
    e_cmp_r_r(T, R14, R15);
    size_t last = e_jcc(T, CC_GE);
    e_mov_r_r(T, RDI, R13);
    nc_load_cstr(c, RSI, ", ");
    nc_call_rt(c, RT_CONCAT);
    e_mov_r_r(T, R13, RAX);
    here(c, last);
    size_t loop_back = e_jmp(T); e_patch_rel32(T, loop_back, loop);

    here(c, done);
    e_mov_r_r(T, RDI, R13);
    nc_load_cstr(c, RSI, "}");
    nc_call_rt(c, RT_CONCAT);
    e_pop(T, RBX); e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* ----------------------------------------------------------------
   Character / Process / Environment / File & Byte I/O syscalls
   ---------------------------------------------------------------- */

static void emit_ord(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t empty = e_jcc(T, CC_E);
    e_movzx_r_mem8(T, RAX, RDI, 0);
    e_test_r_r(T, RAX, RAX);
    size_t ok = e_jcc(T, CC_NE);
    here(c, empty);
    nc_load_cstr(c, RDI, "ord expects a non-empty string");
    nc_call_rt(c, RT_DIE);
    here(c, ok);
    e_ret(T);
}

static void emit_chr(NCtx *c) {
    e_cmp_r_imm(T, RDI, 255);
    size_t bad = e_jcc(T, CC_A);
    e_push(T, R12);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_imm64(T, RDI, 2);
    nc_call_rt(c, RT_ALLOC);
    e_mov_mem8_r(T, RAX, 0, R12);
    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, RAX, 1, RDX);
    e_pop(T, R12);
    e_ret(T);
    here(c, bad);
    nc_load_cstr(c, RDI, "chr code out of byte range [0, 255]");
    nc_call_rt(c, RT_DIE);
    e_ret(T);
}

/* Arguments from the Linux startup stack saved at X64_G_ARGC / X64_G_ARGV. */
static void emit_args_safe(NCtx *c) {
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14);
    nc_load_bss(c, R11, 8);
    e_mov_r_mem(T, R12, R11, 0);
    nc_load_bss(c, R11, 16);
    e_mov_r_mem(T, R13, R11, 0);

    e_mov_r_r(T, RDI, R12);
    e_cmp_r_imm(T, RDI, 1);
    size_t has_args = e_jcc(T, CC_G);
    e_xor_r_r(T, RDI, RDI);
    size_t cap_done = e_jmp(T);
    here(c, has_args);
    e_sub_r_imm(T, RDI, 1);
    here(c, cap_done);
    e_mov_r_imm64(T, RSI, AK_STRING);
    nc_call_rt(c, RT_ARR_NEW);
    e_mov_r_r(T, R14, RAX);

    e_mov_r_imm64(T, RBX, 1);
    size_t loop = T->len;
    e_cmp_r_r(T, RBX, R12);
    size_t done = e_jcc(T, CC_GE);
    e_mov_r_r(T, RCX, RBX);
    e_shl_r_imm8(T, RCX, 3);
    e_add_r_r(T, RCX, R13);
    e_mov_r_mem(T, RSI, RCX, 0);
    e_mov_r_r(T, RDI, R14);
    e_mov_r_imm64(T, RDX, VK_STRING);
    nc_call_rt(c, RT_ARR_PUSH);
    e_add_r_imm(T, RBX, 1);
    size_t back = e_jmp(T); e_patch_rel32(T, back, loop);
    here(c, done);

    e_mov_r_r(T, RAX, R14);
    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_ret(T);
}

static void emit_env(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    nc_load_cstr(c, RAX, "");
    e_ret(T);
    here(c, nonnull);

    e_push(T, R12); e_push(T, R13); e_push(T, R14);
    e_mov_r_r(T, R12, RDI);              /* name */
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, R13, RAX);              /* name_len */
    nc_load_bss(c, R11, 24);
    e_mov_r_mem(T, R14, R11, 0);         /* envp */

    size_t outer = T->len;
    e_test_r_r(T, R14, R14);
    size_t miss1 = e_jcc(T, CC_E);
    e_mov_r_mem(T, RSI, R14, 0);
    e_test_r_r(T, RSI, RSI);
    size_t miss2 = e_jcc(T, CC_E);

    /* compare first name_len bytes of RSI with R12 */
    e_xor_r_r(T, RCX, RCX);
    size_t inner = T->len;
    e_cmp_r_r(T, RCX, R13);
    size_t prefix_eq = e_jcc(T, CC_GE);
    e_mov_r_r(T, R8, RSI); e_add_r_r(T, R8, RCX);
    e_movzx_r_mem8(T, RAX, R8, 0);
    e_mov_r_r(T, R9, R12); e_add_r_r(T, R9, RCX);
    e_movzx_r_mem8(T, RDX, R9, 0);
    e_cmp_r_r(T, RAX, RDX);
    size_t mismatch = e_jcc(T, CC_NE);
    e_add_r_imm(T, RCX, 1);
    size_t inner_back = e_jmp(T); e_patch_rel32(T, inner_back, inner);

    here(c, prefix_eq);
    e_mov_r_r(T, R8, RSI); e_add_r_r(T, R8, R13);
    e_movzx_r_mem8(T, RAX, R8, 0);
    e_cmp_r_imm(T, RAX, '=');
    size_t not_eq = e_jcc(T, CC_NE);
    e_add_r_imm(T, R8, 1);
    e_mov_r_r(T, RAX, R8);
    size_t done = e_jmp(T);

    here(c, mismatch); here(c, not_eq);
    e_add_r_imm(T, R14, 8);
    size_t outer_back = e_jmp(T); e_patch_rel32(T, outer_back, outer);

    here(c, miss1); here(c, miss2);
    nc_load_cstr(c, RAX, "");
    here(c, done);
    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* rdi=path -> rax=buf (NUL-terminated), rdx=byte_len. Calls RT_DIE on I/O error. */
static void emit_read_file(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    nc_load_cstr(c, RDI, "read_file: null path");
    nc_call_rt(c, RT_DIE);
    here(c, nonnull);

    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, RSI, RDI);              /* filename */
    e_mov_r_imm64(T, RDI, (uint64_t)-100); /* AT_FDCWD */
    e_xor_r_r(T, RDX, RDX);              /* O_RDONLY */
    e_xor_r_r(T, R10, R10);
    e_mov_r_imm64(T, RAX, 257);          /* sys_openat */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t open_ok = e_jcc(T, CC_NS);
    e_xor_r_r(T, RAX, RAX);
    e_xor_r_r(T, RDX, RDX);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_ret(T);
    here(c, open_ok);
    e_mov_r_r(T, R12, RAX);              /* fd */

    e_mov_r_imm64(T, R13, 4096);         /* cap */
    e_mov_r_r(T, RDI, R13);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R14, RAX);              /* buf */
    e_xor_r_r(T, R15, R15);              /* len */

    size_t rloop = T->len;
    e_mov_r_r(T, RAX, R15);
    e_add_r_imm(T, RAX, 1);
    e_cmp_r_r(T, RAX, R13);
    size_t fits = e_jcc(T, CC_B);
    e_mov_r_r(T, RBX, R13);
    e_shl_r_imm8(T, RBX, 1);             /* new_cap */
    e_mov_r_r(T, RDI, RBX);
    nc_call_rt(c, RT_ALLOC);
    e_push(T, RAX);
    e_mov_r_r(T, RDI, RAX);
    e_mov_r_r(T, RSI, R14);
    e_mov_r_r(T, RDX, R15);
    nc_call_rt(c, RT_MEMCPY);
    e_pop(T, R14);
    e_mov_r_r(T, R13, RBX);

    here(c, fits);
    e_mov_r_r(T, RDX, R13);
    e_sub_r_r(T, RDX, R15);
    e_sub_r_imm(T, RDX, 1);              /* avail */
    e_mov_r_r(T, RSI, R14);
    e_add_r_r(T, RSI, R15);
    e_mov_r_r(T, RDI, R12);
    e_xor_r_r(T, RAX, RAX);              /* sys_read = 0 */
    e_syscall(T);
    e_cmp_r_imm(T, RAX, -4);             /* -EINTR */
    size_t eintr = e_jcc(T, CC_E);
    e_test_r_r(T, RAX, RAX);
    size_t read_err = e_jcc(T, CC_S);
    size_t eof = e_jcc(T, CC_E);
    e_add_r_r(T, R15, RAX);
    size_t rback = e_jmp(T); e_patch_rel32(T, rback, rloop);
    here(c, eintr);
    size_t rback2 = e_jmp(T); e_patch_rel32(T, rback2, rloop);

    here(c, read_err);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_imm64(T, RAX, 3);
    e_syscall(T);
    nc_load_cstr(c, RDI, "read_file: read error");
    nc_call_rt(c, RT_DIE);

    here(c, eof);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_imm64(T, RAX, 3);            /* sys_close */
    e_syscall(T);
    e_mov_r_r(T, RCX, R14);
    e_add_r_r(T, RCX, R15);
    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, RCX, 0, RDX);
    e_mov_r_r(T, RAX, R14);
    e_mov_r_r(T, RDX, R15);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_ret(T);
}

static void emit_read_bytes(NCtx *c) {
    e_push(T, R12); e_push(T, R13); e_push(T, R14);
    nc_call_rt(c, RT_READ_FILE);         /* rax=buf, rdx=len */
    e_test_r_r(T, RAX, RAX);
    size_t rf_ok = e_jcc(T, CC_NE);
    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
    here(c, rf_ok);
    e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, R13, RDX);
    e_mov_r_r(T, RDI, R13);
    e_mov_r_imm64(T, RSI, AK_INT);
    nc_call_rt(c, RT_ARR_NEW);
    e_mov_r_r(T, R14, RAX);
    e_mov_mem_r(T, R14, ARR_COUNT, R13);
    e_mov_r_mem(T, RCX, R14, ARR_DATA);
    e_xor_r_r(T, RDX, RDX);
    size_t loop = T->len;
    e_cmp_r_r(T, RDX, R13);
    size_t done = e_jcc(T, CC_GE);
    e_mov_r_r(T, R8, R12); e_add_r_r(T, R8, RDX);
    e_movzx_r_mem8(T, RAX, R8, 0);
    e_mov_r_r(T, R9, RDX); e_shl_r_imm8(T, R9, 3);
    e_add_r_r(T, R9, RCX);
    e_mov_mem_r(T, R9, 0, RAX);
    e_add_r_imm(T, RDX, 1);
    size_t back = e_jmp(T); e_patch_rel32(T, back, loop);
    here(c, done);
    e_mov_r_r(T, RAX, R14);
    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* Write all bytes from (R13=buf, R14=len) to fd R12, closing fd and returning len. */
static void emit_write_fd_all_and_close(NCtx *c) {
    e_xor_r_r(T, R15, R15);              /* written so far */
    size_t wloop = T->len;
    e_cmp_r_r(T, R15, R14);
    size_t wdone = e_jcc(T, CC_GE);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, R13); e_add_r_r(T, RSI, R15);
    e_mov_r_r(T, RDX, R14); e_sub_r_r(T, RDX, R15);
    e_mov_r_imm64(T, RAX, 1);            /* sys_write */
    e_syscall(T);
    e_cmp_r_imm(T, RAX, -4);             /* -EINTR */
    size_t eintr = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, 0);
    size_t werr = e_jcc(T, CC_LE);
    e_add_r_r(T, R15, RAX);
    size_t wback = e_jmp(T); e_patch_rel32(T, wback, wloop);
    here(c, eintr);
    size_t wback2 = e_jmp(T); e_patch_rel32(T, wback2, wloop);

    here(c, werr);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_imm64(T, RAX, 3);
    e_syscall(T);
    nc_load_cstr(c, RDI, "write error");
    nc_call_rt(c, RT_DIE);

    here(c, wdone);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_imm64(T, RAX, 3);
    e_syscall(T);
    e_mov_r_r(T, RAX, R14);
}

/* rdi=path, rsi=str, rdx=append_flag -> rax=bytes */
static void emit_write_file(NCtx *c) {
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, RBX, RDI);              /* path */
    e_mov_r_r(T, R13, RSI);              /* str  */
    e_mov_r_r(T, R15, RDX);              /* append_flag */

    e_test_r_r(T, R13, R13);
    size_t str_ok = e_jcc(T, CC_NE);
    nc_load_cstr(c, R13, "");
    here(c, str_ok);

    e_mov_r_r(T, RDI, R13);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, R14, RAX);              /* len */

    e_mov_r_imm64(T, RDI, (uint64_t)-100);
    e_mov_r_r(T, RSI, RBX);
    e_mov_r_imm64(T, RDX, 577);          /* O_WRONLY|O_CREAT|O_TRUNC */
    e_test_r_r(T, R15, R15);
    size_t no_app = e_jcc(T, CC_E);
    e_mov_r_imm64(T, RDX, 1089);         /* O_WRONLY|O_CREAT|O_APPEND */
    here(c, no_app);
    e_mov_r_imm64(T, R10, 438);          /* 0666 */
    e_mov_r_imm64(T, RAX, 257);          /* sys_openat */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t open_ok = e_jcc(T, CC_NS);
    nc_load_cstr(c, RDI, "write_file: cannot open file");
    nc_call_rt(c, RT_DIE);
    here(c, open_ok);
    e_mov_r_r(T, R12, RAX);

    emit_write_fd_all_and_close(c);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_ret(T);
}

/* rdi=path, rsi=int[] -> rax=bytes */
static void emit_write_bytes(NCtx *c) {
    e_test_r_r(T, RSI, RSI);
    size_t arr_ok = e_jcc(T, CC_NE);
    nc_load_cstr(c, RDI, "write_bytes needs a byte array");
    nc_call_rt(c, RT_DIE);
    here(c, arr_ok);

    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, RBX, RDI);              /* path */
    e_mov_r_r(T, R12, RSI);              /* arr */
    e_mov_r_mem(T, R14, R12, ARR_COUNT); /* len */

    e_mov_r_r(T, RDI, R14);
    e_test_r_r(T, RDI, RDI);
    size_t nz = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, RDI, 1);
    here(c, nz);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R13, RAX);              /* raw byte buffer */

    e_mov_r_mem(T, RCX, R12, ARR_DATA);
    e_xor_r_r(T, RDX, RDX);
    size_t ploop = T->len;
    e_cmp_r_r(T, RDX, R14);
    size_t pdone = e_jcc(T, CC_GE);
    e_mov_r_r(T, R8, RDX); e_shl_r_imm8(T, R8, 3);
    e_add_r_r(T, R8, RCX);
    e_mov_r_mem(T, RAX, R8, 0);
    e_cmp_r_imm(T, RAX, 255);
    size_t bbad = e_jcc(T, CC_A);
    e_mov_r_r(T, R9, R13); e_add_r_r(T, R9, RDX);
    e_mov_mem8_r(T, R9, 0, RAX);
    e_add_r_imm(T, RDX, 1);
    size_t pback = e_jmp(T); e_patch_rel32(T, pback, ploop);

    here(c, bbad);
    nc_load_cstr(c, RDI, "write_bytes: byte value out of range [0, 255]");
    nc_call_rt(c, RT_DIE);

    here(c, pdone);
    e_mov_r_imm64(T, RDI, (uint64_t)-100);
    e_mov_r_r(T, RSI, RBX);
    e_mov_r_imm64(T, RDX, 577);          /* O_WRONLY|O_CREAT|O_TRUNC */
    e_mov_r_imm64(T, R10, 438);
    e_mov_r_imm64(T, RAX, 257);
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t open_ok = e_jcc(T, CC_NS);
    nc_load_cstr(c, RDI, "write_bytes: cannot open file");
    nc_call_rt(c, RT_DIE);
    here(c, open_ok);
    e_mov_r_r(T, R12, RAX);

    emit_write_fd_all_and_close(c);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_ret(T);
}

/* rdi=path, rsi=want_dir (0 for file_exists, 1 for is_dir) -> rax=0/1 */
static void emit_file_exists(NCtx *c) {
    e_push(T, R12);
    e_mov_r_r(T, R12, RSI);              /* want_dir */
    e_sub_r_imm(T, RSP, 160);            /* struct stat (144 bytes) */
    e_mov_r_r(T, RSI, RDI);              /* path */
    e_mov_r_imm64(T, RDI, (uint64_t)-100);
    e_mov_r_r(T, RDX, RSP);
    e_xor_r_r(T, R10, R10);
    e_mov_r_imm64(T, RAX, 262);          /* sys_newfstatat */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t fail = e_jcc(T, CC_NE);
    e_test_r_r(T, R12, R12);
    size_t need_dir = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, RAX, 1);
    size_t done = e_jmp(T);

    here(c, need_dir);
    e_mov_r32_mem(T, RAX, RSP, 24);      /* st_mode */
    e_and_r_imm(T, RAX, 0xf000);
    e_cmp_r_imm(T, RAX, 0x4000);
    e_setcc(T, CC_E, RAX);
    e_movzx_r_r8(T, RAX, RAX);
    size_t done2 = e_jmp(T);

    here(c, fail);
    e_xor_r_r(T, RAX, RAX);
    here(c, done); here(c, done2);
    e_add_r_imm(T, RSP, 160);
    e_pop(T, R12);
    e_ret(T);
}

static void emit_mkdir(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t empty_p = e_jcc(T, CC_E);
    e_push(T, R12); e_push(T, R13); e_push(T, R14);
    e_mov_r_r(T, R12, RDI);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, R13, RAX);              /* len */
    e_test_r_r(T, R13, R13);
    size_t zero_l = e_jcc(T, CC_E);

    e_mov_r_r(T, RDI, R13);
    e_add_r_imm(T, RDI, 1);
    nc_call_rt(c, RT_ALLOC);
    e_push(T, RAX);
    e_mov_r_r(T, RDI, RAX);
    e_mov_r_r(T, RSI, R12);
    e_mov_r_r(T, RDX, R13);
    e_add_r_imm(T, RDX, 1);
    nc_call_rt(c, RT_MEMCPY);
    e_pop(T, R12);                       /* mutable copy tmp */

    /* strip trailing '/' while len > 1 */
    size_t trim = T->len;
    e_cmp_r_imm(T, R13, 1);
    size_t trim_done = e_jcc(T, CC_LE);
    e_mov_r_r(T, RCX, R12); e_add_r_r(T, RCX, R13); e_sub_r_imm(T, RCX, 1);
    e_movzx_r_mem8(T, RAX, RCX, 0);
    e_cmp_r_imm(T, RAX, '/');
    size_t trim_done2 = e_jcc(T, CC_NE);
    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, RCX, 0, RDX);
    e_sub_r_imm(T, R13, 1);
    size_t trim_back = e_jmp(T); e_patch_rel32(T, trim_back, trim);
    here(c, trim_done); here(c, trim_done2);

    e_mov_r_imm64(T, R14, 1);            /* i = 1 .. len-1 */
    size_t ploop = T->len;
    e_cmp_r_r(T, R14, R13);
    size_t pdone = e_jcc(T, CC_GE);
    e_mov_r_r(T, RCX, R12); e_add_r_r(T, RCX, R14);
    e_movzx_r_mem8(T, RAX, RCX, 0);
    e_cmp_r_imm(T, RAX, '/');
    size_t not_slash = e_jcc(T, CC_NE);
    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, RCX, 0, RDX);
    e_mov_r_imm64(T, RDI, (uint64_t)-100);
    e_mov_r_r(T, RSI, R12);
    e_mov_r_imm64(T, RDX, 0777);
    e_mov_r_imm64(T, RAX, 258);          /* sys_mkdirat */
    e_syscall(T);
    e_cmp_r_imm(T, RAX, 0);
    size_t mk_ok1 = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, -17);            /* -EEXIST */
    size_t mk_ok2 = e_jcc(T, CC_E);
    size_t mk_fail = e_jmp(T);
    here(c, mk_ok1); here(c, mk_ok2);
    e_mov_r_r(T, RCX, R12); e_add_r_r(T, RCX, R14);
    put_char(c, RCX, '/');
    here(c, not_slash);
    e_add_r_imm(T, R14, 1);
    size_t pback = e_jmp(T); e_patch_rel32(T, pback, ploop);

    here(c, pdone);
    e_mov_r_imm64(T, RDI, (uint64_t)-100);
    e_mov_r_r(T, RSI, R12);
    e_mov_r_imm64(T, RDX, 0777);
    e_mov_r_imm64(T, RAX, 258);
    e_syscall(T);
    e_cmp_r_imm(T, RAX, 0);
    size_t f_ok1 = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, -17);
    size_t f_ok2 = e_jcc(T, CC_E);

    here(c, mk_fail);
    nc_load_cstr(c, RDI, "mkdir: cannot create directory");
    nc_call_rt(c, RT_DIE);

    here(c, zero_l); here(c, f_ok1); here(c, f_ok2);
    e_mov_r_imm64(T, RAX, 1);
    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
    here(c, empty_p);
    e_mov_r_imm64(T, RAX, 1);
    e_ret(T);
}

static void emit_list_dir(NCtx *c) {
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, RSI, RDI);
    e_mov_r_imm64(T, RDI, (uint64_t)-100);
    e_mov_r_imm64(T, RDX, 65536);        /* O_RDONLY | O_DIRECTORY */
    e_xor_r_r(T, R10, R10);
    e_mov_r_imm64(T, RAX, 257);
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t open_ok = e_jcc(T, CC_NS);
    nc_load_cstr(c, RDI, "list_dir: cannot open directory");
    nc_call_rt(c, RT_DIE);
    here(c, open_ok);
    e_mov_r_r(T, R12, RAX);              /* fd */

    e_mov_r_imm64(T, RDI, 16);
    e_mov_r_imm64(T, RSI, AK_STRING);
    nc_call_rt(c, RT_ARR_NEW);
    e_mov_r_r(T, R13, RAX);              /* out array */

    e_mov_r_imm64(T, RDI, 4096);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R14, RAX);              /* dirent buf */

    size_t dloop = T->len;
    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, R14);
    e_mov_r_imm64(T, RDX, 4096);
    e_mov_r_imm64(T, RAX, 217);          /* sys_getdents64 */
    e_syscall(T);
    e_cmp_r_imm(T, RAX, 0);
    size_t derr = e_jcc(T, CC_L);
    size_t ddone = e_jcc(T, CC_E);
    e_mov_r_r(T, R15, RAX);              /* nread */
    e_xor_r_r(T, RBX, RBX);              /* pos */

    size_t eloop = T->len;
    e_cmp_r_r(T, RBX, R15);
    size_t edone = e_jcc(T, CC_GE);
    e_mov_r_r(T, R8, R14); e_add_r_r(T, R8, RBX); /* ent */
    e_movzx_r_mem16(T, RAX, R8, 16);     /* d_reclen */
    e_push(T, RAX);
    e_add_r_imm(T, R8, 19);              /* d_name */

    /* skip "." and ".." */
    e_movzx_r_mem8(T, RAX, R8, 0);
    e_cmp_r_imm(T, RAX, '.');
    size_t keep = e_jcc(T, CC_NE);
    e_movzx_r_mem8(T, RAX, R8, 1);
    e_test_r_r(T, RAX, RAX);
    size_t skip1 = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, '.');
    size_t keep2 = e_jcc(T, CC_NE);
    e_movzx_r_mem8(T, RAX, R8, 2);
    e_test_r_r(T, RAX, RAX);
    size_t skip2 = e_jcc(T, CC_E);

    here(c, keep); here(c, keep2);
    e_push(T, R8);
    e_mov_r_r(T, RDI, R8);
    nc_call_rt(c, RT_STRLEN);
    e_add_r_imm(T, RAX, 1);
    e_push(T, RAX);                      /* len + 1 */
    e_mov_r_r(T, RDI, RAX);
    nc_call_rt(c, RT_ALLOC);
    e_pop(T, RDX);                       /* len + 1 */
    e_pop(T, RSI);                       /* src d_name */
    e_push(T, RAX);                      /* dst copy */
    e_mov_r_r(T, RDI, RAX);
    nc_call_rt(c, RT_MEMCPY);
    e_pop(T, RSI);
    e_mov_r_r(T, RDI, R13);
    e_mov_r_imm64(T, RDX, VK_STRING);
    nc_call_rt(c, RT_ARR_PUSH);

    here(c, skip1); here(c, skip2);
    e_pop(T, RAX);
    e_add_r_r(T, RBX, RAX);
    size_t eback = e_jmp(T); e_patch_rel32(T, eback, eloop);

    here(c, edone);
    size_t dback = e_jmp(T); e_patch_rel32(T, dback, dloop);

    here(c, derr);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_imm64(T, RAX, 3);
    e_syscall(T);
    nc_load_cstr(c, RDI, "list_dir: read error");
    nc_call_rt(c, RT_DIE);

    here(c, ddone);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_imm64(T, RAX, 3);
    e_syscall(T);

    /* Bubble sort entries to match subi/C backend */
    e_mov_r_mem(T, R12, R13, ARR_COUNT);
    e_mov_r_mem(T, R14, R13, ARR_DATA);
    e_xor_r_r(T, RBX, RBX);
    size_t so_loop = T->len;
    e_cmp_r_r(T, RBX, R12);
    size_t so_done = e_jcc(T, CC_GE);
    e_mov_r_r(T, R15, RBX);
    e_add_r_imm(T, R15, 1);
    size_t si_loop = T->len;
    e_cmp_r_r(T, R15, R12);
    size_t si_done = e_jcc(T, CC_GE);

    e_mov_r_r(T, RAX, RBX); e_shl_r_imm8(T, RAX, 3); e_add_r_r(T, RAX, R14);
    e_mov_r_mem(T, RDI, RAX, 0);
    e_mov_r_r(T, RCX, R15); e_shl_r_imm8(T, RCX, 3); e_add_r_r(T, RCX, R14);
    e_mov_r_mem(T, RSI, RCX, 0);
    nc_call_rt(c, RT_STRCMP);
    e_cmp_r_imm(T, RAX, 0);
    size_t no_swap = e_jcc(T, CC_LE);

    e_mov_r_r(T, RAX, RBX); e_shl_r_imm8(T, RAX, 3); e_add_r_r(T, RAX, R14);
    e_mov_r_r(T, RCX, R15); e_shl_r_imm8(T, RCX, 3); e_add_r_r(T, RCX, R14);
    e_mov_r_mem(T, R8, RAX, 0);
    e_mov_r_mem(T, R9, RCX, 0);
    e_mov_mem_r(T, RAX, 0, R9);
    e_mov_mem_r(T, RCX, 0, R8);
    here(c, no_swap);
    e_add_r_imm(T, R15, 1);
    size_t si_back = e_jmp(T); e_patch_rel32(T, si_back, si_loop);
    here(c, si_done);
    e_add_r_imm(T, RBX, 1);
    size_t so_back = e_jmp(T); e_patch_rel32(T, so_back, so_loop);
    here(c, so_done);

    e_mov_r_r(T, RAX, R13);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_ret(T);
}

static void emit_remove(NCtx *c) {
    e_push(T, R12);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_imm64(T, RDI, (uint64_t)-100);
    e_mov_r_r(T, RSI, R12);
    e_mov_r_imm64(T, RDX, 512);          /* AT_REMOVEDIR */
    e_mov_r_imm64(T, RAX, 263);          /* sys_unlinkat */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t ok1 = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, -20);            /* -ENOTDIR */
    size_t retry = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, -22);            /* -EINVAL */
    size_t retry2 = e_jcc(T, CC_E);
    size_t check_enoent = e_jmp(T);

    here(c, retry); here(c, retry2);
    e_mov_r_imm64(T, RDI, (uint64_t)-100);
    e_mov_r_r(T, RSI, R12);
    e_xor_r_r(T, RDX, RDX);
    e_mov_r_imm64(T, RAX, 263);
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t ok2 = e_jcc(T, CC_E);

    here(c, check_enoent);
    e_cmp_r_imm(T, RAX, -2);             /* -ENOENT */
    size_t missing = e_jcc(T, CC_E);
    nc_load_cstr(c, RDI, "remove: cannot remove path");
    nc_call_rt(c, RT_DIE);

    here(c, missing);
    e_xor_r_r(T, RAX, RAX);
    size_t done = e_jmp(T);
    here(c, ok1); here(c, ok2);
    e_mov_r_imm64(T, RAX, 1);
    here(c, done);
    e_pop(T, R12);
    e_ret(T);
}

static void emit_rename(NCtx *c) {
    e_mov_r_r(T, R10, RSI);              /* newname */
    e_mov_r_r(T, RSI, RDI);              /* oldname */
    e_mov_r_imm64(T, RDI, (uint64_t)-100);
    e_mov_r_imm64(T, RDX, (uint64_t)-100);
    e_mov_r_imm64(T, RAX, 264);          /* sys_renameat */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t ok = e_jcc(T, CC_NS);
    nc_load_cstr(c, RDI, "rename: failed");
    nc_call_rt(c, RT_DIE);
    here(c, ok);
    e_mov_r_imm64(T, RAX, 1);
    e_ret(T);
}

static void emit_chmod(NCtx *c) {
    e_mov_r_r(T, RDX, RSI);              /* mode */
    e_mov_r_r(T, RSI, RDI);              /* filename */
    e_mov_r_imm64(T, RDI, (uint64_t)-100);
    e_mov_r_imm64(T, RAX, 268);          /* sys_fchmodat */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t ok = e_jcc(T, CC_NS);
    nc_load_cstr(c, RDI, "chmod: failed");
    nc_call_rt(c, RT_DIE);
    here(c, ok);
    e_mov_r_imm64(T, RAX, 1);
    e_ret(T);
}

/* rdi=str -> rax=f64 bits (parses [-+]digits[.digits][eE[-+]digits]) */
static void emit_strtod(NCtx *c) {
    e_push(T, RBX); e_push(T, R12); e_push(T, R13);
    e_test_r_r(T, RDI, RDI);
    size_t nonnull = e_jcc(T, CC_NE);
    e_xor_r_r(T, RAX, RAX);
    e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_ret(T);
    here(c, nonnull);

    e_mov_r_r(T, R12, RDI);              /* cursor */
    /* Skip leading whitespace */
    size_t ws_loop = T->len;
    e_movzx_r_mem8(T, RAX, R12, 0);
    e_cmp_r_imm(T, RAX, ' ');  size_t ws_yes1 = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, '\t'); size_t ws_yes2 = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, '\n'); size_t ws_yes3 = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, '\r'); size_t ws_done = e_jcc(T, CC_NE);
    here(c, ws_yes1); here(c, ws_yes2); here(c, ws_yes3);
    e_add_r_imm(T, R12, 1);
    size_t ws_back = e_jmp(T); e_patch_rel32(T, ws_back, ws_loop);
    here(c, ws_done);

    /* Optional sign in R13 (0=pos, 1=neg) */
    e_xor_r_r(T, R13, R13);
    e_movzx_r_mem8(T, RAX, R12, 0);
    e_cmp_r_imm(T, RAX, '-');
    size_t not_neg = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, R13, 1);
    e_add_r_imm(T, R12, 1);
    size_t sign_done = e_jmp(T);
    here(c, not_neg);
    e_cmp_r_imm(T, RAX, '+');
    size_t not_pos = e_jcc(T, CC_NE);
    e_add_r_imm(T, R12, 1);
    here(c, not_pos);
    here(c, sign_done);

    /* XMM0 = 0.0 (accumulator), XMM2 = 10.0, XMM3 = 0.1 */
    e_xor_r_r(T, RAX, RAX);
    e_movq_x_r(T, XMM0, RAX);
    e_mov_r_imm64(T, RAX, 0x4024000000000000ULL); /* 10.0 */
    e_movq_x_r(T, XMM2, RAX);
    e_mov_r_imm64(T, RAX, 0x3FB999999999999AULL); /* 0.1 */
    e_movq_x_r(T, XMM3, RAX);

    /* Integer part */
    size_t int_loop = T->len;
    e_movzx_r_mem8(T, RAX, R12, 0);
    e_sub_r_imm(T, RAX, '0');
    e_cmp_r_imm(T, RAX, 9);
    size_t int_done = e_jcc(T, CC_A);
    e_mulsd(T, XMM0, XMM2);
    e_cvtsi2sd(T, XMM1, RAX);
    e_addsd(T, XMM0, XMM1);
    e_add_r_imm(T, R12, 1);
    size_t int_back = e_jmp(T); e_patch_rel32(T, int_back, int_loop);
    here(c, int_done);

    /* Fractional part */
    e_movzx_r_mem8(T, RAX, R12, 0);
    e_cmp_r_imm(T, RAX, '.');
    size_t frac_done = e_jcc(T, CC_NE);
    e_add_r_imm(T, R12, 1);
    e_movsd_x_x(T, XMM4, XMM3);          /* scale = 0.1 */
    size_t frac_loop = T->len;
    e_movzx_r_mem8(T, RAX, R12, 0);
    e_sub_r_imm(T, RAX, '0');
    e_cmp_r_imm(T, RAX, 9);
    size_t frac_end = e_jcc(T, CC_A);
    e_cvtsi2sd(T, XMM1, RAX);
    e_mulsd(T, XMM1, XMM4);
    e_addsd(T, XMM0, XMM1);
    e_mulsd(T, XMM4, XMM3);
    e_add_r_imm(T, R12, 1);
    size_t frac_back = e_jmp(T); e_patch_rel32(T, frac_back, frac_loop);
    here(c, frac_end);
    here(c, frac_done);

    /* Optional exponent e/E [+-]digits */
    e_movzx_r_mem8(T, RAX, R12, 0);
    e_cmp_r_imm(T, RAX, 'e'); size_t exp_y1 = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, 'E'); size_t exp_done = e_jcc(T, CC_NE);
    here(c, exp_y1);
    e_add_r_imm(T, R12, 1);
    e_xor_r_r(T, RBX, RBX);              /* exp_neg = 0 */
    e_movzx_r_mem8(T, RAX, R12, 0);
    e_cmp_r_imm(T, RAX, '-');
    size_t enot_neg = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, RBX, 1);
    e_add_r_imm(T, R12, 1);
    size_t esign_done = e_jmp(T);
    here(c, enot_neg);
    e_cmp_r_imm(T, RAX, '+');
    size_t enot_pos = e_jcc(T, CC_NE);
    e_add_r_imm(T, R12, 1);
    here(c, enot_pos);
    here(c, esign_done);

    e_xor_r_r(T, RCX, RCX);              /* exp value */
    size_t exp_dloop = T->len;
    e_movzx_r_mem8(T, RAX, R12, 0);
    e_sub_r_imm(T, RAX, '0');
    e_cmp_r_imm(T, RAX, 9);
    size_t exp_ddone = e_jcc(T, CC_A);
    e_mov_r_imm64(T, RDX, 10);
    e_imul_r_r(T, RCX, RDX);
    e_add_r_r(T, RCX, RAX);
    e_add_r_imm(T, R12, 1);
    size_t exp_dback = e_jmp(T); e_patch_rel32(T, exp_dback, exp_dloop);
    here(c, exp_ddone);

    /* Apply exponent */
    size_t exp_apply = T->len;
    e_test_r_r(T, RCX, RCX);
    size_t exp_zero = e_jcc(T, CC_E);
    e_test_r_r(T, RBX, RBX);
    size_t exp_pos = e_jcc(T, CC_E);
    e_divsd(T, XMM0, XMM2);
    size_t exp_step = e_jmp(T);
    here(c, exp_pos);
    e_mulsd(T, XMM0, XMM2);
    here(c, exp_step);
    e_sub_r_imm(T, RCX, 1);
    size_t exp_aback = e_jmp(T); e_patch_rel32(T, exp_aback, exp_apply);
    here(c, exp_zero);
    here(c, exp_done);

    e_movq_r_x(T, RAX, XMM0);
    e_test_r_r(T, R13, R13);
    size_t pos_res = e_jcc(T, CC_E);
    e_mov_r_imm64(T, RDX, 0x8000000000000000ULL);
    e_xor_r_r(T, RAX, RDX);
    here(c, pos_res);
    e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_ret(T);
}

/* rdi=cmd -> rax=object{"code": int, "out": string} via Linux pipe2+fork+execve+wait4 */
static void emit_exec(NCtx *c) {
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_sub_r_imm(T, RSP, 64);
    /* [RSP+0..7]=fds[2], [RSP+8..15]=wstatus, [RSP+16..47]=argv[4], [RSP+48]=cap */
    e_mov_r_r(T, R12, RDI);              /* cmd */

    /* pipe2(fds, 0) */
    e_mov_r_r(T, RDI, RSP);
    e_xor_r_r(T, RSI, RSI);
    e_mov_r_imm64(T, RAX, 293);          /* sys_pipe2 */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t pipe_ok = e_jcc(T, CC_NS);
    nc_load_cstr(c, RDI, "exec: pipe2 failed");
    nc_call_rt(c, RT_DIE);
    here(c, pipe_ok);

    /* fork() */
    e_mov_r_imm64(T, RAX, 57);           /* sys_fork */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t fork_ok = e_jcc(T, CC_NS);
    nc_load_cstr(c, RDI, "exec: fork failed");
    nc_call_rt(c, RT_DIE);
    here(c, fork_ok);

    e_test_r_r(T, RAX, RAX);
    size_t is_parent = e_jcc(T, CC_NE);

    /* ---- Child process ---- */
    e_mov_r32_mem(T, RDI, RSP, 0);       /* close(fds[0]) */
    e_mov_r_imm64(T, RAX, 3);
    e_syscall(T);
    e_mov_r32_mem(T, RDI, RSP, 4);       /* dup2(fds[1], 1) */
    e_mov_r_imm64(T, RSI, 1);
    e_mov_r_imm64(T, RAX, 33);
    e_syscall(T);
    e_mov_r32_mem(T, RDI, RSP, 4);       /* close(fds[1]) */
    e_mov_r_imm64(T, RAX, 3);
    e_syscall(T);

    nc_load_cstr(c, RAX, "/bin/sh");
    e_mov_mem_r(T, RSP, 16, RAX);
    nc_load_cstr(c, RCX, "-c");
    e_mov_mem_r(T, RSP, 24, RCX);
    e_mov_mem_r(T, RSP, 32, R12);
    e_xor_r_r(T, RCX, RCX);
    e_mov_mem_r(T, RSP, 40, RCX);

    e_mov_r_r(T, RDI, RAX);              /* "/bin/sh" */
    e_mov_r_r(T, RSI, RSP);
    e_add_r_imm(T, RSI, 16);             /* argv */
    nc_load_bss(c, R11, 24);
    e_mov_r_mem(T, RDX, R11, 0);         /* envp */
    e_mov_r_imm64(T, RAX, 59);           /* sys_execve */
    e_syscall(T);
    e_mov_r_imm64(T, RDI, 127);
    e_mov_r_imm64(T, RAX, 231);          /* sys_exit_group */
    e_syscall(T);

    /* ---- Parent process ---- */
    here(c, is_parent);
    e_mov_r_r(T, R13, RAX);              /* child pid */
    e_mov_r32_mem(T, RDI, RSP, 4);       /* close(fds[1]) */
    e_mov_r_imm64(T, RAX, 3);
    e_syscall(T);

    /* Allocate read buffer: RBX=cap(4096), R14=buf, R15=len(0) */
    e_mov_r_imm64(T, RBX, 4096);
    e_mov_r_r(T, RDI, RBX);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R14, RAX);
    e_xor_r_r(T, R15, R15);

    size_t rd_loop = T->len;
    e_mov_r_r(T, RAX, R15);
    e_add_r_imm(T, RAX, 1024);
    e_cmp_r_r(T, RAX, RBX);
    size_t has_room = e_jcc(T, CC_B);
    /* Grow buffer 2x */
    e_shl_r_imm8(T, RBX, 1);
    e_mov_r_r(T, RDI, RBX);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R12, RAX);              /* new buf */
    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, R14);
    e_mov_r_r(T, RDX, R15);
    nc_call_rt(c, RT_MEMCPY);
    e_mov_r_r(T, R14, R12);
    here(c, has_room);

    e_mov_r32_mem(T, RDI, RSP, 0);       /* fds[0] */
    e_mov_r_r(T, RSI, R14);
    e_add_r_r(T, RSI, R15);
    e_mov_r_r(T, RDX, RBX);
    e_sub_r_r(T, RDX, R15);
    e_sub_r_imm(T, RDX, 1);
    e_xor_r_r(T, RAX, RAX);              /* sys_read = 0 */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t rd_done = e_jcc(T, CC_LE);
    e_add_r_r(T, R15, RAX);
    size_t rd_back = e_jmp(T); e_patch_rel32(T, rd_back, rd_loop);
    here(c, rd_done);

    /* NUL-terminate output */
    e_mov_r_r(T, RAX, R14);
    e_add_r_r(T, RAX, R15);
    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, RAX, 0, RDX);

    /* close(fds[0]) */
    e_mov_r32_mem(T, RDI, RSP, 0);
    e_mov_r_imm64(T, RAX, 3);
    e_syscall(T);

    /* wait4(pid, &wstatus, 0, NULL) */
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RSP, 8, RAX);
    e_mov_r_r(T, RDI, R13);
    e_mov_r_r(T, RSI, RSP);
    e_add_r_imm(T, RSI, 8);
    e_xor_r_r(T, RDX, RDX);
    e_xor_r_r(T, R10, R10);
    e_mov_r_imm64(T, RAX, 61);           /* sys_wait4 */
    e_syscall(T);

    /* Extract exit status into R15 */
    e_mov_r32_mem(T, RAX, RSP, 8);
    e_mov_r_r(T, RCX, RAX);
    e_and_r_imm(T, RCX, 0x7F);
    e_test_r_r(T, RCX, RCX);
    size_t by_sig = e_jcc(T, CC_NE);
    e_shr_r_imm8(T, RAX, 8);
    e_and_r_imm(T, RAX, 0xFF);
    e_mov_r_r(T, R15, RAX);
    size_t st_done = e_jmp(T);
    here(c, by_sig);
    e_add_r_imm(T, RCX, 128);
    e_mov_r_r(T, R15, RCX);
    here(c, st_done);

    /* Build result object {"code": R15, "out": R14} */
    e_mov_r_imm64(T, RDI, 4);
    nc_call_rt(c, RT_OBJ_NEW);
    e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12);
    nc_load_cstr(c, RSI, "code");
    e_mov_r_r(T, RDX, R15);
    e_mov_r_imm64(T, RCX, VK_INT);
    nc_call_rt(c, RT_OBJ_SET);

    e_mov_r_r(T, RDI, R12);
    nc_load_cstr(c, RSI, "out");
    e_mov_r_r(T, RDX, R14);
    e_mov_r_imm64(T, RCX, VK_STRING);
    nc_call_rt(c, RT_OBJ_SET);

    e_mov_r_r(T, RAX, R12);
    e_add_r_imm(T, RSP, 64);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_ret(T);
}

/* Helper to emit SHA-256 64-byte block compression on block pointer in RDI,
   using H[8] at [RBP-32..-4], W[64] at [RBP-288..-36], K table pointer in R15. */
static void emit_sha256_compress_inline(NCtx *c) {
    /* Load 16 big-endian uint32 words from [RDI + 4*i] into W[i] */
    e_xor_r_r(T, RCX, RCX);
    size_t ld_loop = T->len;
    e_cmp_r_imm(T, RCX, 16);
    size_t ld_done = e_jcc(T, CC_GE);
    e_mov_r_r(T, RAX, RCX); e_shl_r_imm8(T, RAX, 2); e_add_r_r(T, RAX, RDI);
    e_movzx_r_mem8(T, R8,  RAX, 0); e_shl_r_imm8(T, R8,  24);
    e_movzx_r_mem8(T, R9,  RAX, 1); e_shl_r_imm8(T, R9,  16); e_or_r_r(T, R8, R9);
    e_movzx_r_mem8(T, R9,  RAX, 2); e_shl_r_imm8(T, R9,   8); e_or_r_r(T, R8, R9);
    e_movzx_r_mem8(T, R9,  RAX, 3); e_or_r_r(T, R8, R9);
    e_mov_r_r(T, RAX, RCX); e_shl_r_imm8(T, RAX, 2); e_add_r_r(T, RAX, RBP);
    e_mov_mem32_r(T, RAX, -288, R8);
    e_add_r_imm(T, RCX, 1);
    size_t ld_back = e_jmp(T); e_patch_rel32(T, ld_back, ld_loop);
    here(c, ld_done);

    /* Expand W[16..63]: s0 = ror(W[i-15],7)^ror(W[i-15],18)^(W[i-15]>>3);
                         s1 = ror(W[i-2],17)^ror(W[i-2],19)^(W[i-2]>>10);
                         W[i] = W[i-16] + s0 + W[i-7] + s1 */
    e_mov_r_imm64(T, RCX, 16);
    size_t ex_loop = T->len;
    e_cmp_r_imm(T, RCX, 64);
    size_t ex_done = e_jcc(T, CC_GE);
    e_mov_r_r(T, R10, RCX); e_shl_r_imm8(T, R10, 2); e_add_r_r(T, R10, RBP);
    /* s0 from W[i-15] at [R10 - 288 - 60] = [R10 - 348] */
    e_mov_r32_mem(T, RAX, R10, -348);
    e_mov_r_r(T, R8, RAX); e_ror32_r_imm8(T, R8, 7);
    e_mov_r_r(T, R9, RAX); e_ror32_r_imm8(T, R9, 18); e_xor_r_r(T, R8, R9);
    e_shr_r_imm8(T, RAX, 3); e_xor_r_r(T, R8, RAX);   /* R8 = s0 */
    /* s1 from W[i-2] at [R10 - 288 - 8] = [R10 - 296] */
    e_mov_r32_mem(T, RAX, R10, -296);
    e_mov_r_r(T, R9, RAX); e_ror32_r_imm8(T, R9, 17);
    e_mov_r_r(T, RDX, RAX); e_ror32_r_imm8(T, RDX, 19); e_xor_r_r(T, R9, RDX);
    e_shr_r_imm8(T, RAX, 10); e_xor_r_r(T, R9, RAX);  /* R9 = s1 */
    /* sum W[i-16] (-352) + s0 + W[i-7] (-316) + s1 */
    e_mov_r32_mem(T, RAX, R10, -352);
    e_add_r_r(T, RAX, R8);
    e_mov_r32_mem(T, RDX, R10, -316);
    e_add_r_r(T, RAX, RDX);
    e_add_r_r(T, RAX, R9);
    e_mov_mem32_r(T, R10, -288, RAX);
    e_add_r_imm(T, RCX, 1);
    size_t ex_back = e_jmp(T); e_patch_rel32(T, ex_back, ex_loop);
    here(c, ex_done);

    /* Working vars a..h stored at [RBP-320..-292]: copy H[0..7] -> V[0..7] */
    for (int i = 0; i < 8; i++) {
        e_mov_r32_mem(T, RAX, RBP, -32 + i * 4);
        e_mov_mem32_r(T, RBP, -320 + i * 4, RAX);
    }

    /* 64 compression rounds */
    e_xor_r_r(T, RCX, RCX);
    size_t rd_loop = T->len;
    e_cmp_r_imm(T, RCX, 64);
    size_t rd_done = e_jcc(T, CC_GE);

    /* S1 = ror(e,6)^ror(e,11)^ror(e,25)  (e is V[4] at -304) */
    e_mov_r32_mem(T, RAX, RBP, -304);
    e_mov_r_r(T, R8, RAX);  e_ror32_r_imm8(T, R8, 6);
    e_mov_r_r(T, R9, RAX);  e_ror32_r_imm8(T, R9, 11); e_xor_r_r(T, R8, R9);
    e_mov_r_r(T, R9, RAX);  e_ror32_r_imm8(T, R9, 25); e_xor_r_r(T, R8, R9);
    /* ch = (e & f) ^ ((~e) & g)  (f=-300, g=-296) */
    e_mov_r32_mem(T, R9,  RBP, -300); e_and_r_r(T, R9, RAX);
    e_not_r(T, RAX);
    e_mov_r32_mem(T, RDX, RBP, -296); e_and_r_r(T, RAX, RDX);
    e_xor_r_r(T, R9, RAX);               /* R9 = ch */
    /* temp1 = h (-292) + S1 + ch + K[i] + W[i] -> R10 */
    e_mov_r32_mem(T, R10, RBP, -292);
    e_add_r_r(T, R10, R8);
    e_add_r_r(T, R10, R9);
    e_mov_r_r(T, RAX, RCX); e_shl_r_imm8(T, RAX, 2);
    e_mov_r_r(T, RDX, RAX); e_add_r_r(T, RDX, R15);
    e_mov_r32_mem(T, RDX, RDX, 0);       /* K[i] */
    e_add_r_r(T, R10, RDX);
    e_add_r_r(T, RAX, RBP);
    e_mov_r32_mem(T, RDX, RAX, -288);    /* W[i] */
    e_add_r_r(T, R10, RDX);

    /* S0 = ror(a,2)^ror(a,13)^ror(a,22)  (a=-320) */
    e_mov_r32_mem(T, RAX, RBP, -320);
    e_mov_r_r(T, R8, RAX); e_ror32_r_imm8(T, R8, 2);
    e_mov_r_r(T, R9, RAX); e_ror32_r_imm8(T, R9, 13); e_xor_r_r(T, R8, R9);
    e_mov_r_r(T, R9, RAX); e_ror32_r_imm8(T, R9, 22); e_xor_r_r(T, R8, R9);
    /* maj = (a&b)^(a&c)^(b&c)  (b=-316, c=-312) */
    e_mov_r32_mem(T, R9,  RBP, -316);
    e_mov_r32_mem(T, RDX, RBP, -312);
    e_mov_r_r(T, R11, RAX); e_and_r_r(T, R11, R9);     /* a&b */
    e_and_r_r(T, RAX, RDX); e_xor_r_r(T, R11, RAX);    /* ^ (a&c) */
    e_and_r_r(T, R9,  RDX); e_xor_r_r(T, R11, R9);     /* ^ (b&c) */
    e_add_r_r(T, R8, R11);                             /* R8 = temp2 = S0 + maj */

    /* Shift working state: h=g, g=f, f=e, e=d+temp1, d=c, c=b, b=a, a=temp1+temp2 */
    e_mov_r32_mem(T, RAX, RBP, -296); e_mov_mem32_r(T, RBP, -292, RAX); /* h=g */
    e_mov_r32_mem(T, RAX, RBP, -300); e_mov_mem32_r(T, RBP, -296, RAX); /* g=f */
    e_mov_r32_mem(T, RAX, RBP, -304); e_mov_mem32_r(T, RBP, -300, RAX); /* f=e */
    e_mov_r32_mem(T, RAX, RBP, -308); e_add_r_r(T, RAX, R10);
    e_mov_mem32_r(T, RBP, -304, RAX);                                   /* e=d+t1 */
    e_mov_r32_mem(T, RAX, RBP, -312); e_mov_mem32_r(T, RBP, -308, RAX); /* d=c */
    e_mov_r32_mem(T, RAX, RBP, -316); e_mov_mem32_r(T, RBP, -312, RAX); /* c=b */
    e_mov_r32_mem(T, RAX, RBP, -320); e_mov_mem32_r(T, RBP, -316, RAX); /* b=a */
    e_add_r_r(T, R10, R8);
    e_mov_mem32_r(T, RBP, -320, R10);                                   /* a=t1+t2 */

    e_add_r_imm(T, RCX, 1);
    size_t rd_back = e_jmp(T); e_patch_rel32(T, rd_back, rd_loop);
    here(c, rd_done);

    /* H[i] += V[i] */
    for (int i = 0; i < 8; i++) {
        e_mov_r32_mem(T, RAX, RBP, -32 + i * 4);
        e_mov_r32_mem(T, RDX, RBP, -320 + i * 4);
        e_add_r_r(T, RAX, RDX);
        e_mov_mem32_r(T, RBP, -32 + i * 4, RAX);
    }
}

/* rdi=str -> rax=64-char lowercase hex SHA-256 digest */
static void emit_sha256(NCtx *c) {
    static const uint32_t K[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    static const uint32_t H0[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };
    size_t k_off  = nc_intern(c, K, sizeof(K));
    size_t h0_off = nc_intern(c, H0, sizeof(H0));

    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    /* Reserve 400 bytes below RBP:
       [RBP-32..-4]   H[8]
       [RBP-288..-36] W[64]
       [RBP-320..-292] V[8]
       [RBP-384..-321] pad[64]
       (note callee-saved pushes are at RBP-8..-40? WAIT: push callee-saved BEFORE moving RBP!) */
    /* Fix frame cleanly: undo and redo properly by adjusting sub before RBP:
       Actually RBP was set before pushes, so callee-saved regs occupy [RBP-40..-8]!
       Instead, simply allocate stack AFTER setting RBP and save callee-saved regs at the bottom! */
    /* Let's restore clean layout: rewind those 5 pushes? No, we haven't emitted them yet!
       Wait — we DID emit them above! So just put our locals below RBP-40:
       Even simpler: re-set RBP = RSP right here! */
    e_mov_r_r(T, RBP, RSP);
    e_sub_r_imm(T, RSP, 400);

    e_mov_r_r(T, R12, RDI);              /* msg_ptr */
    e_test_r_r(T, R12, R12);
    size_t nn = e_jcc(T, CC_NE);
    nc_load_cstr(c, R12, "");
    here(c, nn);
    e_mov_r_r(T, RDI, R12);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, R13, RAX);              /* msg_len */
    nc_load_data(c, R15, k_off);         /* K table */

    /* Init H[0..7] from H0 */
    nc_load_data(c, RAX, h0_off);
    for (int i = 0; i < 8; i++) {
        e_mov_r32_mem(T, RDX, RAX, i * 4);
        e_mov_mem32_r(T, RBP, -32 + i * 4, RDX);
    }

    /* Process all full 64-byte blocks */
    e_xor_r_r(T, R14, R14);              /* offset = 0 */
    size_t blk_loop = T->len;
    e_mov_r_r(T, RAX, R13);
    e_sub_r_r(T, RAX, R14);
    e_cmp_r_imm(T, RAX, 64);
    size_t blk_done = e_jcc(T, CC_B);
    e_mov_r_r(T, RDI, R12);
    e_add_r_r(T, RDI, R14);
    emit_sha256_compress_inline(c);
    e_add_r_imm(T, R14, 64);
    size_t blk_back = e_jmp(T); e_patch_rel32(T, blk_back, blk_loop);
    here(c, blk_done);

    /* Zero pad[64] at [RBP-384..-321] */
    e_xor_r_r(T, RAX, RAX);
    for (int i = 0; i < 8; i++)
        e_mov_mem_r(T, RBP, -384 + i * 8, RAX);

    /* Copy remaining rem = R13 - R14 bytes into pad[0..rem-1] */
    e_mov_r_r(T, RBX, R13);
    e_sub_r_r(T, RBX, R14);              /* rem */
    e_xor_r_r(T, RCX, RCX);
    size_t cp_loop = T->len;
    e_cmp_r_r(T, RCX, RBX);
    size_t cp_done = e_jcc(T, CC_GE);
    e_mov_r_r(T, RAX, R12); e_add_r_r(T, RAX, R14); e_add_r_r(T, RAX, RCX);
    e_movzx_r_mem8(T, RDX, RAX, 0);
    e_mov_r_r(T, RAX, RBP); e_add_r_r(T, RAX, RCX);
    e_mov_mem8_r(T, RAX, -384, RDX);
    e_add_r_imm(T, RCX, 1);
    size_t cp_back = e_jmp(T); e_patch_rel32(T, cp_back, cp_loop);
    here(c, cp_done);

    /* Append 0x80 at pad[rem] */
    e_mov_r_r(T, RAX, RBP); e_add_r_r(T, RAX, RBX);
    e_mov_r_imm64(T, RDX, 0x80);
    e_mov_mem8_r(T, RAX, -384, RDX);

    /* If rem >= 56, compress this block and zero pad[64] for a second final block */
    e_cmp_r_imm(T, RBX, 56);
    size_t fits_one = e_jcc(T, CC_B);
    e_mov_r_r(T, RDI, RBP); e_sub_r_imm(T, RDI, 384);
    emit_sha256_compress_inline(c);
    e_xor_r_r(T, RAX, RAX);
    for (int i = 0; i < 8; i++)
        e_mov_mem_r(T, RBP, -384 + i * 8, RAX);
    here(c, fits_one);

    /* Write big-endian 64-bit bit-length (msg_len * 8) at pad[56..63] = [RBP-328..-321] */
    e_mov_r_r(T, RAX, R13);
    e_shl_r_imm8(T, RAX, 3);             /* bits */
    for (int i = 7; i >= 0; i--) {
        e_mov_mem8_r(T, RBP, -328 + i, RAX);
        if (i > 0) e_shr_r_imm8(T, RAX, 8);
    }

    /* Compress final block */
    e_mov_r_r(T, RDI, RBP); e_sub_r_imm(T, RDI, 384);
    emit_sha256_compress_inline(c);

    /* Format 8 words of H into 65-byte lowercase hex string */
    e_mov_r_imm64(T, RDI, 65);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R12, RAX);              /* out */
    nc_load_cstr(c, R14, "0123456789abcdef");

    e_xor_r_r(T, RCX, RCX);              /* word index 0..7 */
    size_t hw_loop = T->len;
    e_cmp_r_imm(T, RCX, 8);
    size_t hw_done = e_jcc(T, CC_GE);
    e_mov_r_r(T, RAX, RCX); e_shl_r_imm8(T, RAX, 2); e_add_r_r(T, RAX, RBP);
    e_mov_r32_mem(T, R8, RAX, -32);      /* H[w] */
    e_mov_r_r(T, R9, RCX); e_shl_r_imm8(T, R9, 3); e_add_r_r(T, R9, R12); /* out + w*8 */
    for (int nib = 7; nib >= 0; nib--) {
        e_mov_r_r(T, RDX, R8);
        e_and_r_imm(T, RDX, 0xF);
        e_add_r_r(T, RDX, R14);
        e_movzx_r_mem8(T, RAX, RDX, 0);
        e_mov_mem8_r(T, R9, nib, RAX);
        if (nib > 0) e_shr_r_imm8(T, R8, 4);
    }
    e_add_r_imm(T, RCX, 1);
    size_t hw_back = e_jmp(T); e_patch_rel32(T, hw_back, hw_loop);
    here(c, hw_done);
    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, R12, 64, RDX);

    e_mov_r_r(T, RAX, R12);
    e_mov_r_r(T, RSP, RBP);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_pop(T, RBP);
    e_ret(T);
}

/* rdi=url ("http://IP[:port]/path"), rsi=post_body (or 0 for GET)
   -> rax=body_str (NUL-terminated), rdx=body_len */
static void emit_net_http(NCtx *c) {
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, RBP, RSP);
    /* Stack layout below RBP:
       [RBP-16..-1]   struct sockaddr_in (16 bytes)
       [RBP-24]       post_body ptr
       [RBP-32]       host_str ptr
       [RBP-40]       path_str ptr
       [RBP-48]       socket fd
       [RBP-56]       resp_cap */
    e_sub_r_imm(T, RSP, 64);
    e_mov_mem_r(T, RBP, -24, RSI);       /* save post_body */

    /* Verify "http://" prefix */
    e_mov_r_r(T, R12, RDI);
    e_movzx_r_mem8(T, RAX, R12, 0); e_cmp_r_imm(T, RAX, 'h'); size_t b0 = e_jcc(T, CC_NE);
    e_movzx_r_mem8(T, RAX, R12, 1); e_cmp_r_imm(T, RAX, 't'); size_t b1 = e_jcc(T, CC_NE);
    e_movzx_r_mem8(T, RAX, R12, 2); e_cmp_r_imm(T, RAX, 't'); size_t b2 = e_jcc(T, CC_NE);
    e_movzx_r_mem8(T, RAX, R12, 3); e_cmp_r_imm(T, RAX, 'p'); size_t b3 = e_jcc(T, CC_NE);
    e_movzx_r_mem8(T, RAX, R12, 4); e_cmp_r_imm(T, RAX, ':'); size_t b4 = e_jcc(T, CC_NE);
    e_movzx_r_mem8(T, RAX, R12, 5); e_cmp_r_imm(T, RAX, '/'); size_t b5 = e_jcc(T, CC_NE);
    e_movzx_r_mem8(T, RAX, R12, 6); e_cmp_r_imm(T, RAX, '/'); size_t url_ok = e_jcc(T, CC_E);
    here(c, b0); here(c, b1); here(c, b2); here(c, b3); here(c, b4); here(c, b5);
    nc_load_cstr(c, RDI, "net: only http:// URLs are supported");
    nc_call_rt(c, RT_DIE);
    here(c, url_ok);

    e_add_r_imm(T, R12, 7);              /* host start */
    /* Scan host end (stop at ':', '/', or '\0') */
    e_mov_r_r(T, R13, R12);
    size_t h_loop = T->len;
    e_movzx_r_mem8(T, RAX, R13, 0);
    e_test_r_r(T, RAX, RAX);   size_t h_end1 = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, ':');  size_t h_end2 = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, '/');  size_t h_end3 = e_jcc(T, CC_E);
    e_add_r_imm(T, R13, 1);
    size_t h_back = e_jmp(T); e_patch_rel32(T, h_back, h_loop);
    here(c, h_end1); here(c, h_end2); here(c, h_end3);

    /* Copy host string into heap for Host: header */
    e_mov_r_r(T, RBX, R13);
    e_sub_r_r(T, RBX, R12);              /* host_len */
    e_mov_r_r(T, RDI, RBX); e_add_r_imm(T, RDI, 1);
    nc_call_rt(c, RT_ALLOC);
    e_mov_mem_r(T, RBP, -32, RAX);       /* host_str */
    e_mov_r_r(T, RDI, RAX);
    e_mov_r_r(T, RSI, R12);
    e_mov_r_r(T, RDX, RBX);
    nc_call_rt(c, RT_MEMCPY);
    e_mov_r_mem(T, RAX, RBP, -32);
    e_add_r_r(T, RAX, RBX);
    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, RAX, 0, RDX);

    /* Parse IPv4 address into R14 (network byte order): "localhost" -> 127.0.0.1, else a.b.c.d */
    e_mov_r_mem(T, RDI, RBP, -32);
    nc_load_cstr(c, RSI, "localhost");
    nc_call_rt(c, RT_STRCMP);
    e_test_r_r(T, RAX, RAX);
    size_t not_lh = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, R14, 0x0100007FULL); /* 127.0.0.1 */
    size_t ip_done = e_jmp(T);
    here(c, not_lh);

    /* Parse 4 dotted octets from host_str */
    e_mov_r_mem(T, R8, RBP, -32);
    e_xor_r_r(T, R14, R14);              /* ip */
    e_xor_r_r(T, RCX, RCX);              /* shift = 0, 8, 16, 24 */
    size_t oct_loop = T->len;
    e_xor_r_r(T, R9, R9);                /* octet val */
    size_t dig_loop = T->len;
    e_movzx_r_mem8(T, RAX, R8, 0);
    e_sub_r_imm(T, RAX, '0');
    e_cmp_r_imm(T, RAX, 9);
    size_t dig_done = e_jcc(T, CC_A);
    e_mov_r_imm64(T, RDX, 10);
    e_imul_r_r(T, R9, RDX);
    e_add_r_r(T, R9, RAX);
    e_add_r_imm(T, R8, 1);
    size_t dig_back = e_jmp(T); e_patch_rel32(T, dig_back, dig_loop);
    here(c, dig_done);
    e_and_r_imm(T, R9, 0xFF);
    e_shl_r_cl(T, R9);
    e_or_r_r(T, R14, R9);
    e_movzx_r_mem8(T, RAX, R8, 0);
    e_cmp_r_imm(T, RAX, '.');
    size_t oct_done = e_jcc(T, CC_NE);
    e_add_r_imm(T, R8, 1);
    e_add_r_imm(T, RCX, 8);
    e_cmp_r_imm(T, RCX, 32);
    size_t oct_back = e_jcc(T, CC_B); e_patch_rel32(T, oct_back, oct_loop);
    here(c, oct_done);
    here(c, ip_done);

    /* Parse optional :port into R15 (default 80) */
    e_mov_r_imm64(T, R15, 80);
    e_movzx_r_mem8(T, RAX, R13, 0);
    e_cmp_r_imm(T, RAX, ':');
    size_t no_port = e_jcc(T, CC_NE);
    e_add_r_imm(T, R13, 1);
    e_xor_r_r(T, R15, R15);
    size_t pt_loop = T->len;
    e_movzx_r_mem8(T, RAX, R13, 0);
    e_sub_r_imm(T, RAX, '0');
    e_cmp_r_imm(T, RAX, 9);
    size_t pt_done = e_jcc(T, CC_A);
    e_mov_r_imm64(T, RDX, 10);
    e_imul_r_r(T, R15, RDX);
    e_add_r_r(T, R15, RAX);
    e_add_r_imm(T, R13, 1);
    size_t pt_back = e_jmp(T); e_patch_rel32(T, pt_back, pt_loop);
    here(c, pt_done);
    here(c, no_port);

    /* Path pointer: R13 if starts with '/', else "/" */
    e_movzx_r_mem8(T, RAX, R13, 0);
    e_test_r_r(T, RAX, RAX);
    size_t has_path = e_jcc(T, CC_NE);
    nc_load_cstr(c, R13, "/");
    here(c, has_path);
    e_mov_mem_r(T, RBP, -40, R13);

    /* Populate sockaddr_in at [RBP-16] */
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RBP, -16, RAX);
    e_mov_mem_r(T, RBP, -8,  RAX);
    e_mov_r_imm64(T, RAX, 2);            /* AF_INET */
    e_mov_mem16_r(T, RBP, -16, RAX);
    /* htons(port) */
    e_mov_r_r(T, RAX, R15); e_and_r_imm(T, RAX, 0xFF); e_shl_r_imm8(T, RAX, 8);
    e_mov_r_r(T, RDX, R15); e_shr_r_imm8(T, RDX, 8);   e_and_r_imm(T, RDX, 0xFF);
    e_or_r_r(T, RAX, RDX);
    e_mov_mem16_r(T, RBP, -14, RAX);
    e_mov_mem32_r(T, RBP, -12, R14);     /* sin_addr */

    /* socket(AF_INET=2, SOCK_STREAM=1, 0) */
    e_mov_r_imm64(T, RDI, 2);
    e_mov_r_imm64(T, RSI, 1);
    e_xor_r_r(T, RDX, RDX);
    e_mov_r_imm64(T, RAX, 41);           /* sys_socket */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t sock_ok = e_jcc(T, CC_NS);
    nc_load_cstr(c, RDI, "net: socket failed");
    nc_call_rt(c, RT_DIE);
    here(c, sock_ok);
    e_mov_mem_r(T, RBP, -48, RAX);       /* fd */

    /* connect(fd, &addr, 16) */
    e_mov_r_r(T, RDI, RAX);
    e_mov_r_r(T, RSI, RBP); e_sub_r_imm(T, RSI, 16);
    e_mov_r_imm64(T, RDX, 16);
    e_mov_r_imm64(T, RAX, 42);           /* sys_connect */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t conn_ok = e_jcc(T, CC_NS);
    nc_load_cstr(c, RDI, "net: connect failed");
    nc_call_rt(c, RT_DIE);
    here(c, conn_ok);

    /* Build HTTP request string in R12 using RT_CONCAT */
    e_mov_r_mem(T, RAX, RBP, -24);       /* post_body */
    e_test_r_r(T, RAX, RAX);
    size_t is_post = e_jcc(T, CC_NE);
    nc_load_cstr(c, R12, "GET ");
    size_t m_done = e_jmp(T);
    here(c, is_post);
    nc_load_cstr(c, R12, "POST ");
    here(c, m_done);

    e_mov_r_r(T, RDI, R12); e_mov_r_mem(T, RSI, RBP, -40); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, " HTTP/1.1\r\nHost: "); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); e_mov_r_mem(T, RSI, RBP, -32); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "\r\nConnection: close\r\n"); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);

    e_mov_r_mem(T, R13, RBP, -24);       /* post_body */
    e_test_r_r(T, R13, R13);
    size_t no_body = e_jcc(T, CC_E);
    e_mov_r_r(T, RDI, R13); nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, RDI, RAX); nc_call_rt(c, RT_I2S);
    e_mov_r_r(T, R14, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "Content-Length: "); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); e_mov_r_r(T, RSI, R14); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "\r\n\r\n"); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); e_mov_r_r(T, RSI, R13); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    size_t req_ready = e_jmp(T);
    here(c, no_body);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "\r\n"); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    here(c, req_ready);

    /* Send full request via sys_write loop */
    e_mov_r_r(T, RDI, R12); nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, R13, RAX);              /* remaining */
    e_xor_r_r(T, R14, R14);              /* sent */
    size_t wr_loop = T->len;
    e_cmp_r_r(T, R14, R13);
    size_t wr_done = e_jcc(T, CC_GE);
    e_mov_r_mem(T, RDI, RBP, -48);
    e_mov_r_r(T, RSI, R12); e_add_r_r(T, RSI, R14);
    e_mov_r_r(T, RDX, R13); e_sub_r_r(T, RDX, R14);
    e_mov_r_imm64(T, RAX, 1);            /* sys_write */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t wr_err = e_jcc(T, CC_LE);
    e_add_r_r(T, R14, RAX);
    size_t wr_back = e_jmp(T); e_patch_rel32(T, wr_back, wr_loop);
    here(c, wr_err); here(c, wr_done);

    /* Read full HTTP response into growable buffer: RBX=cap, R14=buf, R15=len */
    e_mov_r_imm64(T, RBX, 8192);
    e_mov_r_r(T, RDI, RBX);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R14, RAX);
    e_xor_r_r(T, R15, R15);

    size_t r_loop = T->len;
    e_mov_r_r(T, RAX, R15); e_add_r_imm(T, RAX, 2048);
    e_cmp_r_r(T, RAX, RBX);
    size_t r_room = e_jcc(T, CC_B);
    e_shl_r_imm8(T, RBX, 1);
    e_mov_r_r(T, RDI, RBX); nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); e_mov_r_r(T, RSI, R14); e_mov_r_r(T, RDX, R15);
    nc_call_rt(c, RT_MEMCPY);
    e_mov_r_r(T, R14, R12);
    here(c, r_room);

    e_mov_r_mem(T, RDI, RBP, -48);
    e_mov_r_r(T, RSI, R14); e_add_r_r(T, RSI, R15);
    e_mov_r_r(T, RDX, RBX); e_sub_r_r(T, RDX, R15); e_sub_r_imm(T, RDX, 1);
    e_xor_r_r(T, RAX, RAX);              /* sys_read */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t r_done = e_jcc(T, CC_LE);
    e_add_r_r(T, R15, RAX);
    size_t r_back = e_jmp(T); e_patch_rel32(T, r_back, r_loop);
    here(c, r_done);

    /* NUL-terminate and close socket */
    e_mov_r_r(T, RAX, R14); e_add_r_r(T, RAX, R15);
    e_xor_r_r(T, RDX, RDX); e_mov_mem8_r(T, RAX, 0, RDX);
    e_mov_r_mem(T, RDI, RBP, -48);
    e_mov_r_imm64(T, RAX, 3);            /* sys_close */
    e_syscall(T);

    /* Locate "\r\n\r\n" separator */
    e_xor_r_r(T, RCX, RCX);
    size_t sep_loop = T->len;
    e_mov_r_r(T, RAX, RCX); e_add_r_imm(T, RAX, 4);
    e_cmp_r_r(T, RAX, R15);
    size_t sep_miss = e_jcc(T, CC_A);
    e_mov_r_r(T, R8, R14); e_add_r_r(T, R8, RCX);
    e_movzx_r_mem8(T, RAX, R8, 0); e_cmp_r_imm(T, RAX, '\r'); size_t m0 = e_jcc(T, CC_NE);
    e_movzx_r_mem8(T, RAX, R8, 1); e_cmp_r_imm(T, RAX, '\n'); size_t m1 = e_jcc(T, CC_NE);
    e_movzx_r_mem8(T, RAX, R8, 2); e_cmp_r_imm(T, RAX, '\r'); size_t m2 = e_jcc(T, CC_NE);
    e_movzx_r_mem8(T, RAX, R8, 3); e_cmp_r_imm(T, RAX, '\n'); size_t sep_hit = e_jcc(T, CC_E);
    here(c, m0); here(c, m1); here(c, m2);
    e_add_r_imm(T, RCX, 1);
    size_t sep_back = e_jmp(T); e_patch_rel32(T, sep_back, sep_loop);

    here(c, sep_hit);
    e_add_r_imm(T, RCX, 4);
    e_mov_r_r(T, RAX, R14); e_add_r_r(T, RAX, RCX);  /* body ptr */
    e_mov_r_r(T, RDX, R15); e_sub_r_r(T, RDX, RCX);  /* body len */
    size_t net_done = e_jmp(T);

    here(c, sep_miss);
    e_mov_r_r(T, RAX, R14);
    e_mov_r_r(T, RDX, R15);

    here(c, net_done);
    e_mov_r_r(T, RSP, RBP);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_pop(T, RBP);
    e_ret(T);
}

/* ----------------------------------------------------------------
   TCP Sockets, HTTP Server & Time via Linux x86-64 syscalls
   ---------------------------------------------------------------- */

/* Helper: populate struct sockaddr_in at [base + disp] from host_reg (ptr) and port_reg (int).
   Clobbers RAX, RCX, RDX, R8, R9, R10, R11, RDI, RSI. Save host/port in callee-saved regs first! */
static void emit_fill_sockaddr_ipv4(NCtx *c, int host_reg, int port_reg,
                                    int base, int32_t disp, int for_bind) {
    /* Save host and port on stack briefly or assume host_reg/port_reg are R12/R13 (callee-saved) */
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, base, disp, RAX);
    e_mov_mem_r(T, base, disp + 8, RAX);
    e_mov_r_imm64(T, RAX, 2); /* AF_INET */
    e_mov_mem16_r(T, base, disp, RAX);
    /* htons(port) */
    e_mov_r_r(T, RAX, port_reg); e_and_r_imm(T, RAX, 0xFF); e_shl_r_imm8(T, RAX, 8);
    e_mov_r_r(T, RDX, port_reg); e_shr_r_imm8(T, RDX, 8);   e_and_r_imm(T, RDX, 0xFF);
    e_or_r_r(T, RAX, RDX);
    e_mov_mem16_r(T, base, disp + 2, RAX);

    /* Resolve IPv4 into R10: NULL/"" -> any/loopback, "0.0.0.0" -> 0, "localhost" -> 127.0.0.1, else a.b.c.d */
    e_test_r_r(T, host_reg, host_reg);
    size_t host_nonnull = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, R10, for_bind ? 0ULL : 0x0100007FULL);
    size_t ip_done1 = e_jmp(T);
    here(c, host_nonnull);

    e_movzx_r_mem8(T, RAX, host_reg, 0);
    e_test_r_r(T, RAX, RAX);
    size_t host_nonempty = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, R10, for_bind ? 0ULL : 0x0100007FULL);
    size_t ip_done2 = e_jmp(T);
    here(c, host_nonempty);

    e_mov_r_r(T, RDI, host_reg);
    nc_load_cstr(c, RSI, "localhost");
    nc_call_rt(c, RT_STRCMP);
    e_test_r_r(T, RAX, RAX);
    size_t not_lh = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, R10, 0x0100007FULL);
    size_t ip_done3 = e_jmp(T);
    here(c, not_lh);

    /* Parse 4 dotted octets from host_reg into R10 */
    e_mov_r_r(T, R8, host_reg);
    e_xor_r_r(T, R10, R10);
    e_xor_r_r(T, RCX, RCX);
    size_t oct_loop = T->len;
    e_xor_r_r(T, R9, R9);
    size_t dig_loop = T->len;
    e_movzx_r_mem8(T, RAX, R8, 0);
    e_sub_r_imm(T, RAX, '0');
    e_cmp_r_imm(T, RAX, 9);
    size_t dig_done = e_jcc(T, CC_A);
    e_mov_r_imm64(T, RDX, 10);
    e_imul_r_r(T, R9, RDX);
    e_add_r_r(T, R9, RAX);
    e_add_r_imm(T, R8, 1);
    size_t dig_back = e_jmp(T); e_patch_rel32(T, dig_back, dig_loop);
    here(c, dig_done);
    e_and_r_imm(T, R9, 0xFF);
    e_shl_r_cl(T, R9);
    e_or_r_r(T, R10, R9);
    e_movzx_r_mem8(T, RAX, R8, 0);
    e_cmp_r_imm(T, RAX, '.');
    size_t oct_done = e_jcc(T, CC_NE);
    e_add_r_imm(T, R8, 1);
    e_add_r_imm(T, RCX, 8);
    e_cmp_r_imm(T, RCX, 32);
    size_t oct_back = e_jmp(T); e_patch_rel32(T, oct_back, oct_loop);
    here(c, oct_done);

    here(c, ip_done1);
    here(c, ip_done2);
    here(c, ip_done3);
    e_mov_mem32_r(T, base, disp + 4, R10);
}

/* rdi=host, rsi=port -> rax=server_fd (or -1) */
static void emit_tcp_listen(NCtx *c) {
    e_cmp_r_imm(T, RSI, 0);
    size_t p_lo = e_jcc(T, CC_L);
    e_cmp_r_imm(T, RSI, 65535);
    size_t p_ok = e_jcc(T, CC_LE);
    here(c, p_lo);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    e_ret(T);
    here(c, p_ok);

    e_push(T, RBP);
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14);
    e_mov_r_r(T, RBP, RSP);
    e_sub_r_imm(T, RSP, 48);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_r(T, R13, RSI);

    emit_fill_sockaddr_ipv4(c, R12, R13, RBP, -16, 1);

    /* socket(AF_INET=2, SOCK_STREAM=1, 0) */
    e_mov_r_imm64(T, RDI, 2);
    e_mov_r_imm64(T, RSI, 1);
    e_xor_r_r(T, RDX, RDX);
    e_mov_r_imm64(T, RAX, 41);
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t sock_ok = e_jcc(T, CC_NS);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    size_t ret_err1 = e_jmp(T);
    here(c, sock_ok);
    e_mov_r_r(T, R14, RAX); /* fd */

    /* setsockopt(fd, SOL_SOCKET=1, SO_REUSEADDR=2, &one, 4) */
    e_mov_r_imm64(T, RAX, 1);
    e_mov_mem32_r(T, RBP, -24, RAX);
    e_mov_r_r(T, RDI, R14);
    e_mov_r_imm64(T, RSI, 1);
    e_mov_r_imm64(T, RDX, 2);
    e_lea_r_mem(T, R10, RBP, -24);
    e_mov_r_imm64(T, R8, 4);
    e_mov_r_imm64(T, RAX, 54);
    e_syscall(T);

    /* bind(fd, &sa, 16) */
    e_mov_r_r(T, RDI, R14);
    e_lea_r_mem(T, RSI, RBP, -16);
    e_mov_r_imm64(T, RDX, 16);
    e_mov_r_imm64(T, RAX, 49);
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t bind_ok = e_jcc(T, CC_E);
    size_t close_and_fail = T->len;
    e_mov_r_r(T, RDI, R14);
    e_mov_r_imm64(T, RAX, 3);
    e_syscall(T);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    size_t ret_err2 = e_jmp(T);
    here(c, bind_ok);

    /* listen(fd, 128) */
    e_mov_r_r(T, RDI, R14);
    e_mov_r_imm64(T, RSI, 128);
    e_mov_r_imm64(T, RAX, 50);
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t listen_bad = e_jcc(T, CC_S);
    e_mov_r_r(T, RAX, R14);
    size_t done = e_jmp(T);
    here(c, listen_bad);
    size_t jmp_fail = e_jmp(T); e_patch_rel32(T, jmp_fail, close_and_fail);

    here(c, ret_err1);
    here(c, ret_err2);
    here(c, done);
    e_mov_r_r(T, RSP, RBP);
    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_pop(T, RBP);
    e_ret(T);
}

/* rdi=server_fd -> rax=client_fd (or -1) */
static void emit_tcp_accept(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t fd_ok = e_jcc(T, CC_NS);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    e_ret(T);
    here(c, fd_ok);

    e_mov_r_r(T, R8, RDI);
    size_t loop = T->len;
    e_mov_r_r(T, RDI, R8);
    e_xor_r_r(T, RSI, RSI);
    e_xor_r_r(T, RDX, RDX);
    e_mov_r_imm64(T, RAX, 43); /* sys_accept */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t ok = e_jcc(T, CC_NS);
    e_cmp_r_imm(T, RAX, -4); /* -EINTR */
    size_t retry = e_jcc(T, CC_E);
    e_patch_rel32(T, retry, loop);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    here(c, ok);
    e_ret(T);
}

/* rdi=host, rsi=port -> rax=client_fd (or -1) */
static void emit_tcp_connect(NCtx *c) {
    e_cmp_r_imm(T, RSI, 0);
    size_t p_lo = e_jcc(T, CC_LE);
    e_cmp_r_imm(T, RSI, 65535);
    size_t p_ok = e_jcc(T, CC_LE);
    here(c, p_lo);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    e_ret(T);
    here(c, p_ok);

    e_push(T, RBP);
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14);
    e_mov_r_r(T, RBP, RSP);
    e_sub_r_imm(T, RSP, 32);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_r(T, R13, RSI);

    emit_fill_sockaddr_ipv4(c, R12, R13, RBP, -16, 0);

    e_mov_r_imm64(T, RDI, 2);
    e_mov_r_imm64(T, RSI, 1);
    e_xor_r_r(T, RDX, RDX);
    e_mov_r_imm64(T, RAX, 41);
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t sock_ok = e_jcc(T, CC_NS);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    size_t err1 = e_jmp(T);
    here(c, sock_ok);
    e_mov_r_r(T, R14, RAX);

    size_t loop = T->len;
    e_mov_r_r(T, RDI, R14);
    e_lea_r_mem(T, RSI, RBP, -16);
    e_mov_r_imm64(T, RDX, 16);
    e_mov_r_imm64(T, RAX, 42); /* sys_connect */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t conn_ok = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, -4);
    size_t retry = e_jcc(T, CC_E);
    e_patch_rel32(T, retry, loop);
    e_mov_r_r(T, RDI, R14);
    e_mov_r_imm64(T, RAX, 3);
    e_syscall(T);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    size_t err2 = e_jmp(T);

    here(c, conn_ok);
    e_mov_r_r(T, RAX, R14);
    here(c, err1);
    here(c, err2);
    e_mov_r_r(T, RSP, RBP);
    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_pop(T, RBP);
    e_ret(T);
}

/* rdi=fd, rsi=max_bytes -> rax=str_ptr */
static void emit_tcp_read(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t bad_fd = e_jcc(T, CC_S);
    e_cmp_r_imm(T, RSI, 0);
    size_t bad_sz = e_jcc(T, CC_LE);
    size_t args_ok = e_jmp(T);
    here(c, bad_fd);
    here(c, bad_sz);
    nc_load_cstr(c, RAX, "");
    e_ret(T);

    here(c, args_ok);
    e_push(T, R12); e_push(T, R13); e_push(T, R14);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_r(T, R13, RSI);
    e_mov_r_imm64(T, RAX, 16 * 1024 * 1024);
    e_cmp_r_r(T, R13, RAX);
    size_t no_clamp = e_jcc(T, CC_LE);
    e_mov_r_r(T, R13, RAX);
    here(c, no_clamp);

    e_mov_r_r(T, RDI, R13);
    e_add_r_imm(T, RDI, 1);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R14, RAX);

    size_t loop = T->len;
    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, R14);
    e_mov_r_r(T, RDX, R13);
    e_xor_r_r(T, R10, R10);
    e_xor_r_r(T, R8, R8);
    e_xor_r_r(T, R9, R9);
    e_mov_r_imm64(T, RAX, 45); /* sys_recvfrom */
    e_syscall(T);
    e_cmp_r_imm(T, RAX, -4);
    size_t retry = e_jcc(T, CC_E);
    e_patch_rel32(T, retry, loop);

    e_test_r_r(T, RAX, RAX);
    size_t got_data = e_jcc(T, CC_G);
    nc_load_cstr(c, RAX, "");
    size_t done = e_jmp(T);

    here(c, got_data);
    e_mov_r_r(T, RCX, R14);
    e_add_r_r(T, RCX, RAX);
    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, RCX, 0, RDX);
    e_mov_r_r(T, RAX, R14);

    here(c, done);
    e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* rdi=fd, rsi=str_ptr -> rax=bytes_written (or -1) */
static void emit_tcp_write(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t fd_ok = e_jcc(T, CC_NS);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    e_ret(T);
    here(c, fd_ok);

    e_test_r_r(T, RSI, RSI);
    size_t ptr_ok = e_jcc(T, CC_NE);
    e_xor_r_r(T, RAX, RAX);
    e_ret(T);
    here(c, ptr_ok);

    e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, R12, RDI);
    e_mov_r_r(T, R13, RSI);
    e_mov_r_r(T, RDI, R13);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, R14, RAX); /* total */
    e_xor_r_r(T, R15, R15); /* sent */

    size_t loop = T->len;
    e_cmp_r_r(T, R15, R14);
    size_t done_ok = e_jcc(T, CC_GE);
    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, R13); e_add_r_r(T, RSI, R15);
    e_mov_r_r(T, RDX, R14); e_sub_r_r(T, RDX, R15);
    e_mov_r_imm64(T, R10, 0x4000); /* MSG_NOSIGNAL */
    e_xor_r_r(T, R8, R8);
    e_xor_r_r(T, R9, R9);
    e_mov_r_imm64(T, RAX, 44); /* sys_sendto */
    e_syscall(T);
    e_cmp_r_imm(T, RAX, -4);
    size_t retry = e_jcc(T, CC_E);
    e_patch_rel32(T, retry, loop);
    e_test_r_r(T, RAX, RAX);
    size_t bad = e_jcc(T, CC_LE);
    e_add_r_r(T, R15, RAX);
    size_t next = e_jmp(T); e_patch_rel32(T, next, loop);

    here(c, bad);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    size_t ret_done = e_jmp(T);

    here(c, done_ok);
    e_mov_r_r(T, RAX, R15);
    here(c, ret_done);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12);
    e_ret(T);
}

/* rdi=fd -> rax=0/1 */
static void emit_tcp_close(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t fd_ok = e_jcc(T, CC_NS);
    e_xor_r_r(T, RAX, RAX);
    e_ret(T);
    here(c, fd_ok);
    e_mov_r_imm64(T, RAX, 3); /* sys_close */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    e_setcc(T, CC_E, RAX);
    e_movzx_r_r8(T, RAX, RAX);
    e_ret(T);
}

/* rdi=fd -> rax=port or -1 */
static void emit_tcp_port(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t fd_ok = e_jcc(T, CC_NS);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    e_ret(T);
    here(c, fd_ok);

    e_sub_r_imm(T, RSP, 32);
    e_mov_r_imm64(T, RAX, 16);
    e_mov_mem32_r(T, RSP, 16, RAX);
    e_mov_r_r(T, RSI, RSP);
    e_lea_r_mem(T, RDX, RSP, 16);
    e_mov_r_imm64(T, RAX, 51); /* sys_getsockname */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t gs_ok = e_jcc(T, CC_E);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    size_t done = e_jmp(T);

    here(c, gs_ok);
    e_movzx_r_mem16(T, RAX, RSP, 2);
    e_mov_r_r(T, RDX, RAX);
    e_and_r_imm(T, RAX, 0xFF);
    e_shl_r_imm8(T, RAX, 8);
    e_shr_r_imm8(T, RDX, 8);
    e_and_r_imm(T, RDX, 0xFF);
    e_or_r_r(T, RAX, RDX);

    here(c, done);
    e_add_r_imm(T, RSP, 32);
    e_ret(T);
}

/* rdi=fd -> rax="a.b.c.d:port" or "" */
static void emit_tcp_peer(NCtx *c) {
    e_test_r_r(T, RDI, RDI);
    size_t fd_ok = e_jcc(T, CC_NS);
    nc_load_cstr(c, RAX, "");
    e_ret(T);
    here(c, fd_ok);

    e_push(T, RBP);
    e_push(T, R12); e_push(T, R13);
    e_mov_r_r(T, RBP, RSP);
    e_sub_r_imm(T, RSP, 32);
    e_mov_r_imm64(T, RAX, 16);
    e_mov_mem32_r(T, RBP, -24, RAX);
    e_lea_r_mem(T, RSI, RBP, -16);
    e_lea_r_mem(T, RDX, RBP, -24);
    e_mov_r_imm64(T, RAX, 52); /* sys_getpeername */
    e_syscall(T);
    e_test_r_r(T, RAX, RAX);
    size_t gp_ok = e_jcc(T, CC_E);
    nc_load_cstr(c, RAX, "");
    size_t done = e_jmp(T);

    here(c, gp_ok);
    nc_load_cstr(c, R12, "");
    for (int i = 0; i < 4; i++) {
        e_movzx_r_mem8(T, RDI, RBP, -12 + i);
        nc_call_rt(c, RT_I2S);
        e_mov_r_r(T, RSI, RAX);
        e_mov_r_r(T, RDI, R12);
        nc_call_rt(c, RT_CONCAT);
        e_mov_r_r(T, R12, RAX);
        if (i < 3) {
            e_mov_r_r(T, RDI, R12);
            nc_load_cstr(c, RSI, ".");
            nc_call_rt(c, RT_CONCAT);
            e_mov_r_r(T, R12, RAX);
        }
    }
    e_mov_r_r(T, RDI, R12);
    nc_load_cstr(c, RSI, ":");
    nc_call_rt(c, RT_CONCAT);
    e_mov_r_r(T, R12, RAX);
    e_movzx_r_mem16(T, RAX, RBP, -14);
    e_mov_r_r(T, RDX, RAX);
    e_and_r_imm(T, RAX, 0xFF); e_shl_r_imm8(T, RAX, 8);
    e_shr_r_imm8(T, RDX, 8); e_and_r_imm(T, RDX, 0xFF);
    e_or_r_r(T, RAX, RDX);
    e_mov_r_r(T, RDI, RAX);
    nc_call_rt(c, RT_I2S);
    e_mov_r_r(T, RSI, RAX);
    e_mov_r_r(T, RDI, R12);
    nc_call_rt(c, RT_CONCAT);

    here(c, done);
    e_mov_r_r(T, RSP, RBP);
    e_pop(T, R13); e_pop(T, R12);
    e_pop(T, RBP);
    e_ret(T);
}

/* -> rax = epoch milliseconds */
static void emit_time_ms(NCtx *c) {
    e_sub_r_imm(T, RSP, 32);
    e_xor_r_r(T, RDI, RDI); /* CLOCK_REALTIME = 0 */
    e_mov_r_r(T, RSI, RSP);
    e_mov_r_imm64(T, RAX, 228); /* sys_clock_gettime */
    e_syscall(T);
    e_mov_r_mem(T, RAX, RSP, 0); /* tv_sec */
    e_mov_r_imm64(T, RDX, 1000);
    e_imul_r_r(T, RAX, RDX);
    e_mov_r_r(T, R8, RAX);
    e_mov_r_mem(T, RAX, RSP, 8); /* tv_nsec */
    e_xor_r_r(T, RDX, RDX);
    e_mov_r_imm64(T, RCX, 1000000);
    e_div_r(T, RCX);
    e_add_r_r(T, RAX, R8);
    e_add_r_imm(T, RSP, 32);
    e_ret(T);
}

/* rdi = ms -> rax = 0 */
static void emit_sleep_ms(NCtx *c) {
    e_cmp_r_imm(T, RDI, 0);
    size_t pos = e_jcc(T, CC_G);
    e_xor_r_r(T, RAX, RAX);
    e_ret(T);
    here(c, pos);
    e_sub_r_imm(T, RSP, 32);
    e_mov_r_r(T, RAX, RDI);
    e_xor_r_r(T, RDX, RDX);
    e_mov_r_imm64(T, RCX, 1000);
    e_div_r(T, RCX);
    e_mov_mem_r(T, RSP, 0, RAX); /* tv_sec */
    e_mov_r_imm64(T, RCX, 1000000);
    e_imul_r_r(T, RDX, RCX);
    e_mov_mem_r(T, RSP, 8, RDX); /* tv_nsec */
    size_t loop = T->len;
    e_mov_r_r(T, RDI, RSP);
    e_mov_r_r(T, RSI, RSP);
    e_mov_r_imm64(T, RAX, 35); /* sys_nanosleep */
    e_syscall(T);
    e_cmp_r_imm(T, RAX, -4);
    size_t retry = e_jcc(T, CC_E);
    e_patch_rel32(T, retry, loop);
    e_xor_r_r(T, RAX, RAX);
    e_add_r_imm(T, RSP, 32);
    e_ret(T);
}

/* Helper: load HTTP status reason string into RAX for status in RDI */
static void emit_http_status_reason_inline(NCtx *c, int st_reg) {
    static const struct { int code; const char *msg; } reasons[] = {
        {200, "OK"}, {201, "Created"}, {202, "Accepted"}, {204, "No Content"},
        {301, "Moved Permanently"}, {302, "Found"}, {304, "Not Modified"},
        {400, "Bad Request"}, {401, "Unauthorized"}, {403, "Forbidden"},
        {404, "Not Found"}, {405, "Method Not Allowed"}, {500, "Internal Server Error"},
        {0, NULL}
    };
    size_t hits[16];
    int nhits = 0;
    for (int i = 0; reasons[i].msg; i++) {
        e_cmp_r_imm(T, st_reg, reasons[i].code);
        size_t miss = e_jcc(T, CC_NE);
        nc_load_cstr(c, RAX, reasons[i].msg);
        hits[nhits++] = e_jmp(T);
        here(c, miss);
    }
    nc_load_cstr(c, RAX, "OK");
    e_cmp_r_imm(T, st_reg, 300);
    size_t ok_range = e_jcc(T, CC_L);
    nc_load_cstr(c, RAX, "Error");
    here(c, ok_range);
    for (int i = 0; i < nhits; i++) here(c, hits[i]);
}

/* rdi=fd, rsi=status, rdx=content_type, rcx=body -> rax=bytes_written (or -1) */
static void emit_http_send_resp(NCtx *c) {
    e_push(T, RBP);
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, RBP, RSP);
    e_sub_r_imm(T, RSP, 32);

    e_test_r_r(T, RDI, RDI);
    size_t fd_ok = e_jcc(T, CC_NS);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    size_t err_early = e_jmp(T);
    here(c, fd_ok);

    e_mov_mem_r(T, RBP, -8, RDI);   /* fd */
    e_mov_mem_r(T, RBP, -16, RSI);  /* status */
    e_test_r_r(T, RDX, RDX);
    size_t has_ct = e_jcc(T, CC_NE);
    nc_load_cstr(c, RDX, "text/plain; charset=utf-8");
    here(c, has_ct);
    e_mov_mem_r(T, RBP, -24, RDX);  /* ctype */
    e_test_r_r(T, RCX, RCX);
    size_t has_bd = e_jcc(T, CC_NE);
    nc_load_cstr(c, RCX, "");
    here(c, has_bd);
    e_mov_r_r(T, R15, RCX);         /* body */

    /* Build "HTTP/1.1 <st> <reason>\r\nContent-Type: <ct>\r\nContent-Length: <len>\r\nConnection: close\r\n\r\n" */
    nc_load_cstr(c, R12, "HTTP/1.1 ");
    e_mov_r_mem(T, RDI, RBP, -16);
    nc_call_rt(c, RT_I2S);
    e_mov_r_r(T, RSI, RAX); e_mov_r_r(T, RDI, R12); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, " "); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_mem(T, RDI, RBP, -16);
    emit_http_status_reason_inline(c, RDI);
    e_mov_r_r(T, RSI, RAX); e_mov_r_r(T, RDI, R12); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "\r\nContent-Type: "); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); e_mov_r_mem(T, RSI, RBP, -24); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "\r\nContent-Length: "); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R15); nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, R14, RAX); /* body_len */
    e_mov_r_r(T, RDI, R14); nc_call_rt(c, RT_I2S);
    e_mov_r_r(T, RSI, RAX); e_mov_r_r(T, RDI, R12); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "\r\nConnection: close\r\n\r\n"); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);

    e_mov_r_mem(T, RDI, RBP, -8);
    e_mov_r_r(T, RSI, R12);
    nc_call_rt(c, RT_TCP_WRITE);
    e_test_r_r(T, RAX, RAX);
    size_t w1_err = e_jcc(T, CC_S);
    e_mov_r_r(T, R13, RAX); /* w1 */

    e_test_r_r(T, R14, R14);
    size_t no_body = e_jcc(T, CC_E);
    e_mov_r_mem(T, RDI, RBP, -8);
    e_mov_r_r(T, RSI, R15);
    nc_call_rt(c, RT_TCP_WRITE);
    e_test_r_r(T, RAX, RAX);
    size_t w2_err = e_jcc(T, CC_S);
    e_add_r_r(T, R13, RAX);
    here(c, no_body);
    e_mov_r_r(T, RAX, R13);
    size_t done = e_jmp(T);

    here(c, w1_err);
    here(c, w2_err);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    here(c, err_early);
    here(c, done);
    e_mov_r_r(T, RSP, RBP);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_pop(T, RBP);
    e_ret(T);
}

/* rdi=fd, rsi=status, rdx=headers_obj, rcx=body -> rax=bytes_written (or -1) */
static void emit_http_respond(NCtx *c) {
    e_push(T, RBP);
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, RBP, RSP);
    e_sub_r_imm(T, RSP, 48);

    e_test_r_r(T, RDI, RDI);
    size_t fd_ok = e_jcc(T, CC_NS);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    size_t err_early = e_jmp(T);
    here(c, fd_ok);

    e_mov_mem_r(T, RBP, -8, RDI);   /* fd */
    e_mov_mem_r(T, RBP, -16, RSI);  /* status */
    e_mov_mem_r(T, RBP, -24, RDX);  /* headers_obj */
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RBP, -32, RAX);  /* has_cl = 0 */
    e_mov_mem_r(T, RBP, -40, RAX);  /* has_conn = 0 */
    e_test_r_r(T, RCX, RCX);
    size_t has_bd = e_jcc(T, CC_NE);
    nc_load_cstr(c, RCX, "");
    here(c, has_bd);
    e_mov_r_r(T, R15, RCX);         /* body */

    nc_load_cstr(c, R12, "HTTP/1.1 ");
    e_mov_r_mem(T, RDI, RBP, -16);
    nc_call_rt(c, RT_I2S);
    e_mov_r_r(T, RSI, RAX); e_mov_r_r(T, RDI, R12); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, " "); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_mem(T, RDI, RBP, -16);
    emit_http_status_reason_inline(c, RDI);
    e_mov_r_r(T, RSI, RAX); e_mov_r_r(T, RDI, R12); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "\r\n"); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);

    /* Iterate headers_obj slots */
    e_mov_r_mem(T, R13, RBP, -24);
    e_test_r_r(T, R13, R13);
    size_t no_hdrs = e_jcc(T, CC_E);
    e_xor_r_r(T, RBX, RBX); /* index */
    size_t h_loop = T->len;
    e_mov_r_mem(T, RAX, R13, OBJ_COUNT);
    e_cmp_r_r(T, RBX, RAX);
    size_t h_done = e_jcc(T, CC_GE);
    e_mov_r_mem(T, R14, R13, OBJ_SLOTS);
    e_imul_r_r_imm(T, RAX, RBX, SLOT_SIZE);
    e_add_r_r(T, R14, RAX); /* slot ptr */
    e_mov_r_mem(T, RDI, R14, SLOT_KEY);
    e_test_r_r(T, RDI, RDI);
    size_t skip_null_key = e_jcc(T, CC_E);
    e_xor_r_r(T, RSI, RSI);
    nc_call_rt(c, RT_STRCASE);
    e_push(T, RAX); /* lower key */
    e_mov_r_r(T, RDI, RAX); nc_load_cstr(c, RSI, "content-length"); nc_call_rt(c, RT_STRCMP);
    e_test_r_r(T, RAX, RAX);
    size_t not_cl_hdr = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, RAX, 1);
    e_mov_mem_r(T, RBP, -32, RAX);
    here(c, not_cl_hdr);
    e_pop(T, RDI); /* lower key */
    nc_load_cstr(c, RSI, "connection"); nc_call_rt(c, RT_STRCMP);
    e_test_r_r(T, RAX, RAX);
    size_t not_conn_hdr = e_jcc(T, CC_NE);
    e_mov_r_imm64(T, RAX, 1);
    e_mov_mem_r(T, RBP, -40, RAX);
    here(c, not_conn_hdr);

    e_mov_r_mem(T, RSI, R14, SLOT_KEY);
    e_mov_r_r(T, RDI, R12); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, ": "); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_mem(T, RDI, R14, SLOT_VAL);
    e_mov_r_mem(T, RSI, R14, SLOT_KIND);
    nc_call_rt(c, RT_VAL_STR);
    e_mov_r_r(T, RSI, RAX); e_mov_r_r(T, RDI, R12); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "\r\n"); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    here(c, skip_null_key);
    e_add_r_imm(T, RBX, 1);
    size_t h_back = e_jmp(T); e_patch_rel32(T, h_back, h_loop);
    here(c, h_done);
    here(c, no_hdrs);

    e_mov_r_r(T, R14, R15); /* body */
    e_mov_r_r(T, RDI, R14); nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, RBX, RAX); /* body_len */

    e_mov_r_mem(T, RAX, RBP, -32);
    e_test_r_r(T, RAX, RAX);
    size_t skip_cl = e_jcc(T, CC_NE);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "Content-Length: "); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, RBX); nc_call_rt(c, RT_I2S);
    e_mov_r_r(T, RSI, RAX); e_mov_r_r(T, RDI, R12); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "\r\n"); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    here(c, skip_cl);

    e_mov_r_mem(T, RAX, RBP, -40);
    e_test_r_r(T, RAX, RAX);
    size_t skip_conn = e_jcc(T, CC_NE);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "Connection: close\r\n"); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);
    here(c, skip_conn);

    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "\r\n"); nc_call_rt(c, RT_CONCAT); e_mov_r_r(T, R12, RAX);

    e_mov_r_mem(T, RDI, RBP, -8);
    e_mov_r_r(T, RSI, R12);
    nc_call_rt(c, RT_TCP_WRITE);
    e_test_r_r(T, RAX, RAX);
    size_t w1_err = e_jcc(T, CC_S);
    e_mov_r_r(T, R13, RAX);
    e_test_r_r(T, RBX, RBX);
    size_t no_body = e_jcc(T, CC_E);
    e_mov_r_mem(T, RDI, RBP, -8);
    e_mov_r_r(T, RSI, R14);
    nc_call_rt(c, RT_TCP_WRITE);
    e_test_r_r(T, RAX, RAX);
    size_t w2_err = e_jcc(T, CC_S);
    e_add_r_r(T, R13, RAX);
    here(c, no_body);
    e_mov_r_r(T, RAX, R13);
    size_t done = e_jmp(T);

    here(c, w1_err);
    here(c, w2_err);
    e_mov_r_imm64(T, RAX, (uint64_t)(int64_t)-1);
    here(c, err_early);
    here(c, done);
    e_mov_r_r(T, RSP, RBP);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_pop(T, RBP);
    e_ret(T);
}

/* rdi=fd -> rax=SubObject* {method, path, raw_path, query, version, headers, body} or 0 */
static void emit_http_read_req(NCtx *c) {
    e_push(T, RBP);
    e_push(T, RBX); e_push(T, R12); e_push(T, R13); e_push(T, R14); e_push(T, R15);
    e_mov_r_r(T, RBP, RSP);
    e_sub_r_imm(T, RSP, 112);

    e_test_r_r(T, RDI, RDI);
    size_t fd_ok = e_jcc(T, CC_NS);
    e_xor_r_r(T, RAX, RAX);
    size_t fail_early = e_jmp(T);
    here(c, fd_ok);

    e_mov_mem_r(T, RBP, -8, RDI);  /* fd */
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RBP, -40, RAX); /* content_len = 0 */

    /* Growable buffer: RBX=cap, R14=buf, R15=len */
    e_mov_r_imm64(T, RBX, 8192);
    e_mov_r_r(T, RDI, RBX);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R14, RAX);
    e_xor_r_r(T, R15, R15);
    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, R14, 0, RDX);

    size_t rd_loop = T->len;
    e_mov_r_r(T, RAX, R15); e_add_r_imm(T, RAX, 2048);
    e_cmp_r_r(T, RAX, RBX);
    size_t rd_room = e_jcc(T, CC_B);
    e_mov_r_imm64(T, RAX, 65536);
    e_cmp_r_r(T, RBX, RAX);
    size_t cap_ok = e_jcc(T, CC_B);
    e_xor_r_r(T, RAX, RAX);
    size_t fail_hdr1 = e_jmp(T);
    here(c, cap_ok);
    e_shl_r_imm8(T, RBX, 1);
    e_mov_r_r(T, RDI, RBX); nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R12, RAX);
    e_mov_r_r(T, RDI, R12); e_mov_r_r(T, RSI, R14); e_mov_r_r(T, RDX, R15);
    nc_call_rt(c, RT_MEMCPY);
    e_mov_r_r(T, R14, R12);
    here(c, rd_room);

    size_t recv_retry = T->len;
    e_mov_r_mem(T, RDI, RBP, -8);
    e_mov_r_r(T, RSI, R14); e_add_r_r(T, RSI, R15);
    e_mov_r_r(T, RDX, RBX); e_sub_r_r(T, RDX, R15); e_sub_r_imm(T, RDX, 1);
    e_xor_r_r(T, R10, R10); e_xor_r_r(T, R8, R8); e_xor_r_r(T, R9, R9);
    e_mov_r_imm64(T, RAX, 45); /* sys_recvfrom */
    e_syscall(T);
    e_cmp_r_imm(T, RAX, -4);
    size_t do_retry = e_jcc(T, CC_E); e_patch_rel32(T, do_retry, recv_retry);
    e_test_r_r(T, RAX, RAX);
    size_t rd_eof = e_jcc(T, CC_LE);
    e_add_r_r(T, R15, RAX);
    e_mov_r_r(T, RAX, R14); e_add_r_r(T, RAX, R15);
    e_xor_r_r(T, RDX, RDX); e_mov_mem8_r(T, RAX, 0, RDX);

    /* Check for "\r\n\r\n" */
    e_mov_r_r(T, RDI, R14); nc_load_cstr(c, RSI, "\r\n\r\n"); e_xor_r_r(T, RDX, RDX);
    nc_call_rt(c, RT_FIND);
    e_cmp_r_imm(T, RAX, 0);
    size_t no_crlf = e_jcc(T, CC_L);
    e_mov_mem_r(T, RBP, -16, RAX); /* hdr_end */
    e_add_r_imm(T, RAX, 4);
    e_mov_mem_r(T, RBP, -24, RAX); /* body_off */
    e_mov_r_imm64(T, RAX, 2);
    e_mov_mem_r(T, RBP, -104, RAX); /* line_sep = 2 */
    size_t found_hdr = e_jmp(T);
    here(c, no_crlf);

    /* Fallback check for "\n\n" */
    e_mov_r_r(T, RDI, R14); nc_load_cstr(c, RSI, "\n\n"); e_xor_r_r(T, RDX, RDX);
    nc_call_rt(c, RT_FIND);
    e_cmp_r_imm(T, RAX, 0);
    size_t no_lf = e_jcc(T, CC_L);
    e_mov_mem_r(T, RBP, -16, RAX);
    e_add_r_imm(T, RAX, 2);
    e_mov_mem_r(T, RBP, -24, RAX);
    e_mov_r_imm64(T, RAX, 1);
    e_mov_mem_r(T, RBP, -104, RAX); /* line_sep = 1 */
    size_t found_hdr2 = e_jmp(T);
    here(c, no_lf);
    size_t rd_again = e_jmp(T); e_patch_rel32(T, rd_again, rd_loop);

    here(c, rd_eof);
    e_xor_r_r(T, RAX, RAX);
    size_t fail_eof = e_jmp(T);

    here(c, found_hdr);
    here(c, found_hdr2);
    /* NUL-terminate buf at hdr_end so RT_FIND stays inside headers */
    e_mov_r_mem(T, RAX, RBP, -16);
    e_add_r_r(T, RAX, R14);
    e_xor_r_r(T, RDX, RDX);
    e_mov_mem8_r(T, RAX, 0, RDX);

    /* Find first '\n' (handles \r\n, \n, and mixed line endings) */
    e_mov_r_r(T, RDI, R14);
    nc_load_cstr(c, RSI, "\n");
    e_xor_r_r(T, RDX, RDX);
    nc_call_rt(c, RT_FIND);
    e_cmp_r_imm(T, RAX, 0);
    size_t has_le = e_jcc(T, CC_GE);
    e_mov_r_mem(T, RAX, RBP, -16); /* hdr_end */
    e_mov_mem_r(T, RBP, -96, RAX); /* cur = hdr_end */
    e_mov_mem_r(T, RBP, -32, RAX); /* line_trim = hdr_end */
    size_t le_done = e_jmp(T);
    here(c, has_le);
    e_mov_r_r(T, RDX, RAX);
    e_add_r_imm(T, RDX, 1);
    e_mov_mem_r(T, RBP, -96, RDX); /* cur = line_end + 1 */
    e_test_r_r(T, RAX, RAX);
    size_t no_cr1 = e_jcc(T, CC_E);
    e_mov_r_r(T, RCX, R14); e_add_r_r(T, RCX, RAX);
    e_movzx_r_mem8(T, RDX, RCX, -1);
    e_cmp_r_imm(T, RDX, '\r');
    size_t no_cr2 = e_jcc(T, CC_NE);
    e_sub_r_imm(T, RAX, 1);
    here(c, no_cr1);
    here(c, no_cr2);
    e_mov_mem_r(T, RBP, -32, RAX); /* line_trim */
    here(c, le_done);

    /* sp1 = find(buf, " ", 0) */
    e_mov_r_r(T, RDI, R14); nc_load_cstr(c, RSI, " "); e_xor_r_r(T, RDX, RDX);
    nc_call_rt(c, RT_FIND);
    e_cmp_r_imm(T, RAX, 0);
    size_t sp1_ok = e_jcc(T, CC_GE);
    e_xor_r_r(T, RAX, RAX);
    size_t fail_bad_req = e_jmp(T);
    here(c, sp1_ok);
    e_mov_r_mem(T, RCX, RBP, -32);
    e_cmp_r_r(T, RAX, RCX);
    size_t sp1_in_line = e_jcc(T, CC_L);
    e_xor_r_r(T, RAX, RAX);
    size_t fail_bad_req2 = e_jmp(T);
    here(c, sp1_in_line);
    e_mov_r_r(T, R12, RAX); /* sp1 */

    /* method = substr(buf, 0, sp1) */
    e_mov_r_r(T, RDI, R14); e_xor_r_r(T, RSI, RSI); e_mov_r_r(T, RDX, R12);
    nc_call_rt(c, RT_SUBSTR);
    e_mov_mem_r(T, RBP, -56, RAX);

    /* Skip extra spaces after sp1 */
    e_add_r_imm(T, R12, 1); /* target_start */
    e_mov_r_mem(T, RCX, RBP, -32);
    size_t skip_sp_loop = T->len;
    e_cmp_r_r(T, R12, RCX);
    size_t skip_sp_done = e_jcc(T, CC_GE);
    e_mov_r_r(T, RAX, R14); e_add_r_r(T, RAX, R12);
    e_movzx_r_mem8(T, RDX, RAX, 0);
    e_cmp_r_imm(T, RDX, ' ');
    size_t skip_sp_done2 = e_jcc(T, CC_NE);
    e_add_r_imm(T, R12, 1);
    size_t skip_sp_back = e_jmp(T); e_patch_rel32(T, skip_sp_back, skip_sp_loop);
    here(c, skip_sp_done);
    here(c, skip_sp_done2);

    /* sp2 = find(buf, " ", target_start) */
    e_mov_r_r(T, RDI, R14); nc_load_cstr(c, RSI, " "); e_mov_r_r(T, RDX, R12);
    nc_call_rt(c, RT_FIND);
    e_cmp_r_imm(T, RAX, 0);
    size_t sp2_miss = e_jcc(T, CC_L);
    e_mov_r_mem(T, RCX, RBP, -32);
    e_cmp_r_r(T, RAX, RCX);
    size_t sp2_past = e_jcc(T, CC_GE);
    e_mov_r_r(T, R13, RAX); /* sp2 */
    e_mov_r_r(T, RDI, R14); e_mov_r_r(T, RSI, R12); e_mov_r_r(T, RDX, R13);
    nc_call_rt(c, RT_SUBSTR);
    e_mov_mem_r(T, RBP, -64, RAX); /* raw_path */
    e_mov_r_r(T, RDI, R14); e_mov_r_r(T, RSI, R13); e_add_r_imm(T, RSI, 1);
    e_mov_r_mem(T, RDX, RBP, -32);
    nc_call_rt(c, RT_SUBSTR);
    e_mov_r_r(T, RDI, RAX); nc_call_rt(c, RT_TRIM);
    e_mov_mem_r(T, RBP, -88, RAX); /* version */
    size_t tgt_done = e_jmp(T);

    here(c, sp2_miss);
    here(c, sp2_past);
    e_mov_r_r(T, RDI, R14); e_mov_r_r(T, RSI, R12); e_mov_r_mem(T, RDX, RBP, -32);
    nc_call_rt(c, RT_SUBSTR);
    e_mov_mem_r(T, RBP, -64, RAX);
    nc_load_cstr(c, RAX, "HTTP/1.1");
    e_mov_mem_r(T, RBP, -88, RAX);
    here(c, tgt_done);

    /* Split raw_path at '?' into path and query */
    e_mov_r_mem(T, R12, RBP, -64);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "?"); e_xor_r_r(T, RDX, RDX);
    nc_call_rt(c, RT_FIND);
    e_cmp_r_imm(T, RAX, 0);
    size_t no_q = e_jcc(T, CC_L);
    e_mov_r_r(T, R13, RAX); /* qpos */
    e_mov_r_r(T, RDI, R12); e_xor_r_r(T, RSI, RSI); e_mov_r_r(T, RDX, R13);
    nc_call_rt(c, RT_SUBSTR);
    e_mov_mem_r(T, RBP, -72, RAX); /* path */
    e_mov_r_r(T, RDI, R12); nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, RDX, RAX);
    e_mov_r_r(T, RDI, R12); e_mov_r_r(T, RSI, R13); e_add_r_imm(T, RSI, 1);
    nc_call_rt(c, RT_SUBSTR);
    e_mov_mem_r(T, RBP, -80, RAX); /* query */
    size_t q_done = e_jmp(T);
    here(c, no_q);
    e_mov_mem_r(T, RBP, -72, R12);
    nc_load_cstr(c, RAX, "");
    e_mov_mem_r(T, RBP, -80, RAX);
    here(c, q_done);

    /* Create headers object */
    e_mov_r_imm64(T, RDI, 8);
    nc_call_rt(c, RT_OBJ_NEW);
    e_mov_mem_r(T, RBP, -48, RAX); /* headers_obj */

    /* Header parse loop: cur already set to line_end + 1 */
    size_t h_loop = T->len;
    e_mov_r_mem(T, R12, RBP, -96);
    e_mov_r_mem(T, RAX, RBP, -16); /* hdr_end */
    e_cmp_r_r(T, R12, RAX);
    size_t h_done = e_jcc(T, CC_GE);

    e_mov_r_r(T, RDI, R14);
    nc_load_cstr(c, RSI, "\n");
    e_mov_r_r(T, RDX, R12);
    nc_call_rt(c, RT_FIND);
    e_cmp_r_imm(T, RAX, 0);
    size_t has_nl = e_jcc(T, CC_GE);
    e_mov_r_mem(T, RAX, RBP, -16);
    e_mov_mem_r(T, RBP, -104, RAX); /* next_cur = hdr_end */
    size_t nl_done = e_jmp(T);
    here(c, has_nl);
    e_mov_r_r(T, RDX, RAX);
    e_add_r_imm(T, RDX, 1);
    e_mov_mem_r(T, RBP, -104, RDX); /* next_cur = nl + 1 */
    here(c, nl_done);
    e_mov_r_r(T, R13, RAX); /* nl */

    /* Find ':' in [R12, R13) */
    e_mov_r_r(T, RDI, R14); nc_load_cstr(c, RSI, ":"); e_mov_r_r(T, RDX, R12);
    nc_call_rt(c, RT_FIND);
    e_cmp_r_imm(T, RAX, 0);
    size_t col_miss = e_jcc(T, CC_L);
    e_cmp_r_r(T, RAX, R13);
    size_t col_past = e_jcc(T, CC_GE);

    e_push(T, RAX); /* save col */
    e_mov_r_r(T, RDI, R14); e_mov_r_r(T, RSI, R12); e_mov_r_r(T, RDX, RAX);
    nc_call_rt(c, RT_SUBSTR);
    e_mov_r_r(T, RDI, RAX); nc_call_rt(c, RT_TRIM);
    e_mov_r_r(T, RDI, RAX); e_xor_r_r(T, RSI, RSI); nc_call_rt(c, RT_STRCASE);
    e_mov_r_r(T, R12, RAX); /* lower key */
    e_pop(T, RAX); /* col */
    e_mov_r_r(T, RDI, R14); e_mov_r_r(T, RSI, RAX); e_add_r_imm(T, RSI, 1); e_mov_r_r(T, RDX, R13);
    nc_call_rt(c, RT_SUBSTR);
    e_mov_r_r(T, RDI, RAX); nc_call_rt(c, RT_TRIM);
    e_push(T, RAX); /* save val */

    e_mov_r_mem(T, RDI, RBP, -48);
    e_mov_r_r(T, RSI, R12);
    e_mov_r_r(T, RDX, RAX);
    e_mov_r_imm64(T, RCX, VK_STRING);
    nc_call_rt(c, RT_OBJ_SET);

    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "content-length");
    nc_call_rt(c, RT_STRCMP);
    e_pop(T, RDI); /* val */
    e_test_r_r(T, RAX, RAX);
    size_t not_cl = e_jcc(T, CC_NE);
    nc_call_rt(c, RT_STRTOL);
    e_cmp_r_imm(T, RAX, 0);
    size_t cl_pos = e_jcc(T, CC_GE);
    e_xor_r_r(T, RAX, RAX);
    here(c, cl_pos);
    e_mov_r_imm64(T, RCX, 16 * 1024 * 1024);
    e_cmp_r_r(T, RAX, RCX);
    size_t cl_ok = e_jcc(T, CC_LE);
    e_mov_r_r(T, RAX, RCX);
    here(c, cl_ok);
    e_mov_mem_r(T, RBP, -40, RAX);
    here(c, not_cl);

    here(c, col_miss);
    here(c, col_past);
    e_mov_r_mem(T, RAX, RBP, -104); /* next_cur */
    e_mov_mem_r(T, RBP, -96, RAX);
    size_t h_back = e_jmp(T); e_patch_rel32(T, h_back, h_loop);
    here(c, h_done);

    /* Read remaining body bytes up to body_off + content_len */
    e_mov_r_mem(T, R12, RBP, -24); /* body_off */
    e_mov_r_mem(T, RAX, RBP, -40); /* content_len */
    e_add_r_r(T, R12, RAX);        /* need = body_off + content_len */
    e_cmp_r_r(T, R12, RBX);
    size_t buf_big_enough = e_jcc(T, CC_B);
    e_mov_r_r(T, RBX, R12); e_add_r_imm(T, RBX, 1);
    e_mov_r_r(T, RDI, RBX); nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R13, RAX);
    e_mov_r_r(T, RDI, R13); e_mov_r_r(T, RSI, R14); e_mov_r_r(T, RDX, R15);
    nc_call_rt(c, RT_MEMCPY);
    e_mov_r_r(T, R14, R13);
    here(c, buf_big_enough);

    size_t bd_loop = T->len;
    e_cmp_r_r(T, R15, R12);
    size_t bd_done = e_jcc(T, CC_GE);
    size_t bd_retry = T->len;
    e_mov_r_mem(T, RDI, RBP, -8);
    e_mov_r_r(T, RSI, R14); e_add_r_r(T, RSI, R15);
    e_mov_r_r(T, RDX, R12); e_sub_r_r(T, RDX, R15);
    e_xor_r_r(T, R10, R10); e_xor_r_r(T, R8, R8); e_xor_r_r(T, R9, R9);
    e_mov_r_imm64(T, RAX, 45);
    e_syscall(T);
    e_cmp_r_imm(T, RAX, -4);
    size_t do_bd_retry = e_jcc(T, CC_E); e_patch_rel32(T, do_bd_retry, bd_retry);
    e_test_r_r(T, RAX, RAX);
    size_t bd_eof = e_jcc(T, CC_LE);
    e_add_r_r(T, R15, RAX);
    size_t bd_back = e_jmp(T); e_patch_rel32(T, bd_back, bd_loop);
    here(c, bd_eof);
    here(c, bd_done);

    /* Extract body substring (body_off .. body_off + have_body) */
    e_mov_r_mem(T, R12, RBP, -24); /* body_off */
    e_mov_r_r(T, R13, R15);
    e_sub_r_r(T, R13, R12);        /* len - body_off */
    e_cmp_r_imm(T, R13, 0);
    size_t hb_nonneg = e_jcc(T, CC_GE);
    e_xor_r_r(T, R13, R13);
    here(c, hb_nonneg);
    e_mov_r_mem(T, RAX, RBP, -40); /* content_len */
    e_cmp_r_r(T, R13, RAX);
    size_t hb_ok = e_jcc(T, CC_LE);
    e_mov_r_r(T, R13, RAX);
    here(c, hb_ok);

    e_mov_r_r(T, RDI, R13); e_add_r_imm(T, RDI, 1);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R15, RAX);        /* body_str */
    e_test_r_r(T, R13, R13);
    size_t hb_zero = e_jcc(T, CC_E);
    e_mov_r_r(T, RDI, R15);
    e_mov_r_r(T, RSI, R14); e_add_r_r(T, RSI, R12);
    e_mov_r_r(T, RDX, R13);
    nc_call_rt(c, RT_MEMCPY);
    here(c, hb_zero);
    e_mov_r_r(T, RAX, R15); e_add_r_r(T, RAX, R13);
    e_xor_r_r(T, RDX, RDX); e_mov_mem8_r(T, RAX, 0, RDX);

    /* Construct req object */
    e_mov_r_imm64(T, RDI, 8);
    nc_call_rt(c, RT_OBJ_NEW);
    e_mov_r_r(T, R12, RAX); /* req */

    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "method");   e_mov_r_mem(T, RDX, RBP, -56); e_mov_r_imm64(T, RCX, VK_STRING); nc_call_rt(c, RT_OBJ_SET);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "path");     e_mov_r_mem(T, RDX, RBP, -72); e_mov_r_imm64(T, RCX, VK_STRING); nc_call_rt(c, RT_OBJ_SET);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "raw_path"); e_mov_r_mem(T, RDX, RBP, -64); e_mov_r_imm64(T, RCX, VK_STRING); nc_call_rt(c, RT_OBJ_SET);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "query");    e_mov_r_mem(T, RDX, RBP, -80); e_mov_r_imm64(T, RCX, VK_STRING); nc_call_rt(c, RT_OBJ_SET);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "version");  e_mov_r_mem(T, RDX, RBP, -88); e_mov_r_imm64(T, RCX, VK_STRING); nc_call_rt(c, RT_OBJ_SET);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "headers");  e_mov_r_mem(T, RDX, RBP, -48); e_mov_r_imm64(T, RCX, VK_OBJECT); nc_call_rt(c, RT_OBJ_SET);
    e_mov_r_r(T, RDI, R12); nc_load_cstr(c, RSI, "body");     e_mov_r_r(T, RDX, R15);        e_mov_r_imm64(T, RCX, VK_STRING); nc_call_rt(c, RT_OBJ_SET);

    e_mov_r_r(T, RAX, R12);
    size_t done = e_jmp(T);

    here(c, fail_early);
    here(c, fail_hdr1);
    here(c, fail_eof);
    here(c, fail_bad_req);
    here(c, fail_bad_req2);
    here(c, done);
    e_mov_r_r(T, RSP, RBP);
    e_pop(T, R15); e_pop(T, R14); e_pop(T, R13); e_pop(T, R12); e_pop(T, RBX);
    e_pop(T, RBP);
    e_ret(T);
}

/* ----------------------------------------------------------------
   Driver
   ---------------------------------------------------------------- */

void nc_emit_runtime(NCtx *c) {
    int win = (c->os == X64_OS_WINDOWS);
    struct { RtId id; void (*fn)(NCtx *); } routines[] = {
        { RT_ALLOC,       win ? emit_win_alloc      : emit_alloc   },
        { RT_WRITE,       win ? emit_win_write      : emit_write   },
        { RT_EWRITE,      win ? emit_win_ewrite     : emit_ewrite  },
        { RT_STRLEN,      emit_strlen  },
        { RT_PUTSN,       emit_putsn   },
        { RT_PUTS,        emit_puts    },
        { RT_EPUTSN,      emit_eputsn  },
        { RT_EPUTS,       emit_eputs   },
        { RT_I2S,         emit_i2s     },
        { RT_F2S,         emit_f2s     },
        { RT_B2S,         emit_b2s     },
        { RT_VAL_STR,     emit_val_str },
        { RT_CONCAT,      emit_concat  },
        { RT_STRCMP,      emit_strcmp  },
        { RT_STRCASE,     emit_strcase },
        { RT_TRIM,        emit_trim    },
        { RT_FIND,        emit_find    },
        { RT_SUBSTR,      emit_substr  },
        { RT_CHARAT,      emit_charat  },
        { RT_CONTAINS,    emit_contains },
        { RT_REPLACE,     emit_replace },
        { RT_SPLIT,       emit_split   },
        { RT_JOIN,        emit_join    },
        { RT_ORD,         emit_ord     },
        { RT_CHR,         emit_chr     },
        { RT_DIE,         win ? emit_win_die        : emit_die     },
        { RT_IDIV,        emit_idiv    },
        { RT_IMOD,        emit_imod    },
        { RT_IPOW,        emit_ipow    },
        { RT_FPOW,        emit_fpow    },
        { RT_FMOD,        emit_fmod    },
        { RT_FDIV,        emit_fdiv    },
        { RT_ARR_NEW,     emit_arr_new },
        { RT_ARR_GET,     emit_arr_get },
        { RT_ARR_SET,     emit_arr_set },
        { RT_ARR_PUSH,    emit_arr_push },
        { RT_ARR_POP,     emit_arr_pop },
        { RT_ARR_FORMAT,  emit_arr_format },
        { RT_ARR_STR,     emit_arr_str },
        { RT_ARR_COPY,    emit_arr_copy },
        { RT_MEMCPY,      emit_memcpy  },
        { RT_STRTOL,      emit_strtol  },
        { RT_ARR_CONTAINS, emit_arr_contains },
        { RT_OBJ_NEW,     emit_obj_new },
        { RT_OBJ_FIND,    emit_obj_find },
        { RT_OBJ_SET,     emit_obj_set },
        { RT_OBJ_ADD_INT, emit_obj_add_int },
        { RT_OBJ_GET,     emit_obj_get },
        { RT_OBJ_GETS,    emit_obj_gets },
        { RT_OBJ_GET_KIND, emit_obj_get_kind },
        { RT_OBJ_HAS,     emit_obj_has },
        { RT_OBJ_KEYS,    emit_obj_keys },
        { RT_OBJ_LEN,     emit_obj_len },
        { RT_OBJ_STR,     emit_obj_str },
        { RT_ARGS,        win ? emit_win_args       : emit_args_safe },
        { RT_ENV,         win ? emit_win_env        : emit_env     },
        { RT_READ_FILE,   win ? emit_win_read_file  : emit_read_file },
        { RT_WRITE_FILE,  win ? emit_win_write_file : emit_write_file },
        { RT_READ_BYTES,  win ? emit_win_read_bytes : emit_read_bytes },
        { RT_WRITE_BYTES, win ? emit_win_write_bytes: emit_write_bytes },
        { RT_FILE_EXISTS, win ? emit_win_file_exists: emit_file_exists },
        { RT_MKDIR,       win ? emit_win_mkdir      : emit_mkdir   },
        { RT_LIST_DIR,    win ? emit_win_list_dir   : emit_list_dir },
        { RT_REMOVE,      win ? emit_win_remove     : emit_remove  },
        { RT_RENAME,      win ? emit_win_rename     : emit_rename  },
        { RT_CHMOD,       win ? emit_win_chmod      : emit_chmod   },
        { RT_STRTOD,      emit_strtod  },
        { RT_EXEC,        win ? emit_win_exec       : emit_exec    },
        { RT_SHA256,      emit_sha256  },
        { RT_NET_HTTP,    win ? emit_win_net_http   : emit_net_http },
        { RT_TCP_LISTEN,  win ? emit_win_tcp_stub   : emit_tcp_listen },
        { RT_TCP_ACCEPT,  win ? emit_win_tcp_stub   : emit_tcp_accept },
        { RT_TCP_CONNECT, win ? emit_win_tcp_stub   : emit_tcp_connect },
        { RT_TCP_READ,    win ? emit_win_tcp_stub   : emit_tcp_read },
        { RT_TCP_WRITE,   win ? emit_win_tcp_stub   : emit_tcp_write },
        { RT_TCP_CLOSE,   win ? emit_win_tcp_stub   : emit_tcp_close },
        { RT_TCP_PEER,    win ? emit_win_tcp_stub   : emit_tcp_peer },
        { RT_TCP_PORT,    win ? emit_win_tcp_stub   : emit_tcp_port },
        { RT_HTTP_READ_REQ,  win ? emit_win_tcp_stub : emit_http_read_req },
        { RT_HTTP_SEND_RESP, win ? emit_win_tcp_stub : emit_http_send_resp },
        { RT_HTTP_RESPOND,   win ? emit_win_tcp_stub : emit_http_respond },
        { RT_TIME_MS,     win ? emit_win_time_ms    : emit_time_ms },
        { RT_SLEEP_MS,    win ? emit_win_sleep_ms   : emit_sleep_ms },
    };
    int n = (int)(sizeof(routines) / sizeof(routines[0]));
    for (int i = 0; i < n; i++) {
        c->rt_off[routines[i].id] = c->text.len;
        routines[i].fn(c);
        /* keep routines from starting mid-word; costs a handful of bytes */
        while (c->text.len % 4) e_nop(T);
    }
}
