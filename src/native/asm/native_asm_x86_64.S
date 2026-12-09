/* =========================================================================
   SUB Language - x86-64 Assembly Acceleration Kernels (Baseline + SSE2)
   -------------------------------------------------------------------------
   Strict portability guarantee:
     - Uses ONLY baseline x86-64 + SSE2 instructions (ZERO AVX/AVX2/BMI/POPCNT).
     - Pure leaf functions using ONLY volatile registers on BOTH System V
       AMD64 ABI (Linux/macOS/FreeBSD) AND Microsoft x64 ABI (Windows MinGW):
         * GPRs: rax, ARG1, ARG2, ARG3, SCR1, SCR2, SCR3
         * XMMs: xmm0..xmm5 (all volatile on both SysV and Win64)
     - Every scanning kernel respects the explicit `rem` byte bound so it
       never reads past the caller's buffer (page-safe & ASan-clean).
   ========================================================================= */

#include "native_asm_common.inc"

#if defined(_WIN32) || defined(__CYGWIN__)
/* Microsoft x64 ABI: args in rcx, rdx, r8; r9/r10/r11 volatile */
#  define ARG1   %rcx
#  define ARG2   %rdx
#  define ARG3   %r8
#  define SCR1   %r9
#  define SCR1D  %r9d
#  define SCR2   %r10
#  define SCR2D  %r10d
#  define SCR3   %r11
#  define SCR3D  %r11d
#else
/* System V AMD64 ABI: args in rdi, rsi, rdx; rcx/r8/r9 volatile */
#  define ARG1   %rdi
#  define ARG2   %rsi
#  define ARG3   %rdx
#  define SCR1   %rcx
#  define SCR1D  %ecx
#  define SCR2   %r8
#  define SCR2D  %r8d
#  define SCR3   %r9
#  define SCR3D  %r9d
#endif

/* -------------------------------------------------------------------------
   16-byte aligned SSE2 vector constants
   ------------------------------------------------------------------------- */
ASM_RODATA
.p2align 4
ASM_LOCAL(k_sp):
    .byte 0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20
ASM_LOCAL(k_tb):
    .byte 0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09,0x09
ASM_LOCAL(k_cr):
    .byte 0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d
ASM_LOCAL(k_nl):
    .byte 0x0a,0x0a,0x0a,0x0a,0x0a,0x0a,0x0a,0x0a,0x0a,0x0a,0x0a,0x0a,0x0a,0x0a,0x0a,0x0a
ASM_LOCAL(k_60):
    .byte 0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x60
ASM_LOCAL(k_7b):
    .byte 0x7b,0x7b,0x7b,0x7b,0x7b,0x7b,0x7b,0x7b,0x7b,0x7b,0x7b,0x7b,0x7b,0x7b,0x7b,0x7b
ASM_LOCAL(k_2f):
    .byte 0x2f,0x2f,0x2f,0x2f,0x2f,0x2f,0x2f,0x2f,0x2f,0x2f,0x2f,0x2f,0x2f,0x2f,0x2f,0x2f
ASM_LOCAL(k_3a):
    .byte 0x3a,0x3a,0x3a,0x3a,0x3a,0x3a,0x3a,0x3a,0x3a,0x3a,0x3a,0x3a,0x3a,0x3a,0x3a,0x3a
ASM_LOCAL(k_5f):
    .byte 0x5f,0x5f,0x5f,0x5f,0x5f,0x5f,0x5f,0x5f,0x5f,0x5f,0x5f,0x5f,0x5f,0x5f,0x5f,0x5f

