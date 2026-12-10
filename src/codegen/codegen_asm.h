/* ========================================
   SUB Language - x86-64 Assembly Transpiler (GNU AS Intel Syntax)
   File: src/codegen/codegen_asm.h
   ======================================== */

#ifndef CODEGEN_ASM_H
#define CODEGEN_ASM_H

#include "sub_compiler.h"

/* Transpile a SUB AST into executable x86-64 assembly (.intel_syntax noprefix).
   Returns a newly allocated string, or NULL if the program uses constructs
   unsupported by the assembly backend (an error is printed to stderr). */
char* codegen_assembly(ASTNode *ast, const char *source);

#endif /* CODEGEN_ASM_H */
