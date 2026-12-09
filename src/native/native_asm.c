/* ========================================
   SUB Language - Multi-Architecture Assembly Acceleration Kernels
   ======================================== */

#include "native_asm.h"
#include <string.h>

/* Scalar fallback helpers used for short tails across all architectures. */
static inline int is_hws_byte(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r';
}

static inline int is_ident_byte(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static inline int is_digit_byte(unsigned char c) {
    return c >= '0' && c <= '9';
}

/* =========================================================================
   1. x86-64 (Baseline x86-64 + SSE2 ONLY - strictly zero AVX/BMI/POPCNT)
   ========================================================================= */
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))

const char *sub_asm_arch_name(void) {
    return "x86_64-sse2";
}

uint32_t sub_asm_fnv1a_32(const void *data, size_t len) {
    uint32_t h = 2166136261u;
    if (len == 0) return h;
    const uint8_t *p = (const uint8_t *)data;
    const uint8_t *end = p + len;
    uint32_t tmp;
    __asm__ volatile (
        ".p2align 4\n\t"
        "1:\n\t"
        "movzbl (%[p]), %[tmp]\n\t"
        "xorl %[tmp], %[h]\n\t"
        "imull $16777619, %[h], %[h]\n\t"
        "incq %[p]\n\t"
        "cmpq %[end], %[p]\n\t"
        "jb 1b\n\t"
        : [p] "+r" (p), [h] "+r" (h), [tmp] "=&r" (tmp)
        : [end] "r" (end)
        : "cc", "memory"
    );
    return h;
}

uint64_t sub_asm_fnv1a_64(const void *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    if (len == 0) return h;
    const uint8_t *p = (const uint8_t *)data;
    const uint8_t *end = p + len;
    uint64_t prime = 1099511628211ULL;
    uint64_t tmp;
    __asm__ volatile (
        ".p2align 4\n\t"
        "1:\n\t"
        "movzbq (%[p]), %[tmp]\n\t"
        "xorq %[tmp], %[h]\n\t"
        "imulq %[prime], %[h]\n\t"
        "incq %[p]\n\t"
        "cmpq %[end], %[p]\n\t"
        "jb 1b\n\t"
        : [p] "+r" (p), [h] "+r" (h), [tmp] "=&r" (tmp)
        : [end] "r" (end), [prime] "r" (prime)
        : "cc", "memory"
    );
    return h;
}

void sub_asm_memcpy_fast(void *dst, const void *src, size_t n) {
    if (n == 0) return;
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    if (n >= 64) {
        size_t chunks = n >> 6;
        __asm__ volatile (
            ".p2align 4\n\t"
            "1:\n\t"
            "movdqu (%[s]), %%xmm0\n\t"
            "movdqu 16(%[s]), %%xmm1\n\t"
            "movdqu 32(%[s]), %%xmm2\n\t"
            "movdqu 48(%[s]), %%xmm3\n\t"
            "movdqu %%xmm0, (%[d])\n\t"
            "movdqu %%xmm1, 16(%[d])\n\t"
            "movdqu %%xmm2, 32(%[d])\n\t"
            "movdqu %%xmm3, 48(%[d])\n\t"
            "addq $64, %[s]\n\t"
            "addq $64, %[d]\n\t"
            "decq %[c]\n\t"
            "jnz 1b\n\t"
            : [d] "+r" (d), [s] "+r" (s), [c] "+r" (chunks)
            :
            : "xmm0", "xmm1", "xmm2", "xmm3", "cc", "memory"
        );
        n &= 63;
    }

    while (n >= 16) {
        __asm__ volatile (
            "movdqu (%[s]), %%xmm0\n\t"
            "movdqu %%xmm0, (%[d])\n\t"
            :
            : [d] "r" (d), [s] "r" (s)
            : "xmm0", "memory"
        );
        d += 16;
        s += 16;
        n -= 16;
    }

    if (n >= 8) {
        uint64_t v;
        memcpy(&v, s, 8);
        memcpy(d, &v, 8);
        d += 8; s += 8; n -= 8;
    }
    if (n >= 4) {
        uint32_t v;
        memcpy(&v, s, 4);
        memcpy(d, &v, 4);
        d += 4; s += 4; n -= 4;
    }
    while (n > 0) {
        *d++ = *s++;
        n--;
    }
}

