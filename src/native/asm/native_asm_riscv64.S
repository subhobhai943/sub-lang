/* =========================================================================
   SUB Language - RISC-V 64 (RV64GC) Assembly Acceleration Kernels
   -------------------------------------------------------------------------
   Pure leaf functions using ONLY caller-saved registers (a0..a7, t0..t6).
   Strictly bounded by `rem` bytes (zero over-reads).
   ========================================================================= */

#include "native_asm_common.inc"

/* -------------------------------------------------------------------------
   uint32_t sub_asm_fnv1a_32(const void *data, size_t len)
   a0 = data, a1 = len -> a0 = hash
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_fnv1a_32
    li      t0, 0x811c9dc5
    beqz    a1, 2f
    add     a1, a0, a1
    li      t1, 0x01000193
1:
    lbu     t2, 0(a0)
    xor     t0, t0, t2
    mulw    t0, t0, t1
    addi    a0, a0, 1
    bltu    a0, a1, 1b
2:
    addiw   a0, t0, 0
    ret
ASM_FUNC_END sub_asm_fnv1a_32

/* -------------------------------------------------------------------------
   uint64_t sub_asm_fnv1a_64(const void *data, size_t len)
   a0 = data, a1 = len -> a0 = hash
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_fnv1a_64
    li      t0, 0xcbf29ce484222325
    beqz    a1, 2f
    add     a1, a0, a1
    li      t1, 0x00000100000001b3
1:
    lbu     t2, 0(a0)
    xor     t0, t0, t2
    mul     t0, t0, t1
    addi    a0, a0, 1
    bltu    a0, a1, 1b
2:
    mv      a0, t0
    ret
ASM_FUNC_END sub_asm_fnv1a_64

/* -------------------------------------------------------------------------
   void sub_asm_memcpy_fast(void *dst, const void *src, size_t n)
   a0 = dst, a1 = src, a2 = n
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_memcpy_fast
    beqz    a2, 4f
    li      t0, 16
    bltu    a2, t0, 2f
    or      t1, a0, a1
    andi    t1, t1, 7
    bnez    t1, 2f
    srli    t2, a2, 4
1:
    ld      t3, 0(a1)
    ld      t4, 8(a1)
    sd      t3, 0(a0)
    sd      t4, 8(a0)
    addi    a1, a1, 16
    addi    a0, a0, 16
    addi    t2, t2, -1
    bnez    t2, 1b
    andi    a2, a2, 15
2:
    beqz    a2, 4f
3:
    lbu     t3, 0(a1)
    sb      t3, 0(a0)
    addi    a1, a1, 1
    addi    a0, a0, 1
    addi    a2, a2, -1
    bnez    a2, 3b
4:
    ret
ASM_FUNC_END sub_asm_memcpy_fast

/* -------------------------------------------------------------------------
   int sub_asm_memeq_fast(const void *a, const void *b, size_t n)
   a0 = a, a1 = b, a2 = n -> a0 = 1 if equal else 0
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_memeq_fast
    li      t0, 8
    bltu    a2, t0, 2f
    or      t1, a0, a1
    andi    t1, t1, 7
    bnez    t1, 2f
    srli    t2, a2, 3
1:
    ld      t3, 0(a0)
    ld      t4, 0(a1)
    bne     t3, t4, 5f
    addi    a0, a0, 8
    addi    a1, a1, 8
    addi    t2, t2, -1
    bnez    t2, 1b
    andi    a2, a2, 7
2:
    beqz    a2, 4f
3:
    lbu     t3, 0(a0)
    lbu     t4, 0(a1)
    bne     t3, t4, 5f
    addi    a0, a0, 1
    addi    a1, a1, 1
    addi    a2, a2, -1
    bnez    a2, 3b
4:
    li      a0, 1
    ret
5:
    li      a0, 0
    ret
ASM_FUNC_END sub_asm_memeq_fast

/* -------------------------------------------------------------------------
   size_t sub_asm_skip_hws(const char *p, size_t rem)
   a0 = p, a1 = rem -> a0 = count
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_skip_hws
    li      t0, 0
    li      t2, 0x20
    li      t3, 0x09
    li      t4, 0x0d
1:
    bgeu    t0, a1, 3f
    add     t5, a0, t0
    lbu     t1, 0(t5)
    beq     t1, t2, 2f
    beq     t1, t3, 2f
    bne     t1, t4, 3f
2:
    addi    t0, t0, 1
    j       1b
3:
    mv      a0, t0
    ret
ASM_FUNC_END sub_asm_skip_hws

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_ident(const char *p, size_t rem)
   a0 = p, a1 = rem -> a0 = count
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_ident
    li      t0, 0
    li      t3, 26
    li      t4, 10
    li      t5, 0x5f
1:
    bgeu    t0, a1, 3f
    add     t6, a0, t0
    lbu     t1, 0(t6)
    ori     t2, t1, 0x20
    addi    t2, t2, -0x61
    bltu    t2, t3, 2f
    addi    t2, t1, -0x30
    bltu    t2, t4, 2f
    bne     t1, t5, 3f
2:
    addi    t0, t0, 1
    j       1b
3:
    mv      a0, t0
    ret
ASM_FUNC_END sub_asm_scan_ident

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_eol(const char *p, size_t rem)
   a0 = p, a1 = rem -> a0 = count
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_eol
    li      t0, 0
    li      t2, 0x0a
1:
    bgeu    t0, a1, 2f
    add     t3, a0, t0
    lbu     t1, 0(t3)
    beq     t1, t2, 2f
    beqz    t1, 2f
    addi    t0, t0, 1
    j       1b
2:
    mv      a0, t0
    ret
ASM_FUNC_END sub_asm_scan_eol

/* -------------------------------------------------------------------------
   size_t sub_asm_scan_digits(const char *p, size_t rem)
   a0 = p, a1 = rem -> a0 = count
   ------------------------------------------------------------------------- */
ASM_FUNC_BEGIN sub_asm_scan_digits
    li      t0, 0
    li      t2, 10
1:
    bgeu    t0, a1, 2f
    add     t3, a0, t0
    lbu     t1, 0(t3)
    addi    t1, t1, -0x30
    bgeu    t1, t2, 2f
    addi    t0, t0, 1
    j       1b
2:
    mv      a0, t0
    ret
ASM_FUNC_END sub_asm_scan_digits

ASM_GNU_STACK_NOTE
