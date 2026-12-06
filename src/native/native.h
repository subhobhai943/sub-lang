/* ========================================
   SUB Language - Native Backend Entry Point
   Supports direct static ELF machine-code generation (zero GCC/as/ld) for:
     x86_64-linux (amd64-linux), aarch64-linux (arm64-linux),
     arm32-linux (arm-linux, armv7-linux), riscv64-linux (riscv-linux),
     riscv32-linux, and x86-linux (i386-linux).
   ======================================== */

#ifndef SUB_NATIVE_H
#define SUB_NATIVE_H

#include "sub_compiler.h"
#include <stddef.h>

/* Direct host execution via the built-in static ELF backends is available on
   Linux hosts. Explicit --target <arch>-linux cross-compilation remains
   available on every host OS with zero C compiler or assembler dependency. */
#if defined(__linux__)
#define SUB_NATIVE_BACKEND 1
#else
#define SUB_NATIVE_BACKEND 0
#endif

/* Compile `program` straight to a static executable at `out_path`, with no
   assembler, linker, or C compiler involved. Returns 0 on success; on failure
   returns non-zero and writes the reason into `err`. */
int native_compile(ASTNode *program, const char *out_path,
                   char *err, size_t err_size);
int native_compile_target(ASTNode *program, const char *out_path,
                          char *err, size_t err_size, const char *target);

/* Returns the default native target string for the current host CPU, or NULL. */
const char *native_host_target(void);

#endif /* SUB_NATIVE_H */