int sub_asm_memeq_fast(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;

    if (n >= 16) {
        size_t chunks = n >> 4;
        uint32_t mask;
        __asm__ volatile (
            ".p2align 4\n\t"
            "1:\n\t"
            "movdqu (%[pa]), %%xmm0\n\t"
            "movdqu (%[pb]), %%xmm1\n\t"
            "pcmpeqb %%xmm1, %%xmm0\n\t"
            "pmovmskb %%xmm0, %[mask]\n\t"
            "cmpl $0xFFFF, %[mask]\n\t"
            "jne 2f\n\t"
            "addq $16, %[pa]\n\t"
            "addq $16, %[pb]\n\t"
            "decq %[c]\n\t"
            "jnz 1b\n\t"
            "2:\n\t"
            : [pa] "+r" (pa), [pb] "+r" (pb), [c] "+r" (chunks), [mask] "=&r" (mask)
            :
            : "xmm0", "xmm1", "cc", "memory"
        );
        if (chunks != 0) return 0;
        n &= 15;
    }

    if (n >= 8) {
        uint64_t va, vb;
        memcpy(&va, pa, 8);
        memcpy(&vb, pb, 8);
        if (va != vb) return 0;
        pa += 8; pb += 8; n -= 8;
    }
    if (n >= 4) {
        uint32_t va, vb;
        memcpy(&va, pa, 4);
        memcpy(&vb, pb, 4);
        if (va != vb) return 0;
        pa += 4; pb += 4; n -= 4;
    }
    while (n > 0) {
        if (*pa++ != *pb++) return 0;
        n--;
    }
    return 1;
}

size_t sub_asm_skip_hws(const char *p, size_t rem) {
    size_t i = 0;
    if (rem >= 16) {
        static const uint8_t k_sp[16] __attribute__((aligned(16))) = {
            ' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' ',' '
        };
        static const uint8_t k_tb[16] __attribute__((aligned(16))) = {
            '\t','\t','\t','\t','\t','\t','\t','\t','\t','\t','\t','\t','\t','\t','\t','\t'
        };
        static const uint8_t k_cr[16] __attribute__((aligned(16))) = {
            '\r','\r','\r','\r','\r','\r','\r','\r','\r','\r','\r','\r','\r','\r','\r','\r'
        };
        size_t limit = rem - 16;
        uint32_t mask = 0;
        __asm__ volatile (
            "movdqa (%[ksp]), %%xmm4\n\t"
            "movdqa (%[ktb]), %%xmm5\n\t"
            "movdqa (%[kcr]), %%xmm6\n\t"
            ".p2align 4\n\t"
            "1:\n\t"
            "movdqu (%[p], %[i], 1), %%xmm0\n\t"
            "movdqa %%xmm0, %%xmm1\n\t"
            "movdqa %%xmm0, %%xmm2\n\t"
            "pcmpeqb %%xmm4, %%xmm0\n\t"
            "pcmpeqb %%xmm5, %%xmm1\n\t"
            "pcmpeqb %%xmm6, %%xmm2\n\t"
            "por %%xmm1, %%xmm0\n\t"
            "por %%xmm2, %%xmm0\n\t"
            "pmovmskb %%xmm0, %[mask]\n\t"
            "xorl $0xFFFF, %[mask]\n\t"
            "jnz 2f\n\t"
            "addq $16, %[i]\n\t"
            "cmpq %[lim], %[i]\n\t"
            "jbe 1b\n\t"
            "jmp 3f\n\t"
            "2:\n\t"
            "bsfl %[mask], %[mask]\n\t"
            "movl %[mask], %[mask]\n\t"
            "addq %q[mask], %[i]\n\t"
            "3:\n\t"
            : [i] "+r" (i), [mask] "=&r" (mask)
            : [p] "r" (p), [lim] "r" (limit),
              [ksp] "r" (k_sp), [ktb] "r" (k_tb), [kcr] "r" (k_cr)
            : "xmm0", "xmm1", "xmm2", "xmm4", "xmm5", "xmm6", "cc", "memory"
        );
        if (mask != 0 || (i < rem && !is_hws_byte((unsigned char)p[i])))
            return i;
    }
    while (i < rem && is_hws_byte((unsigned char)p[i])) i++;
    return i;
}

