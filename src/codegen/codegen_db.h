/* ============================================================================
 * SUB Language - Standalone C Codegen Runtime Emitter for Database Builtins
 * File: src/codegen/codegen_db.h
 * ============================================================================ */

#ifndef CODEGEN_DB_H
#define CODEGEN_DB_H

typedef void (*CodegenEmitFn)(void *ctx, const char *text);

void codegen_emit_db_runtime(CodegenEmitFn emit, void *ctx);

#endif /* CODEGEN_DB_H */
