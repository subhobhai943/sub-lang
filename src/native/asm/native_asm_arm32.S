/* =========================================================================
   SUB Language - ARM32 (ARMv7) Assembly Acceleration Kernels
   -------------------------------------------------------------------------
   AAPCS32 ABI (args in r0..r2, return in r0 or r0:r1 for uint64_t).
   Strictly bounded by `rem` bytes (zero over-reads).
   ========================================================================= */

#include "native_asm_common.inc"

.syntax unified
.arm

/* -------------------------------------------------------------------------
   uint32_t sub_asm_fnv1a_32(const void *data, size_t len)
   r0 = data, r1 = len -> r0 = hash
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_fnv1a_32
    ldr     r2, =0x811c9dc5
    cmp     r1, #0
    beq     2f
    add     r1, r0, r1
    ldr     r3, =0x01000193
1:
    ldrb    r12, [r0], #1
    eor     r2, r2, r12
    mul     r2, r2, r3
    cmp     r0, r1
    blo     1b
2:
    mov     r0, r2
    bx      lr
.ltorg
ASM_FUNC_END sub_asm_fnv1a_32

/* -------------------------------------------------------------------------
   uint64_t sub_asm_fnv1a_64(const void *data, size_t len)
   r0 = data, r1 = len -> r0 = hash_lo, r1 = hash_hi
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_fnv1a_64
    push    {r4-r7}
    mov     r2, r0
    add     r12, r0, r1
    ldr     r4, =0x84222325
    ldr     r5, =0xcbf29ce4
    cmp     r1, #0
    beq     2f
    ldr     r3, =0x000001b3
1:
    ldrb    r6, [r2], #1
    eor     r4, r4, r6
    umull   r6, r7, r4, r3
    mla     r7, r5, r3, r7
    add     r7, r7, r4, lsl #8
    mov     r4, r6
    mov     r5, r7
    cmp     r2, r12
    blo     1b
2:
    mov     r0, r4
    mov     r1, r5
    pop     {r4-r7}
    bx      lr
.ltorg
ASM_FUNC_END sub_asm_fnv1a_64

/* -------------------------------------------------------------------------
   void sub_asm_memcpy_fast(void *dst, const void *src, size_t n)
   r0 = dst, r1 = src, r2 = n
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_memcpy_fast
    cmp     r2, #0
    beq     4f
    cmp     r2, #16
    blo     2f
    orr     r3, r0, r1
    tst     r3, #3
    bne     2f
    push    {r4-r6}
    lsr     r12, r2, #4
1:
    ldmia   r1!, {r3-r6}
    stmia   r0!, {r3-r6}
    subs    r12, r12, #1
    bne     1b
    pop     {r4-r6}
    and     r2, r2, #15
2:
    cmp     r2, #0
    beq     4f
3:
    ldrb    r3, [r1], #1
    strb    r3, [r0], #1
    subs    r2, r2, #1
    bne     3b
4:
    bx      lr
ASM_FUNC_END sub_asm_memcpy_fast

/* -------------------------------------------------------------------------
   int sub_asm_memeq_fast(const void *a, const void *b, size_t n)
   r0 = a, r1 = b, r2 = n -> r0 = 1 if equal else 0
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_memeq_fast
    cmp     r2, #4
    blo     2f
    orr     r3, r0, r1
    tst     r3, #3
    bne     2f
1:
    ldr     r3, [r0], #4
    ldr     r12, [r1], #4
    cmp     r3, r12
    bne     5f
    sub     r2, r2, #4
    cmp     r2, #4
    bhs     1b
2:
    cmp     r2, #0
    beq     4f
3:
    ldrb    r3, [r0], #1
    ldrb    r12, [r1], #1
    cmp     r3, r12
    bne     5f
    subs    r2, r2, #1
    bne     3b
4:
    mov     r0, #1
    bx      lr
5:
    mov     r0, #0
    bx      lr
ASM_FUNC_END sub_asm_memeq_fast

/* -------------------------------------------------------------------------
   size_t sub_asm_skip_hws(const char *p, size_t rem)
   r0 = p, r1 = rem -> r0 = count
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_skip_hws
    mov     r2, #0
1:
    cmp     r2, r1
    bhs     3f
    ldrb    r3, [r0, r2]
    cmp     r3, #0x20
    beq     2f
    cmp     r3, #0x09
    beq     2f
    cmp     r3, #0x0d
    bne     3f
2:
    add     r2, r2, #1
    b       1b
3:
    mov     r0, r2
    bx      lr
ASM_FUNC_END sub_asm_skip_hws

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_ident(const char *p, size_t rem)
   r0 = p, r1 = rem -> r0 = count
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_ident
    mov     r2, #0
1:
    cmp     r2, r1
    bhs     3f
    ldrb    r3, [r0, r2]
    orr     r12, r3, #0x20
    sub     r12, r12, #0x61
    cmp     r12, #26
    blo     2f
    sub     r12, r3, #0x30
    cmp     r12, #10
    blo     2f
    cmp     r3, #0x5f
    bne     3f
2:
    add     r2, r2, #1
    b       1b
3:
    mov     r0, r2
    bx      lr
ASM_FUNC_END sub_asm_scan_ident

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_eol(const char *p, size_t rem)
   r0 = p, r1 = rem -> r0 = count
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_eol
    mov     r2, #0
1:
    cmp     r2, r1
    bhs     2f
    ldrb    r3, [r0, r2]
    cmp     r3, #0x0a
    beq     2f
    cmp     r3, #0
    beq     2f
    add     r2, r2, #1
    b       1b
2:
    mov     r0, r2
    bx      lr
ASM_FUNC_END sub_asm_scan_eol

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_digits(const char *p, size_t rem)
   r0 = p, r1 = rem -> r0 = count
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_digits
    mov     r2, #0
1:
    cmp     r2, r1
    bhs     2f
    ldrb    r3, [r0, r2]
    sub     r3, r3, #0x30
    cmp     r3, #10
    bhs     2f
    add     r2, r2, #1
    b       1b
2:
    mov     r0, r2
    bx      lr
ASM_FUNC_END sub_asm_scan_digits

ASM_GNU_STACK_NOTE
