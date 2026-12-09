/* =========================================================================
   SUB Language - x86-32 (i686) Assembly Acceleration Kernels
   -------------------------------------------------------------------------
   cdecl ABI (args on stack, return in eax or edx:eax for uint64_t).
   Strictly bounded by `rem` bytes (zero over-reads).
   ========================================================================= */

#include "native_asm_common.inc"

/* -------------------------------------------------------------------------
   uint32_t sub_asm_fnv1a_32(const void *data, size_t len)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_fnv1a_32
    movl    4(%esp), %ecx
    movl    8(%esp), %edx
    movl    $2166136261, %eax
    testl   %edx, %edx
    jz      2f
    addl    %ecx, %edx
    pushl   %ebx
.p2align 4
1:
    movzbl  (%ecx), %ebx
    xorl    %ebx, %eax
    imull   $16777619, %eax, %eax
    incl    %ecx
    cmpl    %edx, %ecx
    jb      1b
    popl    %ebx
2:
    ret
ASM_FUNC_END sub_asm_fnv1a_32

/* -------------------------------------------------------------------------
   uint64_t sub_asm_fnv1a_64(const void *data, size_t len)
   Returns low 32 bits in eax, high 32 bits in edx.
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_fnv1a_64
    pushl   %ebx
    pushl   %esi
    pushl   %edi
    movl    16(%esp), %esi
    movl    20(%esp), %edi
    movl    $0x84222325, %eax
    movl    $0xcbf29ce4, %edx
    testl   %edi, %edi
    jz      2f
    addl    %esi, %edi
.p2align 4
1:
    movzbl  (%esi), %ecx
    xorl    %ecx, %eax
    movl    %eax, %ecx
    movl    %edx, %ebx
    movl    $0x000001b3, %edx
    mull    %edx
    imull   $0x000001b3, %ebx, %ebx
    shll    $8, %ecx
    addl    %ebx, %edx
    addl    %ecx, %edx
    incl    %esi
    cmpl    %edi, %esi
    jb      1b
2:
    popl    %edi
    popl    %esi
    popl    %ebx
    ret
ASM_FUNC_END sub_asm_fnv1a_64

/* -------------------------------------------------------------------------
   void sub_asm_memcpy_fast(void *dst, const void *src, size_t n)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_memcpy_fast
    pushl   %edi
    pushl   %esi
    movl    12(%esp), %edi
    movl    16(%esp), %esi
    movl    20(%esp), %ecx
    cld
    movl    %ecx, %edx
    shrl    $2, %ecx
    rep     movsl
    movl    %edx, %ecx
    andl    $3, %ecx
    rep     movsb
    popl    %esi
    popl    %edi
    ret
ASM_FUNC_END sub_asm_memcpy_fast

/* -------------------------------------------------------------------------
   int sub_asm_memeq_fast(const void *a, const void *b, size_t n)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_memeq_fast
    pushl   %edi
    pushl   %esi
    movl    12(%esp), %esi
    movl    16(%esp), %edi
    movl    20(%esp), %ecx
    cld
    testl   %ecx, %ecx
    jz      1f
    repe    cmpsb
    jne     2f
1:
    movl    $1, %eax
    popl    %esi
    popl    %edi
    ret
2:
    xorl    %eax, %eax
    popl    %esi
    popl    %edi
    ret
ASM_FUNC_END sub_asm_memeq_fast

/* -------------------------------------------------------------------------
   size_t sub_asm_skip_hws(const char *p, size_t rem)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_skip_hws
    pushl   %ebx
    movl    8(%esp), %ecx
    movl    12(%esp), %edx
    xorl    %eax, %eax
1:
    cmpl    %edx, %eax
    jae     3f
    movzbl  (%ecx, %eax, 1), %ebx
    cmpl    $0x20, %ebx
    je      2f
    cmpl    $0x09, %ebx
    je      2f
    cmpl    $0x0d, %ebx
    jne     3f
2:
    incl    %eax
    jmp     1b
3:
    popl    %ebx
    ret
ASM_FUNC_END sub_asm_skip_hws

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_ident(const char *p, size_t rem)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_ident
    pushl   %ebx
    movl    8(%esp), %ecx
    movl    12(%esp), %edx
    xorl    %eax, %eax
1:
    cmpl    %edx, %eax
    jae     3f
    movzbl  (%ecx, %eax, 1), %ebx
    pushl   %edx
    movl    %ebx, %edx
    orl     $0x20, %edx
    subl    $0x61, %edx
    cmpl    $26, %edx
    popl    %edx
    jb      2f
    pushl   %edx
    leal    -0x30(%ebx), %edx
    cmpl    $10, %edx
    popl    %edx
    jb      2f
    cmpl    $0x5f, %ebx
    jne     3f
2:
    incl    %eax
    jmp     1b
3:
    popl    %ebx
    ret
ASM_FUNC_END sub_asm_scan_ident

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_eol(const char *p, size_t rem)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_eol
    pushl   %ebx
    movl    8(%esp), %ecx
    movl    12(%esp), %edx
    xorl    %eax, %eax
1:
    cmpl    %edx, %eax
    jae     2f
    movzbl  (%ecx, %eax, 1), %ebx
    cmpl    $0x0a, %ebx
    je      2f
    testl   %ebx, %ebx
    jz      2f
    incl    %eax
    jmp     1b
2:
    popl    %ebx
    ret
ASM_FUNC_END sub_asm_scan_eol

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_digits(const char *p, size_t rem)
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_digits
    pushl   %ebx
    movl    8(%esp), %ecx
    movl    12(%esp), %edx
    xorl    %eax, %eax
1:
    cmpl    %edx, %eax
    jae     2f
    movzbl  (%ecx, %eax, 1), %ebx
    subl    $0x30, %ebx
    cmpl    $10, %ebx
    jae     2f
    incl    %eax
    jmp     1b
2:
    popl    %ebx
    ret
ASM_FUNC_END sub_asm_scan_digits

ASM_GNU_STACK_NOTE