size_t sub_asm_scan_ident(const char *p, size_t rem) {
    size_t i = 0;
    if (rem >= 16) {
        static const uint8_t k_20[16] __attribute__((aligned(16))) = {
            0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20
        };
        static const uint8_t k_60[16] __attribute__((aligned(16))) = {
            0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60
        };
        static const uint8_t k_7b[16] __attribute__((aligned(16))) = {
            0x7B,0x7B,0x7B,0x7B,0x7B,0x7B,0x7B,0x7B,0x7B,0x7B,0x7B,0x7B,0x7B,0x7B,0x7B,0x7B
        };
        static const uint8_t k_2f[16] __attribute__((aligned(16))) = {
            0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F
        };
        static const uint8_t k_3a[16] __attribute__((aligned(16))) = {
            0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A
        };
        static const uint8_t k_5f[16] __attribute__((aligned(16))) = {
            0x5F,0x5F,0x5F,0x5F,0x5F,0x5F,0x5F,0x5F,0x5F,0x5F,0x5F,0x5F,0x5F,0x5F,0x5F,0x5F
        };
        size_t limit = rem - 16;
        uint32_t mask = 0;
        __asm__ volatile (
            "movdqa (%[k20]), %%xmm6\n\t"
            "movdqa (%[k60]), %%xmm7\n\t"
            "movdqa (%[k7b]), %%xmm8\n\t"
            "movdqa (%[k2f]), %%xmm9\n\t"
            "movdqa (%[k3a]), %%xmm10\n\t"
            "movdqa (%[k5f]), %%xmm11\n\t"
            ".p2align 4\n\t"
            "1:\n\t"
            "movdqu (%[p], %[i], 1), %%xmm0\n\t"
            /* Alpha: (c | 0x20) in ('a'..'z') == (0x60, 0x7B) */
            "movdqa %%xmm0, %%xmm1\n\t"
            "por %%xmm6, %%xmm1\n\t"
            "movdqa %%xmm1, %%xmm2\n\t"
            "pcmpgtb %%xmm7, %%xmm2\n\t"
            "movdqa %%xmm8, %%xmm3\n\t"
            "pcmpgtb %%xmm1, %%xmm3\n\t"
            "pand %%xmm3, %%xmm2\n\t"
            /* Digit: c in ('0'..'9') == (0x2F, 0x3A) */
            "movdqa %%xmm0, %%xmm4\n\t"
            "pcmpgtb %%xmm9, %%xmm4\n\t"
            "movdqa %%xmm10, %%xmm5\n\t"
            "pcmpgtb %%xmm0, %%xmm5\n\t"
            "pand %%xmm5, %%xmm4\n\t"
            "por %%xmm4, %%xmm2\n\t"
            /* Underscore: c == 0x5F */
            "pcmpeqb %%xmm11, %%xmm0\n\t"
            "por %%xmm0, %%xmm2\n\t"
            /* Check if any lane failed */
            "pmovmskb %%xmm2, %[mask]\n\t"
            "xorl $0xFFFF, %[mask]\n\t"
            "jnz 2f\n\t"
            "addq $16, %[i]\n\t"
            "cmpq %[lim], %[i]\n\t"
            "jbe 1b\n\t"
            "jmp 3f\n\t"
            "2:\n\t"
            "bsfl %[mask], %[mask]\n\t"
            "movl %[mask], %[mask]\n\t"
            "addq %q[mask], %[i]\n\t"
            "3:\n\t"
            : [i] "+r" (i), [mask] "=&r" (mask)
            : [p] "r" (p), [lim] "r" (limit),
              [k20] "r" (k_20), [k60] "r" (k_60), [k7b] "r" (k_7b),
              [k2f] "r" (k_2f), [k3a] "r" (k_3a), [k5f] "r" (k_5f)
            : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5",
              "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "cc", "memory"
        );
        if (mask != 0 || (i < rem && !is_ident_byte((unsigned char)p[i])))
            return i;
    }
    while (i < rem && is_ident_byte((unsigned char)p[i])) i++;
    return i;
}

size_t sub_asm_scan_eol(const char *p, size_t rem) {
    size_t i = 0;
    if (rem >= 16) {
        static const uint8_t k_nl[16] __attribute__((aligned(16))) = {
            '\n','\n','\n','\n','\n','\n','\n','\n','\n','\n','\n','\n','\n','\n','\n','\n'
        };
        size_t limit = rem - 16;
        uint32_t mask = 0;
        __asm__ volatile (
            "movdqa (%[knl]), %%xmm4\n\t"
            "pxor %%xmm5, %%xmm5\n\t"
            ".p2align 4\n\t"
            "1:\n\t"
            "movdqu (%[p], %[i], 1), %%xmm0\n\t"
            "movdqa %%xmm0, %%xmm1\n\t"
            "pcmpeqb %%xmm4, %%xmm0\n\t"
            "pcmpeqb %%xmm5, %%xmm1\n\t"
            "por %%xmm1, %%xmm0\n\t"
            "pmovmskb %%xmm0, %[mask]\n\t"
            "testl %[mask], %[mask]\n\t"
            "jnz 2f\n\t"
            "addq $16, %[i]\n\t"
            "cmpq %[lim], %[i]\n\t"
            "jbe 1b\n\t"
            "jmp 3f\n\t"
            "2:\n\t"
            "bsfl %[mask], %[mask]\n\t"
            "movl %[mask], %[mask]\n\t"
            "addq %q[mask], %[i]\n\t"
            "3:\n\t"
            : [i] "+r" (i), [mask] "=&r" (mask)
            : [p] "r" (p), [lim] "r" (limit), [knl] "r" (k_nl)
            : "xmm0", "xmm1", "xmm4", "xmm5", "cc", "memory"
        );
        if (mask != 0 || (i < rem && (p[i] == '\n' || p[i] == '\0')))
            return i;
    }
    while (i < rem && p[i] != '\n' && p[i] != '\0') i++;
    return i;
}

