#ifndef SUB_CODEGEN_JSON_H
#define SUB_CODEGEN_JSON_H

typedef void (*SubJsonEmitFn)(void *ctx, const char *text);

void codegen_emit_json_runtime(SubJsonEmitFn emit, void *ctx);

#endif
