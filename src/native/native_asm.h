/* ========================================
   SUB Language - Multi-Architecture Assembly Acceleration Kernels
   ----------------------------------------
   Hand-written standalone assembly kernels (`src/native/native_asm_kernels.S`
   and `src/native/asm/native_asm_<arch>.S`) for the hot paths of the SUB
   native compiler, lexer, literal interning table, and binary emitters
   across all supported host CPU architectures:
     - x86-64:   src/native/asm/native_asm_x86_64.S (baseline + SSE2 only;
                 SysV AMD64 & Win64 ABIs; zero AVX/BMI/POPCNT)
     - AArch64:  src/native/asm/native_asm_aarch64.S (ARMv8-A + NEON;
                 Linux ELF & macOS Apple Silicon Mach-O)
     - RISC-V64: src/native/asm/native_asm_riscv64.S (RV64GC)
     - ARM32:    src/native/asm/native_asm_arm32.S (ARMv7)
     - x86-32:   src/native/asm/native_asm_x86.S (i686)
     - Other:    portable C11 fallback in src/native/native_asm.c

   Every scanning kernel takes an explicit `rem` byte bound so it NEVER reads
   past the end of the caller's buffer (100% page-safe and ASan/UBSan clean).
   ======================================== */

#ifndef SUB_NATIVE_ASM_H
#define SUB_NATIVE_ASM_H

#include <stddef.h>
#include <stdint.h>

/* Returns a static name identifying the active assembly kernel ISA,
   e.g. "x86_64-sse2", "aarch64-neon", "riscv64-asm", "arm32-asm",
   "x86-asm", or "portable-c". */
const char *sub_asm_arch_name(void);

/* 32-bit and 64-bit FNV-1a hashes implemented in target assembly. */
uint32_t sub_asm_fnv1a_32(const void *data, size_t len);
uint64_t sub_asm_fnv1a_64(const void *data, size_t len);

/* High-throughput non-overlapping byte copy optimized for compiler buffer
   emission (16B..64KB code and ELF/PE section chunks). */
void sub_asm_memcpy_fast(void *dst, const void *src, size_t n);

/* Returns 1 if `a[0..n)` and `b[0..n)` are byte-for-byte identical, else 0. */
int sub_asm_memeq_fast(const void *a, const void *b, size_t n);

/* Lexer scanning kernels (all strictly bounded by `rem` bytes):
   - sub_asm_skip_hws:   length of leading run of ' ', '\t', '\r'
   - sub_asm_scan_ident: length of leading run of [A-Za-z0-9_]
   - sub_asm_scan_eol:   bytes until '\n', '\0', or `rem`
   - sub_asm_scan_digits: length of leading run of [0-9] */
size_t sub_asm_skip_hws(const char *p, size_t rem);
size_t sub_asm_scan_ident(const char *p, size_t rem);
size_t sub_asm_scan_eol(const char *p, size_t rem);
size_t sub_asm_scan_digits(const char *p, size_t rem);

#endif /* SUB_NATIVE_ASM_H */