size_t sub_asm_scan_digits(const char *p, size_t rem) {
    size_t i = 0;
    if (rem >= 16) {
        static const uint8_t k_2f[16] __attribute__((aligned(16))) = {
            0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F,0x2F
        };
        static const uint8_t k_3a[16] __attribute__((aligned(16))) = {
            0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A,0x3A
        };
        size_t limit = rem - 16;
        uint32_t mask = 0;
        __asm__ volatile (
            "movdqa (%[k2f]), %%xmm4\n\t"
            "movdqa (%[k3a]), %%xmm5\n\t"
            ".p2align 4\n\t"
            "1:\n\t"
            "movdqu (%[p], %[i], 1), %%xmm0\n\t"
            "movdqa %%xmm0, %%xmm1\n\t"
            "pcmpgtb %%xmm4, %%xmm1\n\t"
            "movdqa %%xmm5, %%xmm2\n\t"
            "pcmpgtb %%xmm0, %%xmm2\n\t"
            "pand %%xmm2, %%xmm1\n\t"
            "pmovmskb %%xmm1, %[mask]\n\t"
            "xorl $0xFFFF, %[mask]\n\t"
            "jnz 2f\n\t"
            "addq $16, %[i]\n\t"
            "cmpq %[lim], %[i]\n\t"
            "jbe 1b\n\t"
            "jmp 3f\n\t"
            "2:\n\t"
            "bsfl %[mask], %[mask]\n\t"
            "movl %[mask], %[mask]\n\t"
            "addq %q[mask], %[i]\n\t"
            "3:\n\t"
            : [i] "+r" (i), [mask] "=&r" (mask)
            : [p] "r" (p), [lim] "r" (limit), [k2f] "r" (k_2f), [k3a] "r" (k_3a)
            : "xmm0", "xmm1", "xmm2", "xmm4", "xmm5", "cc", "memory"
        );
        if (mask != 0 || (i < rem && !is_digit_byte((unsigned char)p[i])))
            return i;
    }
    while (i < rem && is_digit_byte((unsigned char)p[i])) i++;
    return i;
}

/* =========================================================================
   2. AArch64 (ARMv8-A baseline + mandatory Advanced SIMD / NEON)
   ========================================================================= */
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))

const char *sub_asm_arch_name(void) {
    return "aarch64-neon";
}

uint32_t sub_asm_fnv1a_32(const void *data, size_t len) {
    uint32_t h = 2166136261u;
    if (len == 0) return h;
    const uint8_t *p = (const uint8_t *)data;
    const uint8_t *end = p + len;
    uint32_t prime = 16777619u;
    uint32_t tmp;
    __asm__ volatile (
        "1:\n\t"
        "ldrb %w[tmp], [%[p]], #1\n\t"
        "eor %w[h], %w[h], %w[tmp]\n\t"
        "mul %w[h], %w[h], %w[prime]\n\t"
        "cmp %[p], %[end]\n\t"
        "b.lo 1b\n\t"
        : [p] "+r" (p), [h] "+r" (h), [tmp] "=&r" (tmp)
        : [end] "r" (end), [prime] "r" (prime)
        : "cc", "memory"
    );
    return h;
}

uint64_t sub_asm_fnv1a_64(const void *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    if (len == 0) return h;
    const uint8_t *p = (const uint8_t *)data;
    const uint8_t *end = p + len;
    uint64_t prime = 1099511628211ULL;
    uint64_t tmp;
    __asm__ volatile (
        "1:\n\t"
        "ldrb %w[tmp], [%[p]], #1\n\t"
        "eor %[h], %[h], %[tmp]\n\t"
        "mul %[h], %[h], %[prime]\n\t"
        "cmp %[p], %[end]\n\t"
        "b.lo 1b\n\t"
        : [p] "+r" (p), [h] "+r" (h), [tmp] "=&r" (tmp)
        : [end] "r" (end), [prime] "r" (prime)
        : "cc", "memory"
    );
    return h;
}