/* -------------------------------------------------------------------------
   uint32_t sub_asm_fnv1a_32(const void *data, size_t len)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_fnv1a_32
    movl    $2166136261, %eax
    testq   ARG2, ARG2
    jz      2f
    addq    ARG1, ARG2
.p2align 4
1:
    movzbl  (ARG1), SCR1D
    xorl    SCR1D, %eax
    imull   $16777619, %eax, %eax
    incq    ARG1
    cmpq    ARG2, ARG1
    jb      1b
2:
    ret
ASM_FUNC_END sub_asm_fnv1a_32

/* -------------------------------------------------------------------------
   uint64_t sub_asm_fnv1a_64(const void *data, size_t len)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_fnv1a_64
    movabsq $0xcbf29ce484222325, %rax
    testq   ARG2, ARG2
    jz      2f
    addq    ARG1, ARG2
    movabsq $0x00000100000001b3, SCR2
.p2align 4
1:
    movzbq  (ARG1), SCR1
    xorq    SCR1, %rax
    imulq   SCR2, %rax
    incq    ARG1
    cmpq    ARG2, ARG1
    jb      1b
2:
    ret
ASM_FUNC_END sub_asm_fnv1a_64

/* -------------------------------------------------------------------------
   void sub_asm_memcpy_fast(void *dst, const void *src, size_t n)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_memcpy_fast
    testq   ARG3, ARG3
    jz      9f
    cmpq    $64, ARG3
    jb      2f
    movq    ARG3, SCR1
    shrq    $6, SCR1
.p2align 4
1:
    movdqu  (ARG2), %xmm0
    movdqu  16(ARG2), %xmm1
    movdqu  32(ARG2), %xmm2
    movdqu  48(ARG2), %xmm3
    movdqu  %xmm0, (ARG1)
    movdqu  %xmm1, 16(ARG1)
    movdqu  %xmm2, 32(ARG1)
    movdqu  %xmm3, 48(ARG1)
    addq    $64, ARG2
    addq    $64, ARG1
    decq    SCR1
    jnz     1b
    andq    $63, ARG3
2:
    cmpq    $16, ARG3
    jb      4f
.p2align 4
3:
    movdqu  (ARG2), %xmm0
    movdqu  %xmm0, (ARG1)
    addq    $16, ARG2
    addq    $16, ARG1
    subq    $16, ARG3
    cmpq    $16, ARG3
    jae     3b
4:
    cmpq    $8, ARG3
    jb      5f
    movq    (ARG2), SCR1
    movq    SCR1, (ARG1)
    addq    $8, ARG2
    addq    $8, ARG1
    subq    $8, ARG3
5:
    cmpq    $4, ARG3
    jb      6f
    movl    (ARG2), SCR1D
    movl    SCR1D, (ARG1)
    addq    $4, ARG2
    addq    $4, ARG1
    subq    $4, ARG3
6:
    testq   ARG3, ARG3
    jz      9f
7:
    movb    (ARG2), %al
    movb    %al, (ARG1)
    incq    ARG2
    incq    ARG1
    decq    ARG3
    jnz     7b
9:
    ret
ASM_FUNC_END sub_asm_memcpy_fast

/* -------------------------------------------------------------------------
   int sub_asm_memeq_fast(const void *a, const void *b, size_t n)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_memeq_fast
    cmpq    $16, ARG3
    jb      2f
    movq    ARG3, SCR1
    shrq    $4, SCR1
.p2align 4
1:
    movdqu  (ARG1), %xmm0
    movdqu  (ARG2), %xmm1
    pcmpeqb %xmm1, %xmm0
    pmovmskb %xmm0, %eax
    cmpl    $0xFFFF, %eax
    jne     8f
    addq    $16, ARG1
    addq    $16, ARG2
    decq    SCR1
    jnz     1b
    andq    $15, ARG3
2:
    cmpq    $8, ARG3
    jb      3f
    movq    (ARG1), SCR1
    cmpq    (ARG2), SCR1
    jne     8f
    addq    $8, ARG1
    addq    $8, ARG2
    subq    $8, ARG3
3:
    cmpq    $4, ARG3
    jb      4f
    movl    (ARG1), SCR1D
    cmpl    (ARG2), SCR1D
    jne     8f
    addq    $4, ARG1
    addq    $4, ARG2
    subq    $4, ARG3
4:
    testq   ARG3, ARG3
    jz      7f
5:
    movzbl  (ARG1), %eax
    movzbl  (ARG2), SCR1D
    cmpl    SCR1D, %eax
    jne     8f
    incq    ARG1
    incq    ARG2
    decq    ARG3
    jnz     5b
7:
    movl    $1, %eax
    ret
8:
    xorl    %eax, %eax
    ret
ASM_FUNC_END sub_asm_memeq_fast

/* -------------------------------------------------------------------------
   size_t sub_asm_skip_hws(const char *p, size_t rem)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_skip_hws
    xorl    %eax, %eax
    cmpq    $16, ARG2
    jb      3f
    leaq    -16(ARG2), SCR1
    movdqa  ASM_LOCAL(k_sp)(%rip), %xmm3
    movdqa  ASM_LOCAL(k_tb)(%rip), %xmm4
    movdqa  ASM_LOCAL(k_cr)(%rip), %xmm5
.p2align 4
1:
    movdqu  (ARG1, %rax, 1), %xmm0
    movdqa  %xmm0, %xmm1
    movdqa  %xmm0, %xmm2
    pcmpeqb %xmm3, %xmm0
    pcmpeqb %xmm4, %xmm1
    pcmpeqb %xmm5, %xmm2
    por     %xmm1, %xmm0
    por     %xmm2, %xmm0
    pmovmskb %xmm0, SCR2D
    xorl    $0xFFFF, SCR2D
    jnz     2f
    addq    $16, %rax
    cmpq    SCR1, %rax
    jbe     1b
    jmp     3f
2:
    bsfl    SCR2D, SCR2D
    movl    SCR2D, SCR2D
    addq    SCR2, %rax
    ret
3:
    cmpq    ARG2, %rax
    jae     6f
4:
    movzbl  (ARG1, %rax, 1), SCR2D
    cmpl    $0x20, SCR2D
    je      5f
    cmpl    $0x09, SCR2D
    je      5f
    cmpl    $0x0D, SCR2D
    jne     6f
5:
    incq    %rax
    cmpq    ARG2, %rax
    jb      4b
6:
    ret
ASM_FUNC_END sub_asm_skip_hws

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_ident(const char *p, size_t rem)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_ident
    xorl    %eax, %eax
    cmpq    $16, ARG2
    jb      3f
    leaq    -16(ARG2), SCR1
.p2align 4
1:
    movdqu  (ARG1, %rax, 1), %xmm0
    /* Alpha: (c | 0x20) in ('a'..'z') == signed (0x60, 0x7B) */
    movdqa  %xmm0, %xmm1
    por     ASM_LOCAL(k_sp)(%rip), %xmm1
    movdqa  %xmm1, %xmm2
    pcmpgtb ASM_LOCAL(k_60)(%rip), %xmm2
    movdqa  ASM_LOCAL(k_7b)(%rip), %xmm3
    pcmpgtb %xmm1, %xmm3
    pand    %xmm3, %xmm2
    /* Digit: c in ('0'..'9') == signed (0x2F, 0x3A) */
    movdqa  %xmm0, %xmm4
    pcmpgtb ASM_LOCAL(k_2f)(%rip), %xmm4
    movdqa  ASM_LOCAL(k_3a)(%rip), %xmm5
    pcmpgtb %xmm0, %xmm5
    pand    %xmm5, %xmm4
    por     %xmm4, %xmm2
    /* Underscore: c == 0x5F */
    pcmpeqb ASM_LOCAL(k_5f)(%rip), %xmm0
    por     %xmm0, %xmm2
    /* Stop at first non-ident lane */
    pmovmskb %xmm2, SCR2D
    xorl    $0xFFFF, SCR2D
    jnz     2f
    addq    $16, %rax
    cmpq    SCR1, %rax
    jbe     1b
    jmp     3f
