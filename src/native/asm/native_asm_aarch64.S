/* =========================================================================
   SUB Language - AArch64 (ARM64) Assembly Acceleration Kernels (ARMv8+NEON)
   -------------------------------------------------------------------------
   Works identically on Linux ARM64 (ELF) and macOS Apple Silicon (Mach-O):
     - Pure leaf functions using ONLY caller-saved GPRs (x0..x7) and
       caller-saved NEON registers (v0..v7, v16..v19).
     - Never touches x18 (Apple platform register) or callee-saved v8..v15.
     - Strictly bounded by `rem` bytes (zero over-reads).
   ========================================================================= */

#include "native_asm_common.inc"

/* -------------------------------------------------------------------------
   uint32_t sub_asm_fnv1a_32(const void *data, size_t len)
   x0 = data, x1 = len -> w0 = hash
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_fnv1a_32
    movz    w3, #0x9dc5
    movk    w3, #0x811c, lsl #16
    cbz     x1, 2f
    add     x1, x0, x1
    movz    w4, #0x0193
    movk    w4, #0x0100, lsl #16
1:
    ldrb    w5, [x0], #1
    eor     w3, w3, w5
    mul     w3, w3, w4
    cmp     x0, x1
    b.lo    1b
2:
    mov     w0, w3
    ret
ASM_FUNC_END sub_asm_fnv1a_32

/* -------------------------------------------------------------------------
   uint64_t sub_asm_fnv1a_64(const void *data, size_t len)
   x0 = data, x1 = len -> x0 = hash
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_fnv1a_64
    movz    x3, #0x2325
    movk    x3, #0x8422, lsl #16
    movk    x3, #0x9ce4, lsl #32
    movk    x3, #0xcbf2, lsl #48
    cbz     x1, 2f
    add     x1, x0, x1
    movz    x4, #0x01b3
    movk    x4, #0x0100, lsl #32
1:
    ldrb    w5, [x0], #1
    eor     x3, x3, x5
    mul     x3, x3, x4
    cmp     x0, x1
    b.lo    1b
2:
    mov     x0, x3
    ret
ASM_FUNC_END sub_asm_fnv1a_64

/* -------------------------------------------------------------------------
   void sub_asm_memcpy_fast(void *dst, const void *src, size_t n)
   x0 = dst, x1 = src, x2 = n
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_memcpy_fast
    cbz     x2, 5f
    cmp     x2, #32
    b.lo    2f
    lsr     x3, x2, #5
1:
    ldp     x4, x5, [x1], #16
    ldp     x6, x7, [x1], #16
    stp     x4, x5, [x0], #16
    stp     x6, x7, [x0], #16
    subs    x3, x3, #1
    b.ne    1b
    and     x2, x2, #31
2:
    cmp     x2, #16
    b.lo    3f
    ldp     x4, x5, [x1], #16
    stp     x4, x5, [x0], #16
    sub     x2, x2, #16
3:
    cbz     x2, 5f
4:
    ldrb    w4, [x1], #1
    strb    w4, [x0], #1
    subs    x2, x2, #1
    b.ne    4b
5:
    ret
ASM_FUNC_END sub_asm_memcpy_fast

/* -------------------------------------------------------------------------
   int sub_asm_memeq_fast(const void *a, const void *b, size_t n)
   x0 = a, x1 = b, x2 = n -> w0 = 1 if equal else 0
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_memeq_fast
    cmp     x2, #16
    b.lo    2f
    lsr     x3, x2, #4
1:
    ldr     q0, [x0], #16
    ldr     q1, [x1], #16
    cmeq    v0.16b, v0.16b, v1.16b
    uminv   b0, v0.16b
    umov    w4, v0.b[0]
    cmp     w4, #0xff
    b.ne    5f
    subs    x3, x3, #1
    b.ne    1b
    and     x2, x2, #15
2:
    cbz     x2, 4f
3:
    ldrb    w4, [x0], #1
    ldrb    w5, [x1], #1
    cmp     w4, w5
    b.ne    5f
    subs    x2, x2, #1
    b.ne    3b
4:
    mov     w0, #1
    ret
5:
    mov     w0, #0
    ret
ASM_FUNC_END sub_asm_memeq_fast

/* -------------------------------------------------------------------------
   size_t sub_asm_skip_hws(const char *p, size_t rem)
   x0 = p, x1 = rem -> x0 = count
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_skip_hws
    mov     x2, #0
    cmp     x1, #16
    b.lo    2f
    sub     x3, x1, #16
    movi    v4.16b, #0x20
    movi    v5.16b, #0x09
    movi    v6.16b, #0x0d
1:
    ldr     q0, [x0, x2]
    cmeq    v1.16b, v0.16b, v4.16b
    cmeq    v2.16b, v0.16b, v5.16b
    cmeq    v3.16b, v0.16b, v6.16b
    orr     v1.16b, v1.16b, v2.16b
    orr     v1.16b, v1.16b, v3.16b
    uminv   b1, v1.16b
    umov    w4, v1.b[0]
    cmp     w4, #0xff
    b.ne    2f
    add     x2, x2, #16
    cmp     x2, x3
    b.ls    1b
2:
    cmp     x2, x1
    b.hs    5f
3:
    ldrb    w4, [x0, x2]
    cmp     w4, #0x20
    b.eq    4f
    cmp     w4, #0x09
    b.eq    4f
    cmp     w4, #0x0d
    b.ne    5f
4:
    add     x2, x2, #1
    cmp     x2, x1
    b.lo    3b
5:
    mov     x0, x2
    ret
ASM_FUNC_END sub_asm_skip_hws

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_ident(const char *p, size_t rem)
   x0 = p, x1 = rem -> x0 = count
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_ident
    mov     x2, #0
    cmp     x1, #16
    b.lo    2f
    sub     x3, x1, #16
    movi    v4.16b, #0x20
    movi    v5.16b, #0x60
    movi    v6.16b, #0x7b
    movi    v7.16b, #0x2f
    movi    v16.16b, #0x3a
    movi    v17.16b, #0x5f
1:
    ldr     q0, [x0, x2]
    orr     v1.16b, v0.16b, v4.16b
    cmgt    v2.16b, v1.16b, v5.16b
    cmgt    v3.16b, v6.16b, v1.16b
    and     v2.16b, v2.16b, v3.16b
    cmgt    v18.16b, v0.16b, v7.16b
    cmgt    v19.16b, v16.16b, v0.16b
    and     v18.16b, v18.16b, v19.16b
    orr     v2.16b, v2.16b, v18.16b
    cmeq    v3.16b, v0.16b, v17.16b
    orr     v2.16b, v2.16b, v3.16b
    uminv   b2, v2.16b
    umov    w4, v2.b[0]
    cmp     w4, #0xff
    b.ne    2f
    add     x2, x2, #16
    cmp     x2, x3
    b.ls    1b
2:
    cmp     x2, x1
    b.hs    5f
3:
    ldrb    w4, [x0, x2]
    orr     w5, w4, #0x20
    sub     w5, w5, #0x61
    cmp     w5, #26
    b.lo    4f
    sub     w5, w4, #0x30
    cmp     w5, #10
    b.lo    4f
    cmp     w4, #0x5f
    b.ne    5f
4:
    add     x2, x2, #1
    cmp     x2, x1
    b.lo    3b
5:
    mov     x0, x2
    ret
ASM_FUNC_END sub_asm_scan_ident

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_eol(const char *p, size_t rem)
   x0 = p, x1 = rem -> x0 = count
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_eol
    mov     x2, #0
    cmp     x1, #16
    b.lo    2f
    sub     x3, x1, #16
    movi    v4.16b, #0x0a
    movi    v5.16b, #0x00
1:
    ldr     q0, [x0, x2]
    cmeq    v1.16b, v0.16b, v4.16b
    cmeq    v2.16b, v0.16b, v5.16b
    orr     v1.16b, v1.16b, v2.16b
    umaxv   b1, v1.16b
    umov    w4, v1.b[0]
    cbnz    w4, 2f
    add     x2, x2, #16
    cmp     x2, x3
    b.ls    1b
2:
    cmp     x2, x1
    b.hs    4f
3:
    ldrb    w4, [x0, x2]
    cmp     w4, #0x0a
    b.eq    4f
    cbz     w4, 4f
    add     x2, x2, #1
    cmp     x2, x1
    b.lo    3b
4:
    mov     x0, x2
    ret
ASM_FUNC_END sub_asm_scan_eol

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_digits(const char *p, size_t rem)
   x0 = p, x1 = rem -> x0 = count
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_digits
    mov     x2, #0
    cmp     x1, #16
    b.lo    2f
    sub     x3, x1, #16
    movi    v4.16b, #0x2f
    movi    v5.16b, #0x3a
1:
    ldr     q0, [x0, x2]
    cmgt    v1.16b, v0.16b, v4.16b
    cmgt    v2.16b, v5.16b, v0.16b
    and     v1.16b, v1.16b, v2.16b
    uminv   b1, v1.16b
    umov    w4, v1.b[0]
    cmp     w4, #0xff
    b.ne    2f
    add     x2, x2, #16
    cmp     x2, x3
    b.ls    1b
2:
    cmp     x2, x1
    b.hs    4f
3:
    ldrb    w4, [x0, x2]
    sub     w4, w4, #0x30
    cmp     w4, #10
    b.hs    4f
    add     x2, x2, #1
    cmp     x2, x1
    b.lo    3b
4:
    mov     x0, x2
    ret
ASM_FUNC_END sub_asm_scan_digits

ASM_GNU_STACK_NOTE