void sub_asm_memcpy_fast(void *dst, const void *src, size_t n) {
    if (n == 0) return;
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    if (n >= 32) {
        size_t chunks = n >> 5;
        uint64_t t0, t1, t2, t3;
        __asm__ volatile (
            "1:\n\t"
            "ldp %[t0], %[t1], [%[s]], #16\n\t"
            "ldp %[t2], %[t3], [%[s]], #16\n\t"
            "stp %[t0], %[t1], [%[d]], #16\n\t"
            "stp %[t2], %[t3], [%[d]], #16\n\t"
            "subs %[c], %[c], #1\n\t"
            "b.ne 1b\n\t"
            : [d] "+r" (d), [s] "+r" (s), [c] "+r" (chunks),
              [t0] "=&r" (t0), [t1] "=&r" (t1), [t2] "=&r" (t2), [t3] "=&r" (t3)
            :
            : "cc", "memory"
        );
        n &= 31;
    }
    while (n >= 16) {
        uint64_t t0, t1;
        __asm__ volatile (
            "ldp %[t0], %[t1], [%[s]], #16\n\t"
            "stp %[t0], %[t1], [%[d]], #16\n\t"
            : [d] "+r" (d), [s] "+r" (s), [t0] "=&r" (t0), [t1] "=&r" (t1)
            :
            : "memory"
        );
        n -= 16;
    }
    while (n > 0) {
        *d++ = *s++;
        n--;
    }
}

int sub_asm_memeq_fast(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    if (n >= 16) {
        size_t chunks = n >> 4;
        uint32_t m = 0xFF;
        __asm__ volatile (
            "1:\n\t"
            "ldr q0, [%[pa]], #16\n\t"
            "ldr q1, [%[pb]], #16\n\t"
            "cmeq v0.16b, v0.16b, v1.16b\n\t"
            "uminv b0, v0.16b\n\t"
            "umov %w[m], v0.b[0]\n\t"
            "cmp %w[m], #0xff\n\t"
            "b.ne 2f\n\t"
            "subs %[c], %[c], #1\n\t"
            "b.ne 1b\n\t"
            "2:\n\t"
            : [pa] "+r" (pa), [pb] "+r" (pb), [c] "+r" (chunks), [m] "+r" (m)
            :
            : "v0", "v1", "cc", "memory"
        );
        if (m != 0xFF) return 0;
        n &= 15;
    }
    while (n > 0) {
        if (*pa++ != *pb++) return 0;
        n--;
    }
    return 1;
}

size_t sub_asm_skip_hws(const char *p, size_t rem) {
    size_t i = 0;
    if (rem >= 16) {
        size_t limit = rem - 16;
        uint32_t m;
        __asm__ volatile (
            "movi v4.16b, #0x20\n\t"
            "movi v5.16b, #0x09\n\t"
            "movi v6.16b, #0x0d\n\t"
            "1:\n\t"
            "ldr q0, [%[p], %[i]]\n\t"
            "cmeq v1.16b, v0.16b, v4.16b\n\t"
            "cmeq v2.16b, v0.16b, v5.16b\n\t"
            "cmeq v3.16b, v0.16b, v6.16b\n\t"
            "orr v1.16b, v1.16b, v2.16b\n\t"
            "orr v1.16b, v1.16b, v3.16b\n\t"
            "uminv b1, v1.16b\n\t"
            "umov %w[m], v1.b[0]\n\t"
            "cmp %w[m], #0xff\n\t"
            "b.ne 2f\n\t"
            "add %[i], %[i], #16\n\t"
            "cmp %[i], %[lim]\n\t"
            "b.ls 1b\n\t"
            "2:\n\t"
            : [i] "+r" (i), [m] "=&r" (m)
            : [p] "r" (p), [lim] "r" (limit)
            : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "cc", "memory"
        );
    }
    while (i < rem && is_hws_byte((unsigned char)p[i])) i++;
    return i;
}

