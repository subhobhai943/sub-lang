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

/* Built-in retargetable machine-code backends are always available on all
   hosts (enabling both native builds and zero-toolchain cross-compilation). */
#define SUB_NATIVE_BACKEND 1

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
