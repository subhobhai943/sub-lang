/* =========================================================================
   SUB Language - Multi-Architecture Assembly Kernel Dispatch Unit
   -------------------------------------------------------------------------
   Compiled directly by the target assembler (via `$(CC) -c`) into
   `src/native/native_asm_kernels.o`. Selects the hand-written `.S` file
   matching the target host CPU ISA automatically so native and cross
   builds require zero architecture-specific Makefile overrides.
   ========================================================================= */

#if defined(__x86_64__)
#  include "asm/native_asm_x86_64.S"
#elif defined(__aarch64__)
#  include "asm/native_asm_aarch64.S"
#elif defined(__riscv) && (__riscv_xlen == 64)
#  include "asm/native_asm_riscv64.S"
#elif defined(__arm__) && !defined(__thumb__)
#  include "asm/native_asm_arm32.S"
#elif defined(__i386__)
#  include "asm/native_asm_x86.S"
#else
/* Unknown / Thumb host: portable C11 implementations in native_asm.c are used. */
#  if defined(__ELF__) && defined(__linux__)
.section .note.GNU-stack,"",%progbits
#  endif
#endif