size_t sub_asm_scan_ident(const char *p, size_t rem) {
    size_t i = 0;
    if (rem >= 16) {
        size_t limit = rem - 16;
        uint32_t m;
        __asm__ volatile (
            "movi v4.16b, #0x20\n\t"
            "movi v5.16b, #0x60\n\t"
            "movi v6.16b, #0x7b\n\t"
            "movi v7.16b, #0x2f\n\t"
            "movi v16.16b, #0x3a\n\t"
            "movi v17.16b, #0x5f\n\t"
            "1:\n\t"
            "ldr q0, [%[p], %[i]]\n\t"
            "orr v1.16b, v0.16b, v4.16b\n\t"
            "cmgt v2.16b, v1.16b, v5.16b\n\t"
            "cmgt v3.16b, v6.16b, v1.16b\n\t"
            "and v2.16b, v2.16b, v3.16b\n\t"
            "cmgt v18.16b, v0.16b, v7.16b\n\t"
            "cmgt v19.16b, v16.16b, v0.16b\n\t"
            "and v18.16b, v18.16b, v19.16b\n\t"
            "orr v2.16b, v2.16b, v18.16b\n\t"
            "cmeq v3.16b, v0.16b, v17.16b\n\t"
            "orr v2.16b, v2.16b, v3.16b\n\t"
            "uminv b2, v2.16b\n\t"
            "umov %w[m], v2.b[0]\n\t"
            "cmp %w[m], #0xff\n\t"
            "b.ne 2f\n\t"
            "add %[i], %[i], #16\n\t"
            "cmp %[i], %[lim]\n\t"
            "b.ls 1b\n\t"
            "2:\n\t"
            : [i] "+r" (i), [m] "=&r" (m)
            : [p] "r" (p), [lim] "r" (limit)
            : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
              "v16", "v17", "v18", "v19", "cc", "memory"
        );
    }
    while (i < rem && is_ident_byte((unsigned char)p[i])) i++;
    return i;
}

size_t sub_asm_scan_eol(const char *p, size_t rem) {
    size_t i = 0;
    if (rem >= 16) {
        size_t limit = rem - 16;
        uint32_t m;
        __asm__ volatile (
            "movi v4.16b, #0x0a\n\t"
            "movi v5.16b, #0x00\n\t"
            "1:\n\t"
            "ldr q0, [%[p], %[i]]\n\t"
            "cmeq v1.16b, v0.16b, v4.16b\n\t"
            "cmeq v2.16b, v0.16b, v5.16b\n\t"
            "orr v1.16b, v1.16b, v2.16b\n\t"
            "umaxv b1, v1.16b\n\t"
            "umov %w[m], v1.b[0]\n\t"
            "cbnz %w[m], 2f\n\t"
            "add %[i], %[i], #16\n\t"
            "cmp %[i], %[lim]\n\t"
            "b.ls 1b\n\t"
            "2:\n\t"
            : [i] "+r" (i), [m] "=&r" (m)
            : [p] "r" (p), [lim] "r" (limit)
            : "v0", "v1", "v2", "v4", "v5", "cc", "memory"
        );
    }
    while (i < rem && p[i] != '\n' && p[i] != '\0') i++;
    return i;
}

size_t sub_asm_scan_digits(const char *p, size_t rem) {
    size_t i = 0;
    if (rem >= 16) {
        size_t limit = rem - 16;
        uint32_t m;
        __asm__ volatile (
            "movi v4.16b, #0x2f\n\t"
            "movi v5.16b, #0x3a\n\t"
            "1:\n\t"
            "ldr q0, [%[p], %[i]]\n\t"
            "cmgt v1.16b, v0.16b, v4.16b\n\t"
            "cmgt v2.16b, v5.16b, v0.16b\n\t"
            "and v1.16b, v1.16b, v2.16b\n\t"
            "uminv b1, v1.16b\n\t"
            "umov %w[m], v1.b[0]\n\t"
            "cmp %w[m], #0xff\n\t"
            "b.ne 2f\n\t"
            "add %[i], %[i], #16\n\t"
            "cmp %[i], %[lim]\n\t"
            "b.ls 1b\n\t"
            "2:\n\t"
            : [i] "+r" (i), [m] "=&r" (m)
            : [p] "r" (p), [lim] "r" (limit)
            : "v0", "v1", "v2", "v4", "v5", "cc", "memory"
        );
    }
    while (i < rem && is_digit_byte((unsigned char)p[i])) i++;
    return i;
}

/* =========================================================================
   3. RISC-V 64 (RV64GC)
   ========================================================================= */
#elif defined(__riscv) && (__riscv_xlen == 64) && (defined(__GNUC__) || defined(__clang__))

const char *sub_asm_arch_name(void) {
    return "riscv64-asm";
}