2:
    bsfl    SCR2D, SCR2D
    movl    SCR2D, SCR2D
    addq    SCR2, %rax
    ret
3:
    cmpq    ARG2, %rax
    jae     6f
4:
    movzbl  (ARG1, %rax, 1), SCR2D
    movl    SCR2D, SCR3D
    orl     $0x20, SCR3D
    subl    $0x61, SCR3D
    cmpl    $26, SCR3D
    jb      5f
    leal    -0x30(SCR2D), SCR3D
    cmpl    $10, SCR3D
    jb      5f
    cmpl    $0x5F, SCR2D
    jne     6f
5:
    incq    %rax
    cmpq    ARG2, %rax
    jb      4b
6:
    ret
ASM_FUNC_END sub_asm_scan_ident

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_eol(const char *p, size_t rem)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_eol
    xorl    %eax, %eax
    cmpq    $16, ARG2
    jb      3f
    leaq    -16(ARG2), SCR1
    movdqa  ASM_LOCAL(k_nl)(%rip), %xmm2
    pxor    %xmm3, %xmm3
.p2align 4
1:
    movdqu  (ARG1, %rax, 1), %xmm0
    movdqa  %xmm0, %xmm1
    pcmpeqb %xmm2, %xmm0
    pcmpeqb %xmm3, %xmm1
    por     %xmm1, %xmm0
    pmovmskb %xmm0, SCR2D
    testl   SCR2D, SCR2D
    jnz     2f
    addq    $16, %rax
    cmpq    SCR1, %rax
    jbe     1b
    jmp     3f
2:
    bsfl    SCR2D, SCR2D
    movl    SCR2D, SCR2D
    addq    SCR2, %rax
    ret
3:
    cmpq    ARG2, %rax
    jae     5f
4:
    movzbl  (ARG1, %rax, 1), SCR2D
    cmpl    $0x0A, SCR2D
    je      5f
    testl   SCR2D, SCR2D
    jz      5f
    incq    %rax
    cmpq    ARG2, %rax
    jb      4b
5:
    ret
ASM_FUNC_END sub_asm_scan_eol

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_digits(const char *p, size_t rem)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_digits
    xorl    %eax, %eax
    cmpq    $16, ARG2
    jb      3f
    leaq    -16(ARG2), SCR1
    movdqa  ASM_LOCAL(k_2f)(%rip), %xmm3
    movdqa  ASM_LOCAL(k_3a)(%rip), %xmm4
.p2align 4
1:
    movdqu  (ARG1, %rax, 1), %xmm0
    movdqa  %xmm0, %xmm1
    pcmpgtb %xmm3, %xmm1
    movdqa  %xmm4, %xmm2
    pcmpgtb %xmm0, %xmm2
    pand    %xmm2, %xmm1
    pmovmskb %xmm1, SCR2D
    xorl    $0xFFFF, SCR2D
    jnz     2f
    addq    $16, %rax
    cmpq    SCR1, %rax
    jbe     1b
    jmp     3f
2:
    bsfl    SCR2D, SCR2D
    movl    SCR2D, SCR2D
    addq    SCR2, %rax
    ret
3:
    cmpq    ARG2, %rax
    jae     5f
4:
    movzbl  (ARG1, %rax, 1), SCR2D
    subl    $0x30, SCR2D
    cmpl    $10, SCR2D
    jae     5f
    incq    %rax
    cmpq    ARG2, %rax
    jb      4b
5:
    ret
ASM_FUNC_END sub_asm_scan_digits

ASM_GNU_STACK_NOTE
