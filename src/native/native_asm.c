/* =========================================================================
   SUB Language - Assembly Kernel Architecture Descriptor & C11 Fallback
   -------------------------------------------------------------------------
   On all supported native assembly architectures (x86-64, AArch64, RISC-V64,
   ARM32, x86-32 under GCC/Clang), the hot kernels (`sub_asm_fnv1a_32`,
   `sub_asm_fnv1a_64`, `sub_asm_memcpy_fast`, `sub_asm_memeq_fast`,
   `sub_asm_skip_hws`, `sub_asm_scan_ident`, `sub_asm_scan_eol`,
   `sub_asm_scan_digits`) are assembled directly from the standalone `.S`
   assembly files in `src/native/asm/` via `src/native/native_asm_kernels.S`.

   This translation unit provides `sub_asm_arch_name()` and the portable C11
   fallback for unsupported / non-GNU-assembler toolchains (e.g., MSVC, Thumb).
   ========================================================================= */

#include "native_asm.h"
#include <string.h>

#if (defined(__GNUC__) || defined(__clang__)) && ( \
        defined(__x86_64__) || \
        defined(__aarch64__) || \
        (defined(__riscv) && (__riscv_xlen == 64)) || \
        (defined(__arm__) && !defined(__thumb__)) || \
        defined(__i386__))
#  define SUB_HAS_STANDALONE_ASM 1
#else
#  define SUB_HAS_STANDALONE_ASM 0
#endif

const char *sub_asm_arch_name(void) {
#if SUB_HAS_STANDALONE_ASM
#  if defined(__x86_64__)
    return "x86_64-sse2";
#  elif defined(__aarch64__)
    return "aarch64-neon";
#  elif defined(__riscv) && (__riscv_xlen == 64)
    return "riscv64-asm";
#  elif defined(__arm__) && !defined(__thumb__)
    return "arm32-asm";
#  elif defined(__i386__)
    return "x86-asm";
#  endif
#else
    return "portable-c";
#endif
}

#if !SUB_HAS_STANDALONE_ASM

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

#endif /* !SUB_HAS_STANDALONE_ASM */