uint32_t sub_asm_fnv1a_32(const void *data, size_t len) {
    uint32_t h = 2166136261u;
    if (len == 0) return h;
    const uint8_t *p = (const uint8_t *)data;
    const uint8_t *end = p + len;
    uint32_t prime = 16777619u;
    uint64_t tmp;
    __asm__ volatile (
        "1:\n\t"
        "lbu %[tmp], 0(%[p])\n\t"
        "xor %[h], %[h], %[tmp]\n\t"
        "mulw %[h], %[h], %[prime]\n\t"
        "addi %[p], %[p], 1\n\t"
        "bltu %[p], %[end], 1b\n\t"
        : [p] "+r" (p), [h] "+r" (h), [tmp] "=&r" (tmp)
        : [end] "r" (end), [prime] "r" (prime)
        : "memory"
    );
    return h;
}

uint64_t sub_asm_fnv1a_64(const void *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    if (len == 0) return h;
    const uint8_t *p = (const uint8_t *)data;
    const uint8_t *end = p + len;
    uint64_t prime = 1099511628211ULL;
    uint64_t tmp;
    __asm__ volatile (
        "1:\n\t"
        "lbu %[tmp], 0(%[p])\n\t"
        "xor %[h], %[h], %[tmp]\n\t"
        "mul %[h], %[h], %[prime]\n\t"
        "addi %[p], %[p], 1\n\t"
        "bltu %[p], %[end], 1b\n\t"
        : [p] "+r" (p), [h] "+r" (h), [tmp] "=&r" (tmp)
        : [end] "r" (end), [prime] "r" (prime)
        : "memory"
    );
    return h;
}

void sub_asm_memcpy_fast(void *dst, const void *src, size_t n) {
    if (n == 0) return;
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (n >= 16 && (((uintptr_t)d | (uintptr_t)s) & 7) == 0) {
        size_t chunks = n >> 4;
        uint64_t t0, t1;
        __asm__ volatile (
            "1:\n\t"
            "ld %[t0], 0(%[s])\n\t"
            "ld %[t1], 8(%[s])\n\t"
            "sd %[t0], 0(%[d])\n\t"
            "sd %[t1], 8(%[d])\n\t"
            "addi %[s], %[s], 16\n\t"
            "addi %[d], %[d], 16\n\t"
            "addi %[c], %[c], -1\n\t"
            "bnez %[c], 1b\n\t"
            : [d] "+r" (d), [s] "+r" (s), [c] "+r" (chunks),
              [t0] "=&r" (t0), [t1] "=&r" (t1)
            :
            : "memory"
        );
        n &= 15;
    }
    if (n > 0) memcpy(d, s, n);
}

int sub_asm_memeq_fast(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    if (n >= 8 && (((uintptr_t)pa | (uintptr_t)pb) & 7) == 0) {
        size_t chunks = n >> 3;
        uint64_t va, vb;
        __asm__ volatile (
            "1:\n\t"
            "ld %[va], 0(%[pa])\n\t"
            "ld %[vb], 0(%[pb])\n\t"
            "bne %[va], %[vb], 2f\n\t"
            "addi %[pa], %[pa], 8\n\t"
            "addi %[pb], %[pb], 8\n\t"
            "addi %[c], %[c], -1\n\t"
            "bnez %[c], 1b\n\t"
            "2:\n\t"
            : [pa] "+r" (pa), [pb] "+r" (pb), [c] "+r" (chunks),
              [va] "=&r" (va), [vb] "=&r" (vb)
            :
            : "memory"
        );
        if (chunks != 0) return 0;
        n &= 7;
    }
    while (n > 0) {
        if (*pa++ != *pb++) return 0;
        n--;
    }
    return 1;
}

size_t sub_asm_skip_hws(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && is_hws_byte((unsigned char)p[i])) i++;
    return i;
}

size_t sub_asm_scan_ident(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && is_ident_byte((unsigned char)p[i])) i++;
    return i;
}

size_t sub_asm_scan_eol(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && p[i] != '\n' && p[i] != '\0') i++;
    return i;
}

size_t sub_asm_scan_digits(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && is_digit_byte((unsigned char)p[i])) i++;
    return i;
}

/* =========================================================================
   4. ARM32 (ARMv7 non-Thumb)
   ========================================================================= */
#elif defined(__arm__) && !defined(__thumb__) && (defined(__GNUC__) || defined(__clang__))

const char *sub_asm_arch_name(void) {
    return "arm32-asm";
}

