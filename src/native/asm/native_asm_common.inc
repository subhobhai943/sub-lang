/* =========================================================================
   SUB Language - Shared Assembler Macros for Multi-Architecture Kernels
   -------------------------------------------------------------------------
   Abstracts symbol naming, section directives, alignment, local labels,
   and ELF/Mach-O/COFF metadata across Linux, macOS (x86-64 & Apple Silicon
   ARM64), FreeBSD, Android, and Windows (MinGW64).

   Uses multi-line `.macro` / `.endm` instead of `;`-separated C macros
   because `;` is the line-comment character in Apple Clang AArch64 Mach-O.
   ========================================================================= */

#ifndef SUB_NATIVE_ASM_COMMON_INC
#define SUB_NATIVE_ASM_COMMON_INC

#if defined(__APPLE__)
#  define ASM_LOCAL(name) L_##name
#  define ASM_RODATA      .section __TEXT,__const
#elif defined(_WIN32) || defined(__CYGWIN__)
#  define ASM_LOCAL(name) .L_##name
#  define ASM_RODATA      .section .rdata,"dr"
#else
#  define ASM_LOCAL(name) .L_##name
#  define ASM_RODATA      .section .rodata
#endif

.macro ASM_FUNC_BEGIN name
    .text
#if defined(__x86_64__) || defined(__i386__)
    .p2align 4
#else
    .p2align 2
#endif
#if defined(__APPLE__) || (defined(_WIN32) && defined(__i386__))
    .globl _\name
_\name:
#elif defined(__ELF__)
    .globl \name
    .type \name, %function
\name:
#else
    .globl \name
\name:
#endif
.endm

.macro ASM_FUNC_END name
#if defined(__ELF__)
    .size \name, .-\name
#endif
.endm

#if defined(__ELF__) && defined(__linux__)
#  define ASM_GNU_STACK_NOTE .section .note.GNU-stack,"",%progbits
#else
#  define ASM_GNU_STACK_NOTE
#endif

#endif /* SUB_NATIVE_ASM_COMMON_INC */