uint32_t sub_asm_fnv1a_32(const void *data, size_t len) {
    uint32_t h = 2166136261u;
    if (len == 0) return h;
    const uint8_t *p = (const uint8_t *)data;
    const uint8_t *end = p + len;
    uint32_t prime = 16777619u;
    uint32_t tmp;
    __asm__ volatile (
        "1:\n\t"
        "ldrb %[tmp], [%[p]], #1\n\t"
        "eor %[h], %[h], %[tmp]\n\t"
        "mul %[h], %[h], %[prime]\n\t"
        "cmp %[p], %[end]\n\t"
        "blo 1b\n\t"
        : [p] "+r" (p), [h] "+r" (h), [tmp] "=&r" (tmp)
        : [end] "r" (end), [prime] "r" (prime)
        : "cc", "memory"
    );
    return h;
}

uint64_t sub_asm_fnv1a_64(const void *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void sub_asm_memcpy_fast(void *dst, const void *src, size_t n) {
    if (n > 0) memcpy(dst, src, n);
}

int sub_asm_memeq_fast(const void *a, const void *b, size_t n) {
    return n == 0 || memcmp(a, b, n) == 0;
}

size_t sub_asm_skip_hws(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && is_hws_byte((unsigned char)p[i])) i++;
    return i;
}

size_t sub_asm_scan_ident(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && is_ident_byte((unsigned char)p[i])) i++;
    return i;
}

size_t sub_asm_scan_eol(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && p[i] != '\n' && p[i] != '\0') i++;
    return i;
}

size_t sub_asm_scan_digits(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && is_digit_byte((unsigned char)p[i])) i++;
    return i;
}

/* =========================================================================
   5. x86-32 (i686)
   ========================================================================= */
#elif defined(__i386__) && (defined(__GNUC__) || defined(__clang__))

const char *sub_asm_arch_name(void) {
    return "x86-asm";
}

uint32_t sub_asm_fnv1a_32(const void *data, size_t len) {
    uint32_t h = 2166136261u;
    if (len == 0) return h;
    const uint8_t *p = (const uint8_t *)data;
    const uint8_t *end = p + len;
    uint32_t tmp;
    __asm__ volatile (
        "1:\n\t"
        "movzbl (%[p]), %[tmp]\n\t"
        "xorl %[tmp], %[h]\n\t"
        "imull $16777619, %[h], %[h]\n\t"
        "incl %[p]\n\t"
        "cmpl %[end], %[p]\n\t"
        "jb 1b\n\t"
        : [p] "+r" (p), [h] "+r" (h), [tmp] "=&r" (tmp)
        : [end] "r" (end)
        : "cc", "memory"
    );
    return h;
}

uint64_t sub_asm_fnv1a_64(const void *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void sub_asm_memcpy_fast(void *dst, const void *src, size_t n) {
    if (n == 0) return;
    void *d = dst;
    const void *s = src;
    size_t c = n;
    __asm__ volatile (
        "cld\n\t"
        "rep movsb\n\t"
        : "+D" (d), "+S" (s), "+c" (c)
        :
        : "memory"
    );
}

int sub_asm_memeq_fast(const void *a, const void *b, size_t n) {
    return n == 0 || memcmp(a, b, n) == 0;
}

size_t sub_asm_skip_hws(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && is_hws_byte((unsigned char)p[i])) i++;
    return i;
}

size_t sub_asm_scan_ident(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && is_ident_byte((unsigned char)p[i])) i++;
    return i;
}

size_t sub_asm_scan_eol(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && p[i] != '\n' && p[i] != '\0') i++;
    return i;
}

size_t sub_asm_scan_digits(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && is_digit_byte((unsigned char)p[i])) i++;
    return i;
}

/* =========================================================================
   6. Portable C11 fallback (MSVC / unknown architectures)
   ========================================================================= */
#else

const char *sub_asm_arch_name(void) {
    return "portable-c";
}

uint32_t sub_asm_fnv1a_32(const void *data, size_t len) {
    uint32_t h = 2166136261u;
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

uint64_t sub_asm_fnv1a_64(const void *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void sub_asm_memcpy_fast(void *dst, const void *src, size_t n) {
    if (n > 0) memcpy(dst, src, n);
}

int sub_asm_memeq_fast(const void *a, const void *b, size_t n) {
    return n == 0 || memcmp(a, b, n) == 0;
}

size_t sub_asm_skip_hws(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && is_hws_byte((unsigned char)p[i])) i++;
    return i;
}

size_t sub_asm_scan_ident(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && is_ident_byte((unsigned char)p[i])) i++;
    return i;
}

size_t sub_asm_scan_eol(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && p[i] != '\n' && p[i] != '\0') i++;
    return i;
}

size_t sub_asm_scan_digits(const char *p, size_t rem) {
    size_t i = 0;
    while (i < rem && is_digit_byte((unsigned char)p[i])) i++;
    return i;
}

#endif
