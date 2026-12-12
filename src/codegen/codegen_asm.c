/* ========================================
   SUB Language - x86-64 Assembly Transpiler
   Emits clean, PIE-safe GNU AS Intel-syntax (.intel_syntax noprefix)
   for x86-64 System V ABI (Linux / WSL / BSD), assemble+link with:
       gcc output.s -o output -lm && ./output
   File: src/codegen/codegen_asm.c
   ======================================== */

#define _GNU_SOURCE
#include "codegen_asm.h"
#include "codegen_infer.h"
#include "codegen_switch.h"
#include "codegen_globals.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Dynamic string buffer ---- */

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} AsmSB;

static AsmSB* asb_new(void) {
    AsmSB *s = (AsmSB*)malloc(sizeof(AsmSB));
    if (!s) return NULL;
    s->cap = 4096;
    s->len = 0;
    s->buf = (char*)malloc(s->cap);
    if (!s->buf) { free(s); return NULL; }
    s->buf[0] = '\0';
    return s;
}

static void asb_free(AsmSB *s) {
    if (!s) return;
    free(s->buf);
    free(s);
}

static char* asb_take(AsmSB *s) {
    if (!s) return NULL;
    char *r = s->buf;
    free(s);
    return r;
}

static void asb_fmt(AsmSB *s, const char *fmt, ...) {
    if (!s) return;
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) { va_end(ap2); return; }
    if (s->len + (size_t)need + 1 > s->cap) {
        size_t ncap = s->cap * 2;
        while (ncap < s->len + (size_t)need + 1) ncap *= 2;
        char *nb = (char*)realloc(s->buf, ncap);
        if (!nb) { va_end(ap2); return; }
        s->buf = nb;
        s->cap = ncap;
    }
    vsnprintf(s->buf + s->len, s->cap - s->len, fmt, ap2);
    s->len += (size_t)need;
    va_end(ap2);
}

static ASTNode* asm_block_first(ASTNode *node) {
    if (!node) return NULL;
    if (node->body) return node->body;
    if (node->children && node->child_count > 0) return node->children[0];
    if (node->left) return node->left;
    return NULL;
}

/* ---- Lexical scope & stack slot tracking ---- */

#define ASM_MAX_SLOTS 512
#define ASM_MAX_BREAK 128

typedef struct {
    char     name[128];
    int      offset;      /* positive offset from rbp: [rbp - offset] */
    int      scope_depth;
    DataType type;
} LocalSlot;

typedef struct {
    AsmSB      *text;
    AsmSB      *rodata;
    AsmSB      *bss;
    Globals     globals;
    char        gnames[GLOBALS_MAX][128];
    DataType    gtypes[GLOBALS_MAX];
    int         nglobals;

    LocalSlot   slots[ASM_MAX_SLOTS];
    int         nslots;
    int         next_slot_off;   /* next available [rbp - off] (8, 16, ...) */
    int         max_frame_off;   /* highest offset allocated in current fn */
    int         scope_depth;
    int         in_function;
    int         sp_delta;        /* bytes pushed since prologue (for 16B alignment) */

    int         next_lbl;
    int         next_str;
    int         next_flt;

    int         break_lbls[ASM_MAX_BREAK];
    int         break_depth;
    int         cont_lbls[ASM_MAX_BREAK];
    int         cont_depth;

    /* Helper usage flags to keep emitted assembly compact */
    int         need_strcat;
    int         need_i2s;
    int         need_f2s;
    int         need_b2s;
    int         need_divzero;
    int         need_modzero;
    int         need_upper;
    int         need_lower;
    int         need_trim;
    int         need_substr;
    int         need_char_at;
    int         need_contains;
    int         need_starts_with;
    int         need_ends_with;
    int         need_index_of;
    int         need_replace;
    int         need_int_from_str;
    int         need_flt_from_str;
    int         need_ipow;
} AsmCtx;

static int asm_lbl(AsmCtx *C) { return C->next_lbl++; }

static void asm_sanitize_sym(const char *raw, char *out, size_t n) {
    if (!raw || !raw[0]) { snprintf(out, n, "anon"); return; }
    size_t j = 0;
    for (size_t i = 0; raw[i] && j + 1 < n; i++) {
        unsigned char c = (unsigned char)raw[i];
        out[j++] = (isalnum(c) || c == '_') ? (char)c : '_';
    }
    out[j] = '\0';
}

static int asm_find_global(AsmCtx *C, const char *name) {
    if (!name) return -1;
    for (int i = 0; i < C->nglobals; i++)
        if (strcmp(C->gnames[i], name) == 0) return i;
    return -1;
}

static int asm_ensure_global(AsmCtx *C, const char *name, DataType dt) {
    if (!name) return -1;
    int idx = asm_find_global(C, name);
    if (idx >= 0) {
        if ((C->gtypes[idx] == TYPE_UNKNOWN || C->gtypes[idx] == TYPE_AUTO) &&
            dt != TYPE_UNKNOWN && dt != TYPE_AUTO)
            C->gtypes[idx] = dt;
        return idx;
    }
    if (C->nglobals >= GLOBALS_MAX) return -1;
    idx = C->nglobals++;
    snprintf(C->gnames[idx], sizeof(C->gnames[idx]), "%s", name);
    C->gtypes[idx] = dt;
    char sym[128];
    asm_sanitize_sym(name, sym, sizeof(sym));
    asb_fmt(C->bss, "gvar_%s:\n    .quad 0\n", sym);
    return idx;
}

static int asm_find_local(AsmCtx *C, const char *name) {
    if (!name) return -1;
    for (int i = C->nslots - 1; i >= 0; i--)
        if (strcmp(C->slots[i].name, name) == 0) return i;
    return -1;
}

static int asm_alloc_temp_slot(AsmCtx *C) {
    C->next_slot_off += 8;
    if (C->next_slot_off > C->max_frame_off)
        C->max_frame_off = C->next_slot_off;
    return C->next_slot_off;
}

static int asm_declare_local(AsmCtx *C, const char *name, DataType dt) {
    /* Reuse same slot if re-declared in the exact same scope depth */
    for (int i = C->nslots - 1; i >= 0; i--) {
        if (C->slots[i].scope_depth < C->scope_depth) break;
        if (strcmp(C->slots[i].name, name) == 0) {
            if (dt != TYPE_UNKNOWN && dt != TYPE_AUTO) C->slots[i].type = dt;
            return C->slots[i].offset;
        }
    }
    int off = asm_alloc_temp_slot(C);
    if (C->nslots < ASM_MAX_SLOTS) {
        LocalSlot *s = &C->slots[C->nslots++];
        snprintf(s->name, sizeof(s->name), "%s", name);
        s->offset = off;
        s->scope_depth = C->scope_depth;
        s->type = dt;
    }
    return off;
}

static void asm_push_scope(AsmCtx *C) { C->scope_depth++; }

static void asm_pop_scope(AsmCtx *C) {
    while (C->nslots > 0 && C->slots[C->nslots - 1].scope_depth >= C->scope_depth)
        C->nslots--;
    if (C->scope_depth > 0) C->scope_depth--;
}

/* Emit a call with guaranteed 16-byte stack alignment */
static void asm_emit_call(AsmCtx *C, const char *target) {
    int pad = (C->sp_delta & 15) ? 8 : 0;
    if (pad) asb_fmt(C->text, "    sub rsp, 8\n");
    asb_fmt(C->text, "    call %s\n", target);
    if (pad) asb_fmt(C->text, "    add rsp, 8\n");
}

static void asm_push_reg(AsmCtx *C, const char *reg) {
    asb_fmt(C->text, "    push %s\n", reg);
    C->sp_delta += 8;
}

static void asm_pop_reg(AsmCtx *C, const char *reg) {
    asb_fmt(C->text, "    pop %s\n", reg);
    C->sp_delta -= 8;
}

/* Emit a string literal into .rodata safely with GAS byte escapes */
static int asm_intern_string(AsmCtx *C, const char *raw) {
    int id = C->next_str++;
    asb_fmt(C->rodata, ".Lstr_%d:\n    .byte ", id);
    if (raw) {
        for (const unsigned char *p = (const unsigned char *)raw; *p; p++)
            asb_fmt(C->rodata, "%u, ", (unsigned)*p);
    }
    asb_fmt(C->rodata, "0\n");
    return id;
}

/* Emit a float64 constant into .rodata */
static int asm_intern_double(AsmCtx *C, const char *lit) {
    int id = C->next_flt++;
    asb_fmt(C->rodata, "    .balign 8\n.Lflt_%d:\n    .double %s\n",
            id, (lit && lit[0]) ? lit : "0.0");
    return id;
}

static int asm_intern_u64(AsmCtx *C, unsigned long long bits) {
    int id = C->next_flt++;
    asb_fmt(C->rodata, "    .balign 16\n.Lflt_%d:\n    .quad 0x%016llx, 0\n", id, bits);
    return id;
}

/* ---- Type helpers ---- */

static DataType asm_expr_type(AsmCtx *C, ASTNode *expr) {
    if (!expr) return TYPE_INT;
    if (expr_is_null_literal(expr)) return TYPE_NULL;
    if (expr->type == AST_IDENTIFIER && expr->value) {
        int li = asm_find_local(C, expr->value);
        if (li >= 0 && C->slots[li].type != TYPE_UNKNOWN && C->slots[li].type != TYPE_AUTO)
            return C->slots[li].type;
        int gi = asm_find_global(C, expr->value);
        if (gi >= 0 && C->gtypes[gi] != TYPE_UNKNOWN && C->gtypes[gi] != TYPE_AUTO)
            return C->gtypes[gi];
    }
    DataType t = infer_expr_type(expr);
    if (t == TYPE_UNKNOWN || t == TYPE_AUTO) t = expr->data_type;
    if (t == TYPE_UNKNOWN || t == TYPE_AUTO) t = TYPE_INT;
    return t;
}

/* Determine if a function returns a floating-point value */
static int asm_fn_is_float(ASTNode *fn_call) {
    if (!fn_call) return 0;
    return infer_expr_type(fn_call) == TYPE_FLOAT;
}

/* ---- Pre-scan for unsupported constructs ---- */

static int asm_is_supported_builtin(const char *name) {
    static const char *ok[] = {
        "print", "println", "show", "eprint", "eprintln",
        "str", "to_string", "int", "float", "bool", "len", "length",
        "abs", "min", "max", "sqrt", "pow", "floor", "ceil", "round",
        "upper", "lower", "trim", "substring", "char_at", "contains",
        "starts_with", "ends_with", "index_of", "replace",
        "range", "exit", NULL
    };
    if (!name) return 0;
    for (int i = 0; ok[i]; i++)
        if (strcmp(name, ok[i]) == 0) return 1;
    return 0;
}

static int asm_is_user_fn(ASTNode *program, const char *name) {
    if (!program || !name) return 0;
    for (ASTNode *s = asm_block_first(program); s; s = s->next)
        if (s->type == AST_FUNCTION_DECL && s->value && strcmp(s->value, name) == 0)
            return 1;
    return 0;
}

static int asm_is_range_for(ASTNode *node) {
    if (!node || node->type != AST_FOR_STMT) return 0;
    if (node->children && node->child_count > 0 && node->children[0] &&
        node->children[0]->type == AST_RANGE_EXPR)
        return 1;
    if (node->condition && node->condition->type == AST_RANGE_EXPR)
        return 1;
    if (node->condition && node->condition->type == AST_CALL_EXPR &&
        node->condition->value && strcmp(node->condition->value, "range") == 0)
        return 1;
    return 0;
}

static int asm_check_supported(ASTNode *n, ASTNode *program) {
    for (; n; n = n->next) {
        const char *what = NULL;
        if (n->type == AST_ARRAY_LITERAL)      what = "arrays";
        else if (n->type == AST_OBJECT_LITERAL) what = "objects";
        else if (n->type == AST_CLASS_DECL)     what = "classes";
        else if (n->type == AST_TRY_STMT || n->type == AST_THROW_STMT)
            what = "try/catch exceptions";
        else if (n->type == AST_FFI_DECL)       what = "FFI declarations";
        else if (n->type == AST_ARRAY_ACCESS && n->left &&
                 infer_expr_type(n->left) != TYPE_STRING)
            what = "array/object indexing";
        else if (n->type == AST_FOR_STMT && !asm_is_range_for(n) &&
                 (!n->condition || infer_expr_type(n->condition) != TYPE_STRING))
            what = "collection for-loops";
        else if (n->type == AST_MEMBER_ACCESS && n->value &&
                 strcmp(n->value, "length") != 0 &&
                 strcmp(n->value, "upper") != 0 && strcmp(n->value, "lower") != 0 &&
                 strcmp(n->value, "trim") != 0 && strcmp(n->value, "substring") != 0 &&
                 strcmp(n->value, "char_at") != 0 && strcmp(n->value, "contains") != 0 &&
                 strcmp(n->value, "starts_with") != 0 && strcmp(n->value, "ends_with") != 0 &&
                 strcmp(n->value, "index_of") != 0 && strcmp(n->value, "replace") != 0)
            what = "object/member access";
        else if (n->type == AST_CALL_EXPR && n->value &&
                 !asm_is_supported_builtin(n->value) &&
                 !asm_is_user_fn(program, n->value))
            what = "unsupported runtime builtins";

        if (what) {
            fprintf(stderr,
                    "Error: %s are not supported by the assembly transpiler.\n"
                    "       Run this program with subi or subc, or transpile it\n"
                    "       to another target (c, cpp, python, js, rust, go).\n",
                    what);
            return 1;
        }
        if (asm_check_supported(n->body, program) ||
            asm_check_supported(n->condition, program) ||
            asm_check_supported(n->left, program) ||
            asm_check_supported(n->right, program))
            return 1;
        for (int i = 0; i < n->child_count; i++)
            if (asm_check_supported(n->children[i], program))
                return 1;
    }
    return 0;
}

/* Count stack slots needed in a function or main body (conservative upper bound) */
static int asm_count_slots(ASTNode *n) {
    int c = 0;
    for (; n; n = n->next) {
        if (n->type == AST_FUNCTION_DECL) continue;
        if (n->type == AST_VAR_DECL || n->type == AST_CONST_DECL) c += 1;
        else if (n->type == AST_FOR_STMT) c += 4;
        else if (n->type == AST_SWITCH_STMT) c += 2;
        if (n->body) c += asm_count_slots(n->body);
        if (n->left) c += asm_count_slots(n->left);
        if (n->right) c += asm_count_slots(n->right);
        for (int i = 0; i < n->child_count; i++)
            c += asm_count_slots(n->children[i]);
    }
    return c;
}

/* ---- Forward declarations ---- */
static void asm_gen_expr(AsmCtx *C, ASTNode *node);
static void asm_gen_stmt(AsmCtx *C, ASTNode *node);

/* Evaluate an expression and ensure the result is a double in xmm0 (also in rax as bits) */
static void asm_gen_as_double(AsmCtx *C, ASTNode *expr) {
    DataType t = asm_expr_type(C, expr);
    asm_gen_expr(C, expr);
    if (t == TYPE_FLOAT) {
        asb_fmt(C->text, "    movq xmm0, rax\n");
    } else if (t == TYPE_NULL) {
        int id = asm_intern_u64(C, 0x7ff8000000000000ULL);
        asb_fmt(C->text, "    movsd xmm0, [rip + .Lflt_%d]\n", id);
        asb_fmt(C->text, "    movq rax, xmm0\n");
    } else {
        asb_fmt(C->text, "    cvtsi2sd xmm0, rax\n");
        asb_fmt(C->text, "    movq rax, xmm0\n");
    }
}

/* Evaluate an expression and convert it to a C string pointer in rax */
static void asm_gen_as_string(AsmCtx *C, ASTNode *expr) {
    DataType t = asm_expr_type(C, expr);
    if (t == TYPE_NULL) {
        int id = asm_intern_string(C, "null");
        asb_fmt(C->text, "    lea rax, [rip + .Lstr_%d]\n", id);
        return;
    }
    asm_gen_expr(C, expr);
    if (t == TYPE_STRING) return;
    if (t == TYPE_FLOAT) {
        C->need_f2s = 1;
        asb_fmt(C->text, "    movq xmm0, rax\n");
        asm_emit_call(C, "_sub_f2s");
    } else if (t == TYPE_BOOL) {
        C->need_b2s = 1;
        asb_fmt(C->text, "    mov rdi, rax\n");
        asm_emit_call(C, "_sub_b2s");
    } else {
        C->need_i2s = 1;
        asb_fmt(C->text, "    mov rdi, rax\n");
        asm_emit_call(C, "_sub_i2s");
    }
}

/* Emit code to test truthiness of expr -> sets ZF (jnz if truthy, jz if falsy) */
static void asm_gen_truth(AsmCtx *C, ASTNode *expr) {
    DataType t = asm_expr_type(C, expr);
    asm_gen_expr(C, expr);
    if (t == TYPE_FLOAT) {
        asb_fmt(C->text, "    movq xmm0, rax\n");
        asb_fmt(C->text, "    xorpd xmm1, xmm1\n");
        asb_fmt(C->text, "    ucomisd xmm0, xmm1\n");
        asb_fmt(C->text, "    setne al\n");
        asb_fmt(C->text, "    setnp dl\n");
        asb_fmt(C->text, "    and al, dl\n");
        asb_fmt(C->text, "    movzx rax, al\n");
        asb_fmt(C->text, "    test rax, rax\n");
    } else if (t == TYPE_STRING) {
        asb_fmt(C->text, "    test rax, rax\n");
        int lbl_done = asm_lbl(C);
        asb_fmt(C->text, "    jz .Ltr_%d\n", lbl_done);
        asb_fmt(C->text, "    movzx rax, byte ptr [rax]\n");
        asb_fmt(C->text, ".Ltr_%d:\n", lbl_done);
        asb_fmt(C->text, "    test rax, rax\n");
    } else {
        asb_fmt(C->text, "    test rax, rax\n");
    }
}

/* ---- Expression code generation (result always in rax; float bits in rax & xmm0) ---- */

static void asm_gen_expr(AsmCtx *C, ASTNode *node) {
    if (!node) {
        asb_fmt(C->text, "    xor eax, eax\n");
        return;
    }

    switch (node->type) {
        case AST_LITERAL: {
            if (expr_is_null_literal(node)) {
                asb_fmt(C->text, "    xor eax, eax\n");
            } else if (node->data_type == TYPE_STRING) {
                int id = asm_intern_string(C, node->value ? node->value : "");
                asb_fmt(C->text, "    lea rax, [rip + .Lstr_%d]\n", id);
            } else if (node->data_type == TYPE_FLOAT) {
                int id = asm_intern_double(C, node->value ? node->value : "0.0");
                asb_fmt(C->text, "    movsd xmm0, [rip + .Lflt_%d]\n", id);
                asb_fmt(C->text, "    movq rax, xmm0\n");
            } else if (node->data_type == TYPE_BOOL) {
                int v = (node->value && strcmp(node->value, "true") == 0) ? 1 : 0;
                asb_fmt(C->text, "    mov rax, %d\n", v);
            } else if (node->value) {
                if (strcmp(node->value, "true") == 0) asb_fmt(C->text, "    mov rax, 1\n");
                else if (strcmp(node->value, "false") == 0) asb_fmt(C->text, "    xor eax, eax\n");
                else if (strcmp(node->value, "null") == 0 || strcmp(node->value, "nil") == 0)
                    asb_fmt(C->text, "    xor eax, eax\n");
                else {
                    bool is_f = false;
                    long long v = 0;
                    if (sub_classify_number_literal(node->value, &is_f, &v) && !is_f)
                        asb_fmt(C->text, "    movabs rax, %lld\n", v);
                    else
                        asb_fmt(C->text, "    mov rax, %s\n", node->value);
                }
            } else {
                asb_fmt(C->text, "    xor eax, eax\n");
            }
            break;
        }

        case AST_IDENTIFIER: {
            const char *name = node->value ? node->value : "x";
            int li = asm_find_local(C, name);
            if (li >= 0) {
                asb_fmt(C->text, "    mov rax, [rbp - %d]\n", C->slots[li].offset);
            } else {
                asm_ensure_global(C, name, asm_expr_type(C, node));
                char sym[128];
                asm_sanitize_sym(name, sym, sizeof(sym));
                asb_fmt(C->text, "    mov rax, [rip + gvar_%s]\n", sym);
            }
            break;
        }

        case AST_UNARY_EXPR: {
            ASTNode *operand = node->right ? node->right : node->left;
            const char *op = node->value ? node->value : "";
            DataType ot = asm_expr_type(C, operand);
            if (strcmp(op, "-") == 0) {
                if (ot == TYPE_FLOAT) {
                    asm_gen_as_double(C, operand);
                    int sign_id = asm_intern_u64(C, 0x8000000000000000ULL);
                    asb_fmt(C->text, "    movsd xmm1, [rip + .Lflt_%d]\n", sign_id);
                    asb_fmt(C->text, "    xorpd xmm0, xmm1\n");
                    asb_fmt(C->text, "    movq rax, xmm0\n");
                } else {
                    asm_gen_expr(C, operand);
                    asb_fmt(C->text, "    neg rax\n");
                }
            } else if (strcmp(op, "~") == 0) {
                asm_gen_expr(C, operand);
                asb_fmt(C->text, "    not rax\n");
            } else if (strcmp(op, "!") == 0 || strcmp(op, "not") == 0) {
                asm_gen_truth(C, operand);
                asb_fmt(C->text, "    setz al\n");
                asb_fmt(C->text, "    movzx rax, al\n");
            } else {
                asm_gen_expr(C, operand);
            }
            break;
        }

        case AST_TERNARY_EXPR: {
            int l_else = asm_lbl(C);
            int l_end  = asm_lbl(C);
            asm_gen_truth(C, node->condition);
            asb_fmt(C->text, "    jz .Ltern_else_%d\n", l_else);
            asm_gen_expr(C, node->left);
            asb_fmt(C->text, "    jmp .Ltern_end_%d\n", l_end);
            asb_fmt(C->text, ".Ltern_else_%d:\n", l_else);
            asm_gen_expr(C, node->right);
            asb_fmt(C->text, ".Ltern_end_%d:\n", l_end);
            break;
        }

        case AST_BINARY_EXPR: {
            const char *op = node->value ? node->value : "+";

            /* Short-circuit logical && and || */
            if (strcmp(op, "&&") == 0 || strcmp(op, "and") == 0) {
                int l_false = asm_lbl(C);
                int l_end   = asm_lbl(C);
                asm_gen_truth(C, node->left);
                asb_fmt(C->text, "    jz .Land_f_%d\n", l_false);
                asm_gen_truth(C, node->right);
                asb_fmt(C->text, "    setnz al\n");
                asb_fmt(C->text, "    movzx rax, al\n");
                asb_fmt(C->text, "    jmp .Land_e_%d\n", l_end);
                asb_fmt(C->text, ".Land_f_%d:\n", l_false);
                asb_fmt(C->text, "    xor eax, eax\n");
                asb_fmt(C->text, ".Land_e_%d:\n", l_end);
                break;
            }
            if (strcmp(op, "||") == 0 || strcmp(op, "or") == 0) {
                int l_true = asm_lbl(C);
                int l_end  = asm_lbl(C);
                asm_gen_truth(C, node->left);
                asb_fmt(C->text, "    jnz .Lor_t_%d\n", l_true);
                asm_gen_truth(C, node->right);
                asb_fmt(C->text, "    setnz al\n");
                asb_fmt(C->text, "    movzx rax, al\n");
                asb_fmt(C->text, "    jmp .Lor_e_%d\n", l_end);
                asb_fmt(C->text, ".Lor_t_%d:\n", l_true);
                asb_fmt(C->text, "    mov rax, 1\n");
                asb_fmt(C->text, ".Lor_e_%d:\n", l_end);
                break;
            }

            DataType lt = asm_expr_type(C, node->left);
            DataType rt = asm_expr_type(C, node->right);

            /* Null equality/inequality */
            if ((strcmp(op, "==") == 0 || strcmp(op, "!=") == 0) &&
                (lt == TYPE_NULL || rt == TYPE_NULL)) {
                ASTNode *val = (lt == TYPE_NULL) ? node->right : node->left;
                DataType vt = (lt == TYPE_NULL) ? rt : lt;
                if (vt == TYPE_NULL) {
                    asb_fmt(C->text, "    mov rax, %d\n", strcmp(op, "==") == 0 ? 1 : 0);
                } else if (vt == TYPE_FLOAT) {
                    asm_gen_as_double(C, val);
                    asb_fmt(C->text, "    ucomisd xmm0, xmm0\n");
                    asb_fmt(C->text, "    %s al\n", strcmp(op, "==") == 0 ? "setp" : "setnp");
                    asb_fmt(C->text, "    movzx rax, al\n");
                } else {
                    asm_gen_expr(C, val);
                    asb_fmt(C->text, "    test rax, rax\n");
                    asb_fmt(C->text, "    %s al\n", strcmp(op, "==") == 0 ? "setz" : "setnz");
                    asb_fmt(C->text, "    movzx rax, al\n");
                }
                break;
            }

            /* String concatenation */
            if (strcmp(op, "+") == 0 && (lt == TYPE_STRING || rt == TYPE_STRING)) {
                C->need_strcat = 1;
                asm_gen_as_string(C, node->left);
                asm_push_reg(C, "rax");
                asm_gen_as_string(C, node->right);
                asb_fmt(C->text, "    mov rsi, rax\n");
                asm_pop_reg(C, "rdi");
                asm_emit_call(C, "_sub_strcat");
                break;
            }

            /* String comparison */
            if ((lt == TYPE_STRING && rt == TYPE_STRING) &&
                (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
                 strcmp(op, "<") == 0 || strcmp(op, ">") == 0 ||
                 strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0)) {
                asm_gen_expr(C, node->left);
                asm_push_reg(C, "rax");
                asm_gen_expr(C, node->right);
                asb_fmt(C->text, "    mov rsi, rax\n");
                asm_pop_reg(C, "rdi");
                asm_emit_call(C, "strcmp@PLT");
                asb_fmt(C->text, "    cmp eax, 0\n");
                if (strcmp(op, "==") == 0) asb_fmt(C->text, "    sete al\n");
                else if (strcmp(op, "!=") == 0) asb_fmt(C->text, "    setne al\n");
                else if (strcmp(op, "<") == 0)  asb_fmt(C->text, "    setl al\n");
                else if (strcmp(op, ">") == 0)  asb_fmt(C->text, "    setg al\n");
                else if (strcmp(op, "<=") == 0) asb_fmt(C->text, "    setle al\n");
                else                            asb_fmt(C->text, "    setge al\n");
                asb_fmt(C->text, "    movzx rax, al\n");
                break;
            }

            /* Power operator ** */
            if (strcmp(op, "**") == 0) {
                if (lt == TYPE_FLOAT || rt == TYPE_FLOAT || exponent_is_negative(node->right)) {
                    asm_gen_as_double(C, node->left);
                    asm_push_reg(C, "rax");
                    asm_gen_as_double(C, node->right);
                    asb_fmt(C->text, "    movq xmm1, rax\n");
                    asm_pop_reg(C, "rax");
                    asb_fmt(C->text, "    movq xmm0, rax\n");
                    asm_emit_call(C, "pow@PLT");
                    asb_fmt(C->text, "    movq rax, xmm0\n");
                } else {
                    C->need_ipow = 1;
                    asm_gen_expr(C, node->left);
                    asm_push_reg(C, "rax");
                    asm_gen_expr(C, node->right);
                    asb_fmt(C->text, "    mov rsi, rax\n");
                    asm_pop_reg(C, "rdi");
                    asm_emit_call(C, "_sub_ipow");
                }
                break;
            }

            /* Floating-point arithmetic and comparisons */
            if (lt == TYPE_FLOAT || rt == TYPE_FLOAT) {
                asm_gen_as_double(C, node->left);
                asm_push_reg(C, "rax");
                asm_gen_as_double(C, node->right);
                asb_fmt(C->text, "    movq xmm1, rax\n");
                asm_pop_reg(C, "rax");
                asb_fmt(C->text, "    movq xmm0, rax\n");
                if (strcmp(op, "+") == 0) {
                    asb_fmt(C->text, "    addsd xmm0, xmm1\n    movq rax, xmm0\n");
                } else if (strcmp(op, "-") == 0) {
                    asb_fmt(C->text, "    subsd xmm0, xmm1\n    movq rax, xmm0\n");
                } else if (strcmp(op, "*") == 0) {
                    asb_fmt(C->text, "    mulsd xmm0, xmm1\n    movq rax, xmm0\n");
                } else if (strcmp(op, "/") == 0) {
                    C->need_divzero = 1;
                    int l_ok = asm_lbl(C);
                    asb_fmt(C->text, "    xorpd xmm2, xmm2\n");
                    asb_fmt(C->text, "    ucomisd xmm1, xmm2\n");
                    asb_fmt(C->text, "    jne .Lfdiv_ok_%d\n", l_ok);
                    asb_fmt(C->text, "    jp .Lfdiv_ok_%d\n", l_ok);
                    asm_emit_call(C, "_sub_divzero");
                    asb_fmt(C->text, ".Lfdiv_ok_%d:\n", l_ok);
                    asb_fmt(C->text, "    divsd xmm0, xmm1\n    movq rax, xmm0\n");
                } else if (strcmp(op, "%") == 0) {
                    C->need_modzero = 1;
                    int l_ok = asm_lbl(C);
                    asb_fmt(C->text, "    xorpd xmm2, xmm2\n");
                    asb_fmt(C->text, "    ucomisd xmm1, xmm2\n");
                    asb_fmt(C->text, "    jne .Lfmod_ok_%d\n", l_ok);
                    asb_fmt(C->text, "    jp .Lfmod_ok_%d\n", l_ok);
                    asm_emit_call(C, "_sub_modzero");
                    asb_fmt(C->text, ".Lfmod_ok_%d:\n", l_ok);
                    asm_emit_call(C, "fmod@PLT");
                    asb_fmt(C->text, "    movq rax, xmm0\n");
                } else if (strcmp(op, "==") == 0) {
                    asb_fmt(C->text, "    ucomisd xmm0, xmm1\n    sete al\n    setnp dl\n    and al, dl\n    movzx rax, al\n");
                } else if (strcmp(op, "!=") == 0) {
                    asb_fmt(C->text, "    ucomisd xmm0, xmm1\n    setne al\n    setp dl\n    or al, dl\n    movzx rax, al\n");
                } else if (strcmp(op, "<") == 0) {
                    asb_fmt(C->text, "    ucomisd xmm1, xmm0\n    seta al\n    movzx rax, al\n");
                } else if (strcmp(op, "<=") == 0) {
                    asb_fmt(C->text, "    ucomisd xmm1, xmm0\n    setae al\n    movzx rax, al\n");
                } else if (strcmp(op, ">") == 0) {
                    asb_fmt(C->text, "    ucomisd xmm0, xmm1\n    seta al\n    movzx rax, al\n");
                } else if (strcmp(op, ">=") == 0) {
                    asb_fmt(C->text, "    ucomisd xmm0, xmm1\n    setae al\n    movzx rax, al\n");
                }
                break;
            }

            /* Integer arithmetic and bitwise/comparisons */
            asm_gen_expr(C, node->left);
            asm_push_reg(C, "rax");
            asm_gen_expr(C, node->right);
            asb_fmt(C->text, "    mov rcx, rax\n");
            asm_pop_reg(C, "rax");
            if (strcmp(op, "+") == 0)       asb_fmt(C->text, "    add rax, rcx\n");
            else if (strcmp(op, "-") == 0)  asb_fmt(C->text, "    sub rax, rcx\n");
            else if (strcmp(op, "*") == 0)  asb_fmt(C->text, "    imul rax, rcx\n");
            else if (strcmp(op, "/") == 0) {
                C->need_divzero = 1;
                int l_ok = asm_lbl(C);
                asb_fmt(C->text, "    test rcx, rcx\n    jnz .Lidiv_ok_%d\n", l_ok);
                asm_emit_call(C, "_sub_divzero");
                asb_fmt(C->text, ".Lidiv_ok_%d:\n    cqo\n    idiv rcx\n", l_ok);
            } else if (strcmp(op, "%") == 0) {
                C->need_modzero = 1;
                int l_ok = asm_lbl(C);
                asb_fmt(C->text, "    test rcx, rcx\n    jnz .Limod_ok_%d\n", l_ok);
                asm_emit_call(C, "_sub_modzero");
                asb_fmt(C->text, ".Limod_ok_%d:\n    cqo\n    idiv rcx\n    mov rax, rdx\n", l_ok);
            } else if (strcmp(op, "==") == 0) asb_fmt(C->text, "    cmp rax, rcx\n    sete al\n    movzx rax, al\n");
            else if (strcmp(op, "!=") == 0)   asb_fmt(C->text, "    cmp rax, rcx\n    setne al\n    movzx rax, al\n");
            else if (strcmp(op, "<") == 0)    asb_fmt(C->text, "    cmp rax, rcx\n    setl al\n    movzx rax, al\n");
            else if (strcmp(op, ">") == 0)    asb_fmt(C->text, "    cmp rax, rcx\n    setg al\n    movzx rax, al\n");
            else if (strcmp(op, "<=") == 0)   asb_fmt(C->text, "    cmp rax, rcx\n    setle al\n    movzx rax, al\n");
            else if (strcmp(op, ">=") == 0)   asb_fmt(C->text, "    cmp rax, rcx\n    setge al\n    movzx rax, al\n");
            else if (strcmp(op, "&") == 0)    asb_fmt(C->text, "    and rax, rcx\n");
            else if (strcmp(op, "|") == 0)    asb_fmt(C->text, "    or rax, rcx\n");
            else if (strcmp(op, "^") == 0)    asb_fmt(C->text, "    xor rax, rcx\n");
            else if (strcmp(op, "<<") == 0)   asb_fmt(C->text, "    shl rax, cl\n");
            else if (strcmp(op, ">>") == 0)   asb_fmt(C->text, "    sar rax, cl\n");
            break;
        }

        case AST_ARRAY_ACCESS: {
            /* String indexing s[i] -> char_at(s, i) */
            C->need_char_at = 1;
            asm_gen_expr(C, node->left);
            asm_push_reg(C, "rax");
            asm_gen_expr(C, node->right);
            asb_fmt(C->text, "    mov rsi, rax\n");
            asm_pop_reg(C, "rdi");
            asm_emit_call(C, "_sub_char_at");
            break;
        }

        case AST_MEMBER_ACCESS: {
            if (node->value && strcmp(node->value, "length") == 0) {
                asm_gen_expr(C, node->left);
                asb_fmt(C->text, "    mov rdi, rax\n");
                asm_emit_call(C, "strlen@PLT");
            }
            break;
        }

        case AST_CALL_EXPR: {
            /* Method call syntax on strings: s.upper(), s.substring(a, b), etc. */
            const char *mname = NULL;
            ASTNode *recv = NULL;
            if (!node->value && node->left && node->left->type == AST_MEMBER_ACCESS &&
                node->left->value) {
                mname = node->left->value;
                recv = node->left->left;
            }
            const char *fn = mname ? mname : node->value;
            if (!fn) break;

            int is_err = (strcmp(fn, "eprint") == 0 || strcmp(fn, "eprintln") == 0);
            if (is_print_builtin(fn) || is_err) {
                const char *out_fn = is_err ? "fprintf@PLT" : "printf@PLT";
                if (node->child_count == 0) {
                    if (is_err) {
                        asb_fmt(C->text, "    mov rdi, [rip + stderr@GOTPCREL]\n");
                        asb_fmt(C->text, "    mov rdi, [rdi]\n");
                        asb_fmt(C->text, "    lea rsi, [rip + .Lfmt_nl]\n");
                    } else {
                        asb_fmt(C->text, "    lea rdi, [rip + .Lfmt_nl]\n");
                    }
                    asb_fmt(C->text, "    xor eax, eax\n");
                    asm_emit_call(C, out_fn);
                    break;
                }
                for (int i = 0; i < node->child_count; i++) {
                    ASTNode *arg = node->children[i];
                    int last = (i + 1 == node->child_count);
                    DataType at = asm_expr_type(C, arg);
                    const char *fmt_lbl = NULL;
                    if (at == TYPE_NULL) {
                        int id = asm_intern_string(C, "null");
                        asb_fmt(C->text, "    lea rax, [rip + .Lstr_%d]\n", id);
                        fmt_lbl = last ? ".Lfmt_str_nl" : ".Lfmt_str_sp";
                    } else if (at == TYPE_STRING) {
                        asm_gen_expr(C, arg);
                        fmt_lbl = last ? ".Lfmt_str_nl" : ".Lfmt_str_sp";
                    } else if (at == TYPE_BOOL) {
                        C->need_b2s = 1;
                        asm_gen_expr(C, arg);
                        asb_fmt(C->text, "    mov rdi, rax\n");
                        asm_emit_call(C, "_sub_b2s");
                        fmt_lbl = last ? ".Lfmt_str_nl" : ".Lfmt_str_sp";
                    } else if (at == TYPE_FLOAT) {
                        asm_gen_as_double(C, arg);
                        if (is_err) {
                            asb_fmt(C->text, "    mov rdi, [rip + stderr@GOTPCREL]\n");
                            asb_fmt(C->text, "    mov rdi, [rdi]\n");
                            asb_fmt(C->text, "    lea rsi, [rip + %s]\n", last ? ".Lfmt_flt_nl" : ".Lfmt_flt_sp");
                        } else {
                            asb_fmt(C->text, "    lea rdi, [rip + %s]\n", last ? ".Lfmt_flt_nl" : ".Lfmt_flt_sp");
                        }
                        asb_fmt(C->text, "    mov eax, 1\n");
                        asm_emit_call(C, out_fn);
                        continue;
                    } else {
                        asm_gen_expr(C, arg);
                        fmt_lbl = last ? ".Lfmt_int_nl" : ".Lfmt_int_sp";
                    }
                    if (is_err) {
                        asb_fmt(C->text, "    mov rdx, rax\n");
                        asb_fmt(C->text, "    mov rdi, [rip + stderr@GOTPCREL]\n");
                        asb_fmt(C->text, "    mov rdi, [rdi]\n");
                        asb_fmt(C->text, "    lea rsi, [rip + %s]\n", fmt_lbl);
                    } else {
                        asb_fmt(C->text, "    mov rsi, rax\n");
                        asb_fmt(C->text, "    lea rdi, [rip + %s]\n", fmt_lbl);
                    }
                    asb_fmt(C->text, "    xor eax, eax\n");
                    asm_emit_call(C, out_fn);
                }
                break;
            }

            if (strcmp(fn, "str") == 0 || strcmp(fn, "to_string") == 0) {
                if (node->child_count > 0) asm_gen_as_string(C, node->children[0]);
                else {
                    int id = asm_intern_string(C, "");
                    asb_fmt(C->text, "    lea rax, [rip + .Lstr_%d]\n", id);
                }
                break;
            }
            if (strcmp(fn, "int") == 0) {
                if (node->child_count == 0) { asb_fmt(C->text, "    xor eax, eax\n"); break; }
                ASTNode *a0 = node->children[0];
                DataType at = asm_expr_type(C, a0);
                asm_gen_expr(C, a0);
                if (at == TYPE_FLOAT) {
                    asb_fmt(C->text, "    movq xmm0, rax\n    cvttsd2si rax, xmm0\n");
                } else if (at == TYPE_STRING) {
                    C->need_int_from_str = 1;
                    asb_fmt(C->text, "    mov rdi, rax\n");
                    asm_emit_call(C, "_sub_int_from_str");
                }
                break;
            }
            if (strcmp(fn, "float") == 0) {
                if (node->child_count == 0) { asb_fmt(C->text, "    xor eax, eax\n"); break; }
                ASTNode *a0 = node->children[0];
                DataType at = asm_expr_type(C, a0);
                if (at == TYPE_STRING) {
                    C->need_flt_from_str = 1;
                    asm_gen_expr(C, a0);
                    asb_fmt(C->text, "    mov rdi, rax\n");
                    asm_emit_call(C, "_sub_flt_from_str");
                    asb_fmt(C->text, "    movq rax, xmm0\n");
                } else {
                    asm_gen_as_double(C, a0);
                }
                break;
            }
            if (strcmp(fn, "bool") == 0) {
                if (node->child_count == 0) { asb_fmt(C->text, "    xor eax, eax\n"); break; }
                asm_gen_truth(C, node->children[0]);
                asb_fmt(C->text, "    setnz al\n    movzx rax, al\n");
                break;
            }
            if (strcmp(fn, "len") == 0 || strcmp(fn, "length") == 0) {
                ASTNode *sarg = recv ? recv : (node->child_count > 0 ? node->children[0] : NULL);
                if (!sarg) { asb_fmt(C->text, "    xor eax, eax\n"); break; }
                asm_gen_expr(C, sarg);
                asb_fmt(C->text, "    mov rdi, rax\n");
                asm_emit_call(C, "strlen@PLT");
                break;
            }
            if (strcmp(fn, "abs") == 0 && node->child_count >= 1) {
                DataType at = asm_expr_type(C, node->children[0]);
                if (at == TYPE_FLOAT) {
                    asm_gen_as_double(C, node->children[0]);
                    int mask = asm_intern_u64(C, 0x7fffffffffffffffULL);
                    asb_fmt(C->text, "    movsd xmm1, [rip + .Lflt_%d]\n", mask);
                    asb_fmt(C->text, "    andpd xmm0, xmm1\n");
                    asb_fmt(C->text, "    movq rax, xmm0\n");
                } else {
                    asm_gen_expr(C, node->children[0]);
                    asb_fmt(C->text, "    cqo\n    xor rax, rdx\n    sub rax, rdx\n");
                }
                break;
            }
            if ((strcmp(fn, "min") == 0 || strcmp(fn, "max") == 0) && node->child_count >= 2) {
                int is_max = (strcmp(fn, "max") == 0);
                DataType t0 = asm_expr_type(C, node->children[0]);
                DataType t1 = asm_expr_type(C, node->children[1]);
                if (t0 == TYPE_FLOAT || t1 == TYPE_FLOAT) {
                    asm_gen_as_double(C, node->children[0]);
                    asm_push_reg(C, "rax");
                    asm_gen_as_double(C, node->children[1]);
                    asb_fmt(C->text, "    movq xmm1, rax\n");
                    asm_pop_reg(C, "rax");
                    asb_fmt(C->text, "    movq xmm0, rax\n");
                    asb_fmt(C->text, "    %s xmm0, xmm1\n    movq rax, xmm0\n",
                            is_max ? "maxsd" : "minsd");
                } else {
                    asm_gen_expr(C, node->children[0]);
                    asm_push_reg(C, "rax");
                    asm_gen_expr(C, node->children[1]);
                    asb_fmt(C->text, "    mov rcx, rax\n");
                    asm_pop_reg(C, "rax");
                    asb_fmt(C->text, "    cmp rax, rcx\n    %s rax, rcx\n",
                            is_max ? "cmovl" : "cmovg");
                }
                break;
            }
            if (strcmp(fn, "sqrt") == 0 && node->child_count >= 1) {
                asm_gen_as_double(C, node->children[0]);
                asm_emit_call(C, "sqrt@PLT");
                asb_fmt(C->text, "    movq rax, xmm0\n");
                break;
            }
            if (strcmp(fn, "pow") == 0 && node->child_count >= 2) {
                asm_gen_as_double(C, node->children[0]);
                asm_push_reg(C, "rax");
                asm_gen_as_double(C, node->children[1]);
                asb_fmt(C->text, "    movq xmm1, rax\n");
                asm_pop_reg(C, "rax");
                asb_fmt(C->text, "    movq xmm0, rax\n");
                asm_emit_call(C, "pow@PLT");
                asb_fmt(C->text, "    movq rax, xmm0\n");
                break;
            }
            if ((strcmp(fn, "floor") == 0 || strcmp(fn, "ceil") == 0 || strcmp(fn, "round") == 0) &&
                node->child_count >= 1) {
                asm_gen_as_double(C, node->children[0]);
                if (strcmp(fn, "floor") == 0) asm_emit_call(C, "floor@PLT");
                else if (strcmp(fn, "ceil") == 0) asm_emit_call(C, "ceil@PLT");
                else asm_emit_call(C, "round@PLT");
                asb_fmt(C->text, "    cvttsd2si rax, xmm0\n");
                break;
            }
            if (strcmp(fn, "exit") == 0) {
                if (node->child_count > 0) {
                    asm_gen_expr(C, node->children[0]);
                    asb_fmt(C->text, "    mov rdi, rax\n");
                } else {
                    asb_fmt(C->text, "    xor edi, edi\n");
                }
                asm_emit_call(C, "exit@PLT");
                break;
            }
            /* String builtins (supporting both free-call and method-call forms) */
            if (strcmp(fn, "upper") == 0 || strcmp(fn, "lower") == 0 || strcmp(fn, "trim") == 0) {
                ASTNode *sarg = recv ? recv : (node->child_count > 0 ? node->children[0] : NULL);
                if (!sarg) break;
                asm_gen_expr(C, sarg);
                asb_fmt(C->text, "    mov rdi, rax\n");
                if (strcmp(fn, "upper") == 0) { C->need_upper = 1; asm_emit_call(C, "_sub_upper"); }
                else if (strcmp(fn, "lower") == 0) { C->need_lower = 1; asm_emit_call(C, "_sub_lower"); }
                else { C->need_trim = 1; asm_emit_call(C, "_sub_trim"); }
                break;
            }
            if (strcmp(fn, "char_at") == 0) {
                ASTNode *a0 = recv ? recv : (node->child_count > 0 ? node->children[0] : NULL);
                ASTNode *a1 = recv ? (node->child_count > 0 ? node->children[0] : NULL)
                                   : (node->child_count > 1 ? node->children[1] : NULL);
                if (!a0 || !a1) break;
                C->need_char_at = 1;
                asm_gen_expr(C, a0); asm_push_reg(C, "rax");
                asm_gen_expr(C, a1); asb_fmt(C->text, "    mov rsi, rax\n");
                asm_pop_reg(C, "rdi");
                asm_emit_call(C, "_sub_char_at");
                break;
            }
            if (strcmp(fn, "substring") == 0) {
                ASTNode *a0 = recv ? recv : (node->child_count > 0 ? node->children[0] : NULL);
                ASTNode *a1 = recv ? (node->child_count > 0 ? node->children[0] : NULL)
                                   : (node->child_count > 1 ? node->children[1] : NULL);
                ASTNode *a2 = recv ? (node->child_count > 1 ? node->children[1] : NULL)
                                   : (node->child_count > 2 ? node->children[2] : NULL);
                if (!a0 || !a1) break;
                C->need_substr = 1;
                asm_gen_expr(C, a0); asm_push_reg(C, "rax");
                asm_gen_expr(C, a1); asm_push_reg(C, "rax");
                if (a2) {
                    asm_gen_expr(C, a2);
                    asb_fmt(C->text, "    mov rdx, rax\n");
                    asb_fmt(C->text, "    mov rcx, 1\n");
                } else {
                    asb_fmt(C->text, "    xor edx, edx\n");
                    asb_fmt(C->text, "    xor ecx, ecx\n");
                }
                asm_pop_reg(C, "rsi");
                asm_pop_reg(C, "rdi");
                asm_emit_call(C, "_sub_substr");
                break;
            }
            if (strcmp(fn, "contains") == 0 || strcmp(fn, "starts_with") == 0 ||
                strcmp(fn, "ends_with") == 0 || strcmp(fn, "index_of") == 0) {
                ASTNode *a0 = recv ? recv : (node->child_count > 0 ? node->children[0] : NULL);
                ASTNode *a1 = recv ? (node->child_count > 0 ? node->children[0] : NULL)
                                   : (node->child_count > 1 ? node->children[1] : NULL);
                if (!a0 || !a1) break;
                asm_gen_expr(C, a0); asm_push_reg(C, "rax");
                asm_gen_expr(C, a1); asb_fmt(C->text, "    mov rsi, rax\n");
                asm_pop_reg(C, "rdi");
                if (strcmp(fn, "contains") == 0)         { C->need_contains = 1;    asm_emit_call(C, "_sub_contains"); }
                else if (strcmp(fn, "starts_with") == 0) { C->need_starts_with = 1; asm_emit_call(C, "_sub_starts_with"); }
                else if (strcmp(fn, "ends_with") == 0)   { C->need_ends_with = 1;   asm_emit_call(C, "_sub_ends_with"); }
                else                                     { C->need_index_of = 1;    asm_emit_call(C, "_sub_index_of"); }
                break;
            }
            if (strcmp(fn, "replace") == 0) {
                ASTNode *a0 = recv ? recv : (node->child_count > 0 ? node->children[0] : NULL);
                ASTNode *a1 = recv ? (node->child_count > 0 ? node->children[0] : NULL)
                                   : (node->child_count > 1 ? node->children[1] : NULL);
                ASTNode *a2 = recv ? (node->child_count > 1 ? node->children[1] : NULL)
                                   : (node->child_count > 2 ? node->children[2] : NULL);
                if (!a0 || !a1 || !a2) break;
                C->need_replace = 1;
                asm_gen_expr(C, a0); asm_push_reg(C, "rax");
                asm_gen_expr(C, a1); asm_push_reg(C, "rax");
                asm_gen_expr(C, a2); asb_fmt(C->text, "    mov rdx, rax\n");
                asm_pop_reg(C, "rsi");
                asm_pop_reg(C, "rdi");
                asm_emit_call(C, "_sub_replace");
                break;
            }

            /* User-defined function call:
               Evaluate ALL arguments left-to-right onto the stack so nested calls
               never clobber earlier argument registers, then load rdi..r9 (and keep
               args >= 6 on the stack in right-to-left order). */
            {
                static const char *arg_regs[6] = { "rdi", "rsi", "rdx", "rcx", "r8", "r9" };
                int argc = node->child_count;
                int reg_args = argc < 6 ? argc : 6;
                int stk_args = argc > 6 ? (argc - 6) : 0;

                /* Ensure 16-byte alignment before pushing stack args (if any) */
                int pre_pad = 0;
                if (stk_args > 0 && (((C->sp_delta + stk_args * 8) & 15) != 0)) {
                    pre_pad = 8;
                    asb_fmt(C->text, "    sub rsp, 8\n");
                    C->sp_delta += 8;
                }
                /* Evaluate all arguments left-to-right and push on stack */
                for (int i = 0; i < argc; i++) {
                    DataType want = param_type_of(fn, i);
                    if (want == TYPE_FLOAT) asm_gen_as_double(C, node->children[i]);
                    else asm_gen_expr(C, node->children[i]);
                    asm_push_reg(C, "rax");
                }
                /* Now top of stack has arg[argc-1], below it arg[argc-2], ..., arg[0].
                   If stk_args == 0: simply pop into arg_regs[reg_args-1 .. 0].
                   If stk_args > 0: copy args[0..5] into arg_regs and reverse stk_args in-place. */
                if (stk_args == 0) {
                    for (int i = reg_args - 1; i >= 0; i--)
                        asm_pop_reg(C, arg_regs[i]);
                } else {
                    /* Stack layout from [rsp]:
                       [rsp + (argc-1-i)*8] == arg[i].
                       Copy arg[6..argc-1] above reg args? Easier: use r10/r11 to reverse
                       stack args into [rsp .. rsp+(stk_args-1)*8], load arg[0..5] from their
                       pushed positions, then pop reg args? Wait: arg[0..5] are DEEPER on stack!
                       So push stack args FIRST only works if we evaluate left-to-right into a
                       temp array? Even simpler: reverse all argc pushed slots in-place, then
                       pop 6 register args -> leaves arg[6] at [rsp], arg[7] at [rsp+8], ...! */
                    for (int lo = 0, hi = argc - 1; lo < hi; lo++, hi--) {
                        asb_fmt(C->text, "    mov r10, [rsp + %d]\n", lo * 8);
                        asb_fmt(C->text, "    mov r11, [rsp + %d]\n", hi * 8);
                        asb_fmt(C->text, "    mov [rsp + %d], r11\n", lo * 8);
                        asb_fmt(C->text, "    mov [rsp + %d], r10\n", hi * 8);
                    }
                    /* Now [rsp+0]=arg[0], ..., [rsp+40]=arg[5], [rsp+48]=arg[6], ... */
                    for (int i = 0; i < 6; i++)
                        asm_pop_reg(C, arg_regs[i]);
                }

                char sym[128];
                asm_sanitize_sym(fn, sym, sizeof(sym));
                char target[160];
                snprintf(target, sizeof(target), "func_%s", sym);
                asm_emit_call(C, target);

                if (stk_args > 0) {
                    asb_fmt(C->text, "    add rsp, %d\n", stk_args * 8);
                    C->sp_delta -= stk_args * 8;
                }
                if (pre_pad) {
                    asb_fmt(C->text, "    add rsp, 8\n");
                    C->sp_delta -= 8;
                }
                if (asm_fn_is_float(node))
                    asb_fmt(C->text, "    movq xmm0, rax\n");
            }
            break;
        }

        default:
            asb_fmt(C->text, "    xor eax, eax\n");
            break;
    }
}

/* ---- Statement code generation ---- */

static void asm_store_var(AsmCtx *C, const char *name) {
    int li = asm_find_local(C, name);
    if (li >= 0) {
        asb_fmt(C->text, "    mov [rbp - %d], rax\n", C->slots[li].offset);
    } else {
        asm_ensure_global(C, name, TYPE_UNKNOWN);
        char sym[128];
        asm_sanitize_sym(name, sym, sizeof(sym));
        asb_fmt(C->text, "    mov [rip + gvar_%s], rax\n", sym);
    }
}

static void asm_load_var(AsmCtx *C, const char *name) {
    int li = asm_find_local(C, name);
    if (li >= 0) {
        asb_fmt(C->text, "    mov rax, [rbp - %d]\n", C->slots[li].offset);
    } else {
        asm_ensure_global(C, name, TYPE_UNKNOWN);
        char sym[128];
        asm_sanitize_sym(name, sym, sizeof(sym));
        asb_fmt(C->text, "    mov rax, [rip + gvar_%s]\n", sym);
    }
}

static void asm_gen_block_stmts(AsmCtx *C, ASTNode *block, int new_scope) {
    if (!block) return;
    if (new_scope) asm_push_scope(C);
    for (ASTNode *s = asm_block_first(block); s; s = s->next)
        asm_gen_stmt(C, s);
    if (new_scope) asm_pop_scope(C);
}

static void asm_gen_stmt(AsmCtx *C, ASTNode *node) {
    if (!node) return;
    switch (node->type) {
        case AST_PROGRAM:
        case AST_BLOCK:
            asm_gen_block_stmts(C, node, node->type == AST_BLOCK);
            break;

        case AST_VAR_DECL:
        case AST_CONST_DECL: {
            const char *name = node->value ? node->value : "v";
            DataType dt = node->data_type;
            if ((dt == TYPE_UNKNOWN || dt == TYPE_AUTO) && node->right)
                dt = asm_expr_type(C, node->right);
            if (!C->in_function && C->scope_depth == 0) {
                asm_ensure_global(C, name, dt);
                if (node->right) {
                    if (dt == TYPE_FLOAT) asm_gen_as_double(C, node->right);
                    else asm_gen_expr(C, node->right);
                    asm_store_var(C, name);
                }
            } else {
                int off = asm_declare_local(C, name, dt);
                if (node->right) {
                    if (dt == TYPE_FLOAT) asm_gen_as_double(C, node->right);
                    else asm_gen_expr(C, node->right);
                } else {
                    asb_fmt(C->text, "    xor eax, eax\n");
                }
                asb_fmt(C->text, "    mov [rbp - %d], rax\n", off);
            }
            break;
        }

        case AST_ASSIGN_STMT: {
            if (!node->left || node->left->type != AST_IDENTIFIER || !node->left->value) break;
            const char *name = node->left->value;
            const char *op = (node->value && node->value[0]) ? node->value : "=";
            DataType lt = asm_expr_type(C, node->left);
            DataType rt = asm_expr_type(C, node->right);

            if (strcmp(op, "=") == 0) {
                if (lt == TYPE_FLOAT) asm_gen_as_double(C, node->right);
                else asm_gen_expr(C, node->right);
                asm_store_var(C, name);
            } else if (strcmp(op, "+=") == 0 && (lt == TYPE_STRING || rt == TYPE_STRING)) {
                C->need_strcat = 1;
                asm_load_var(C, name);
                asm_push_reg(C, "rax");
                asm_gen_as_string(C, node->right);
                asb_fmt(C->text, "    mov rsi, rax\n");
                asm_pop_reg(C, "rdi");
                asm_emit_call(C, "_sub_strcat");
                asm_store_var(C, name);
            } else if (lt == TYPE_FLOAT || rt == TYPE_FLOAT) {
                asm_load_var(C, name);
                if (lt != TYPE_FLOAT) {
                    asb_fmt(C->text, "    cvtsi2sd xmm0, rax\n    movq rax, xmm0\n");
                }
                asm_push_reg(C, "rax");
                asm_gen_as_double(C, node->right);
                asb_fmt(C->text, "    movq xmm1, rax\n");
                asm_pop_reg(C, "rax");
                asb_fmt(C->text, "    movq xmm0, rax\n");
                if (strcmp(op, "+=") == 0)      asb_fmt(C->text, "    addsd xmm0, xmm1\n");
                else if (strcmp(op, "-=") == 0) asb_fmt(C->text, "    subsd xmm0, xmm1\n");
                else if (strcmp(op, "*=") == 0) asb_fmt(C->text, "    mulsd xmm0, xmm1\n");
                else if (strcmp(op, "/=") == 0) asb_fmt(C->text, "    divsd xmm0, xmm1\n");
                else if (strcmp(op, "%=") == 0) asm_emit_call(C, "fmod@PLT");
                asb_fmt(C->text, "    movq rax, xmm0\n");
                asm_store_var(C, name);
            } else {
                asm_load_var(C, name);
                asm_push_reg(C, "rax");
                asm_gen_expr(C, node->right);
                asb_fmt(C->text, "    mov rcx, rax\n");
                asm_pop_reg(C, "rax");
                if (strcmp(op, "+=") == 0)       asb_fmt(C->text, "    add rax, rcx\n");
                else if (strcmp(op, "-=") == 0)  asb_fmt(C->text, "    sub rax, rcx\n");
                else if (strcmp(op, "*=") == 0)  asb_fmt(C->text, "    imul rax, rcx\n");
                else if (strcmp(op, "/=") == 0)  asb_fmt(C->text, "    cqo\n    idiv rcx\n");
                else if (strcmp(op, "%=") == 0)  asb_fmt(C->text, "    cqo\n    idiv rcx\n    mov rax, rdx\n");
                else if (strcmp(op, "&=") == 0)  asb_fmt(C->text, "    and rax, rcx\n");
                else if (strcmp(op, "|=") == 0)  asb_fmt(C->text, "    or rax, rcx\n");
                else if (strcmp(op, "^=") == 0)  asb_fmt(C->text, "    xor rax, rcx\n");
                else if (strcmp(op, "<<=") == 0) asb_fmt(C->text, "    shl rax, cl\n");
                else if (strcmp(op, ">>=") == 0) asb_fmt(C->text, "    sar rax, cl\n");
                asm_store_var(C, name);
            }
            break;
        }

        case AST_IF_STMT: {
            int l_else = asm_lbl(C);
            int l_end  = asm_lbl(C);
            asm_gen_truth(C, node->condition);
            asb_fmt(C->text, "    jz .Lif_else_%d\n", l_else);
            asm_gen_block_stmts(C, node->body, 1);
            asb_fmt(C->text, "    jmp .Lif_end_%d\n", l_end);
            asb_fmt(C->text, ".Lif_else_%d:\n", l_else);
            if (node->right) {
                if (node->right->type == AST_IF_STMT)
                    asm_gen_stmt(C, node->right);
                else
                    asm_gen_block_stmts(C, node->right, 1);
            }
            asb_fmt(C->text, ".Lif_end_%d:\n", l_end);
            break;
        }

        case AST_WHILE_STMT: {
            int l_start = asm_lbl(C);
            int l_end   = asm_lbl(C);
            if (C->break_depth < ASM_MAX_BREAK) C->break_lbls[C->break_depth++] = l_end;
            if (C->cont_depth  < ASM_MAX_BREAK) C->cont_lbls[C->cont_depth++]   = l_start;
            asb_fmt(C->text, ".Lloop_%d:\n", l_start);
            asm_gen_truth(C, node->condition);
            asb_fmt(C->text, "    jz .Lloop_%d\n", l_end);
            asm_gen_block_stmts(C, node->body, 1);
            asb_fmt(C->text, "    jmp .Lloop_%d\n", l_start);
            asb_fmt(C->text, ".Lloop_%d:\n", l_end);
            if (C->break_depth > 0) C->break_depth--;
            if (C->cont_depth  > 0) C->cont_depth--;
            break;
        }

        case AST_DO_WHILE_STMT: {
            int l_start = asm_lbl(C);
            int l_cond  = asm_lbl(C);
            int l_end   = asm_lbl(C);
            if (C->break_depth < ASM_MAX_BREAK) C->break_lbls[C->break_depth++] = l_end;
            if (C->cont_depth  < ASM_MAX_BREAK) C->cont_lbls[C->cont_depth++]   = l_cond;
            asb_fmt(C->text, ".Lloop_%d:\n", l_start);
            asm_gen_block_stmts(C, node->body, 1);
            asb_fmt(C->text, ".Lloop_%d:\n", l_cond);
            asm_gen_truth(C, node->condition);
            asb_fmt(C->text, "    jnz .Lloop_%d\n", l_start);
            asb_fmt(C->text, ".Lloop_%d:\n", l_end);
            if (C->break_depth > 0) C->break_depth--;
            if (C->cont_depth  > 0) C->cont_depth--;
            break;
        }

        case AST_FOR_STMT: {
            const char *var = node->value ? node->value : "i";
            int l_start = asm_lbl(C);
            int l_step  = asm_lbl(C);
            int l_end   = asm_lbl(C);

            ASTNode *range_node = NULL;
            ASTNode *range_call = NULL;
            if (node->children && node->child_count > 0 && node->children[0] &&
                node->children[0]->type == AST_RANGE_EXPR)
                range_node = node->children[0];
            else if (node->condition && node->condition->type == AST_RANGE_EXPR)
                range_node = node->condition;
            else if (node->condition && node->condition->type == AST_CALL_EXPR &&
                     node->condition->value && strcmp(node->condition->value, "range") == 0)
                range_call = node->condition;

            asm_push_scope(C);
            if (C->break_depth < ASM_MAX_BREAK) C->break_lbls[C->break_depth++] = l_end;
            if (C->cont_depth  < ASM_MAX_BREAK) C->cont_lbls[C->cont_depth++]   = l_step;

            if (range_node || range_call) {
                int var_off  = asm_declare_local(C, var, TYPE_INT);
                int end_off  = asm_alloc_temp_slot(C);
                int step_off = asm_alloc_temp_slot(C);
                int has_step = 0;

                if (range_node) {
                    if (range_node->right) {
                        if (range_node->left) asm_gen_expr(C, range_node->left);
                        else asb_fmt(C->text, "    xor eax, eax\n");
                        asb_fmt(C->text, "    mov [rbp - %d], rax\n", var_off);
                        asm_gen_expr(C, range_node->right);
                        asb_fmt(C->text, "    mov [rbp - %d], rax\n", end_off);
                    } else if (range_node->left) {
                        asb_fmt(C->text, "    mov qword ptr [rbp - %d], 0\n", var_off);
                        asm_gen_expr(C, range_node->left);
                        asb_fmt(C->text, "    mov [rbp - %d], rax\n", end_off);
                    } else {
                        asb_fmt(C->text, "    mov qword ptr [rbp - %d], 0\n", var_off);
                        asb_fmt(C->text, "    mov qword ptr [rbp - %d], 0\n", end_off);
                    }
                    asb_fmt(C->text, "    mov qword ptr [rbp - %d], 1\n", step_off);
                } else {
                    if (range_call->child_count == 1) {
                        asb_fmt(C->text, "    mov qword ptr [rbp - %d], 0\n", var_off);
                        asm_gen_expr(C, range_call->children[0]);
                        asb_fmt(C->text, "    mov [rbp - %d], rax\n", end_off);
                        asb_fmt(C->text, "    mov qword ptr [rbp - %d], 1\n", step_off);
                    } else if (range_call->child_count == 2) {
                        asm_gen_expr(C, range_call->children[0]);
                        asb_fmt(C->text, "    mov [rbp - %d], rax\n", var_off);
                        asm_gen_expr(C, range_call->children[1]);
                        asb_fmt(C->text, "    mov [rbp - %d], rax\n", end_off);
                        asb_fmt(C->text, "    mov qword ptr [rbp - %d], 1\n", step_off);
                    } else if (range_call->child_count >= 3) {
                        has_step = 1;
                        asm_gen_expr(C, range_call->children[0]);
                        asb_fmt(C->text, "    mov [rbp - %d], rax\n", var_off);
                        asm_gen_expr(C, range_call->children[1]);
                        asb_fmt(C->text, "    mov [rbp - %d], rax\n", end_off);
                        asm_gen_expr(C, range_call->children[2]);
                        asb_fmt(C->text, "    mov [rbp - %d], rax\n", step_off);
                    }
                }

                asb_fmt(C->text, ".Lloop_%d:\n", l_start);
                asb_fmt(C->text, "    mov rax, [rbp - %d]\n", var_off);
                asb_fmt(C->text, "    mov rcx, [rbp - %d]\n", end_off);
                if (has_step) {
                    int l_neg = asm_lbl(C);
                    int l_body = asm_lbl(C);
                    asb_fmt(C->text, "    mov rdx, [rbp - %d]\n", step_off);
                    asb_fmt(C->text, "    test rdx, rdx\n");
                    asb_fmt(C->text, "    jz .Lloop_%d\n", l_end);
                    asb_fmt(C->text, "    js .Lfor_neg_%d\n", l_neg);
                    asb_fmt(C->text, "    cmp rax, rcx\n    jge .Lloop_%d\n    jmp .Lfor_body_%d\n", l_end, l_body);
                    asb_fmt(C->text, ".Lfor_neg_%d:\n    cmp rax, rcx\n    jle .Lloop_%d\n", l_neg, l_end);
                    asb_fmt(C->text, ".Lfor_body_%d:\n", l_body);
                } else {
                    asb_fmt(C->text, "    cmp rax, rcx\n");
                    asb_fmt(C->text, "    jge .Lloop_%d\n", l_end);
                }
                asm_gen_block_stmts(C, node->body, 1);
                asb_fmt(C->text, ".Lloop_%d:\n", l_step);
                asb_fmt(C->text, "    mov rax, [rbp - %d]\n", var_off);
                asb_fmt(C->text, "    add rax, [rbp - %d]\n", step_off);
                asb_fmt(C->text, "    mov [rbp - %d], rax\n", var_off);
                asb_fmt(C->text, "    jmp .Lloop_%d\n", l_start);
                asb_fmt(C->text, ".Lloop_%d:\n", l_end);
            } else if (node->condition && infer_expr_type(node->condition) == TYPE_STRING) {
                /* Iterate characters of a string */
                C->need_char_at = 1;
                int str_off = asm_alloc_temp_slot(C);
                int len_off = asm_alloc_temp_slot(C);
                int idx_off = asm_alloc_temp_slot(C);
                int var_off = asm_declare_local(C, var, TYPE_STRING);

                asm_gen_expr(C, node->condition);
                asb_fmt(C->text, "    mov [rbp - %d], rax\n", str_off);
                asb_fmt(C->text, "    mov rdi, rax\n");
                asm_emit_call(C, "strlen@PLT");
                asb_fmt(C->text, "    mov [rbp - %d], rax\n", len_off);
                asb_fmt(C->text, "    mov qword ptr [rbp - %d], 0\n", idx_off);

                asb_fmt(C->text, ".Lloop_%d:\n", l_start);
                asb_fmt(C->text, "    mov rax, [rbp - %d]\n", idx_off);
                asb_fmt(C->text, "    cmp rax, [rbp - %d]\n", len_off);
                asb_fmt(C->text, "    jge .Lloop_%d\n", l_end);
                asb_fmt(C->text, "    mov rdi, [rbp - %d]\n", str_off);
                asb_fmt(C->text, "    mov rsi, rax\n");
                asm_emit_call(C, "_sub_char_at");
                asb_fmt(C->text, "    mov [rbp - %d], rax\n", var_off);
                asm_gen_block_stmts(C, node->body, 1);
                asb_fmt(C->text, ".Lloop_%d:\n", l_step);
                asb_fmt(C->text, "    inc qword ptr [rbp - %d]\n", idx_off);
                asb_fmt(C->text, "    jmp .Lloop_%d\n", l_start);
                asb_fmt(C->text, ".Lloop_%d:\n", l_end);
            }

            if (C->break_depth > 0) C->break_depth--;
            if (C->cont_depth  > 0) C->cont_depth--;
            asm_pop_scope(C);
            break;
        }

        case AST_SWITCH_STMT: {
            int l_end = asm_lbl(C);
            DataType st = asm_expr_type(C, node->condition);
            int sw_off = asm_alloc_temp_slot(C);
            if (st == TYPE_FLOAT) asm_gen_as_double(C, node->condition);
            else asm_gen_expr(C, node->condition);
            asb_fmt(C->text, "    mov [rbp - %d], rax\n", sw_off);

            if (C->break_depth < ASM_MAX_BREAK) C->break_lbls[C->break_depth++] = l_end;

            int case_lbls[128];
            int ncases = 0;
            ASTNode *case_nodes[128];
            ASTNode *deflt = switch_default_clause(node);
            int l_deflt = deflt ? asm_lbl(C) : l_end;

            for (int i = 0; i < node->child_count && ncases < 128; i++) {
                ASTNode *c = node->children[i];
                if (!c || c->type != AST_CASE_CLAUSE || c->child_count == 0) continue;
                int cl = asm_lbl(C);
                case_lbls[ncases] = cl;
                case_nodes[ncases] = c;
                ncases++;
                for (int j = 0; j < c->child_count; j++) {
                    ASTNode *val = c->children[j];
                    if (st == TYPE_STRING) {
                        asm_gen_expr(C, val);
                        asb_fmt(C->text, "    mov rsi, rax\n");
                        asb_fmt(C->text, "    mov rdi, [rbp - %d]\n", sw_off);
                        asm_emit_call(C, "strcmp@PLT");
                        asb_fmt(C->text, "    test eax, eax\n    jz .Lsw_%d\n", cl);
                    } else if (st == TYPE_FLOAT) {
                        asm_gen_as_double(C, val);
                        asb_fmt(C->text, "    movsd xmm1, [rbp - %d]\n", sw_off);
                        asb_fmt(C->text, "    ucomisd xmm1, xmm0\n");
                        int l_skip = asm_lbl(C);
                        asb_fmt(C->text, "    jp .Lsw_sk_%d\n    je .Lsw_%d\n.Lsw_sk_%d:\n", l_skip, cl, l_skip);
                    } else {
                        asm_gen_expr(C, val);
                        asb_fmt(C->text, "    cmp [rbp - %d], rax\n    je .Lsw_%d\n", sw_off, cl);
                    }
                }
            }
            if (deflt)
                asb_fmt(C->text, "    jmp .Lsw_%d\n", l_deflt);
            else
                asb_fmt(C->text, "    jmp .Lloop_%d\n", l_end);

            for (int i = 0; i < ncases; i++) {
                asb_fmt(C->text, ".Lsw_%d:\n", case_lbls[i]);
                asm_gen_block_stmts(C, case_nodes[i]->body, 1);
                asb_fmt(C->text, "    jmp .Lloop_%d\n", l_end);
            }
            if (deflt) {
                asb_fmt(C->text, ".Lsw_%d:\n", l_deflt);
                asm_gen_block_stmts(C, deflt->body, 1);
            }
            asb_fmt(C->text, ".Lloop_%d:\n", l_end);
            if (C->break_depth > 0) C->break_depth--;
            break;
        }

        case AST_BREAK_STMT:
            if (C->break_depth > 0)
                asb_fmt(C->text, "    jmp .Lloop_%d\n", C->break_lbls[C->break_depth - 1]);
            break;

        case AST_CONTINUE_STMT:
            if (C->cont_depth > 0)
                asb_fmt(C->text, "    jmp .Lloop_%d\n", C->cont_lbls[C->cont_depth - 1]);
            break;

        case AST_RETURN_STMT: {
            if (node->right) {
                if (expr_is_null_literal(node->right)) {
                    /* Match nullable float convention: NaN when function returns float */
                    ASTNode *cur_fn = infer_enter_function(NULL);
                    infer_enter_function(cur_fn);
                    if (cur_fn && cur_fn->data_type == TYPE_FLOAT) {
                        int id = asm_intern_u64(C, 0x7ff8000000000000ULL);
                        asb_fmt(C->text, "    movsd xmm0, [rip + .Lflt_%d]\n", id);
                        asb_fmt(C->text, "    movq rax, xmm0\n");
                    } else {
                        asb_fmt(C->text, "    xor eax, eax\n");
                    }
                } else {
                    ASTNode *cur_fn = infer_enter_function(NULL);
                    infer_enter_function(cur_fn);
                    if (cur_fn && cur_fn->data_type == TYPE_FLOAT)
                        asm_gen_as_double(C, node->right);
                    else
                        asm_gen_expr(C, node->right);
                }
            } else {
                asb_fmt(C->text, "    xor eax, eax\n");
            }
            asb_fmt(C->text, "    leave\n    ret\n");
            break;
        }

        case AST_CALL_EXPR:
            asm_gen_expr(C, node);
            break;

        default:
            break;
    }
}

static void asm_gen_function(AsmCtx *C, ASTNode *fn) {
    if (!fn || fn->type != AST_FUNCTION_DECL || !fn->value) return;
    char sym[128];
    asm_sanitize_sym(fn->value, sym, sizeof(sym));

    int saved_nslots = C->nslots;
    int saved_next_off = C->next_slot_off;
    int saved_max_off = C->max_frame_off;
    int saved_scope = C->scope_depth;
    int saved_in_fn = C->in_function;
    int saved_sp = C->sp_delta;

    C->nslots = 0;
    C->next_slot_off = 0;
    C->max_frame_off = 0;
    C->scope_depth = 1;
    C->in_function = 1;
    C->sp_delta = 0;

    int est_slots = fn->child_count + asm_count_slots(fn->body) + 8;
    int frame_bytes = ((est_slots * 8 + 15) / 16) * 16;
    if (frame_bytes < 16) frame_bytes = 16;

    ASTNode *prev_fn = infer_enter_function(fn);

    asb_fmt(C->text, "\nfunc_%s:\n", sym);
    asb_fmt(C->text, "    push rbp\n");
    asb_fmt(C->text, "    mov rbp, rsp\n");
    asb_fmt(C->text, "    sub rsp, %d\n", frame_bytes);

    static const char *arg_regs[6] = { "rdi", "rsi", "rdx", "rcx", "r8", "r9" };
    for (int i = 0; i < fn->child_count; i++) {
        ASTNode *p = fn->children[i];
        const char *pname = (p && p->value) ? p->value : "_arg";
        DataType pt = p ? p->data_type : TYPE_INT;
        int off = asm_declare_local(C, pname, pt);
        if (i < 6) {
            asb_fmt(C->text, "    mov [rbp - %d], %s\n", off, arg_regs[i]);
        } else {
            /* Arguments >= 6 live at [rbp + 16 + (i - 6) * 8] */
            asb_fmt(C->text, "    mov rax, [rbp + %d]\n", 16 + (i - 6) * 8);
            asb_fmt(C->text, "    mov [rbp - %d], rax\n", off);
        }
    }

    for (ASTNode *s = asm_block_first(fn->body); s; s = s->next)
        asm_gen_stmt(C, s);

    asb_fmt(C->text, "    xor eax, eax\n");
    asb_fmt(C->text, "    leave\n");
    asb_fmt(C->text, "    ret\n");

    infer_enter_function(prev_fn);

    C->nslots = saved_nslots;
    C->next_slot_off = saved_next_off;
    C->max_frame_off = saved_max_off;
    C->scope_depth = saved_scope;
    C->in_function = saved_in_fn;
    C->sp_delta = saved_sp;
}

/* ---- Emitted runtime helper routines (only emitted when used) ---- */

static void asm_emit_helpers(AsmCtx *C, AsmSB *rt_text, AsmSB *rt_ro) {
    if (C->need_divzero) {
        asb_fmt(rt_ro, ".Lerr_div0:\n    .asciz \"RuntimeError: division by zero\\n\"\n");
        asb_fmt(rt_text,
            "\n_sub_divzero:\n"
            "    push rbp\n    mov rbp, rsp\n"
            "    mov rdi, [rip + stderr@GOTPCREL]\n    mov rdi, [rdi]\n"
            "    lea rsi, [rip + .Lerr_div0]\n    xor eax, eax\n    call fprintf@PLT\n"
            "    mov edi, 70\n    call exit@PLT\n");
    }
    if (C->need_modzero) {
        asb_fmt(rt_ro, ".Lerr_mod0:\n    .asciz \"RuntimeError: modulo by zero\\n\"\n");
        asb_fmt(rt_text,
            "\n_sub_modzero:\n"
            "    push rbp\n    mov rbp, rsp\n"
            "    mov rdi, [rip + stderr@GOTPCREL]\n    mov rdi, [rdi]\n"
            "    lea rsi, [rip + .Lerr_mod0]\n    xor eax, eax\n    call fprintf@PLT\n"
            "    mov edi, 70\n    call exit@PLT\n");
    }
    if (C->need_ipow) {
        asb_fmt(rt_text,
            "\n_sub_ipow:\n"
            "    mov rax, 1\n"
            "    test rsi, rsi\n"
            "    jle .Lipow_done\n"
            ".Lipow_loop:\n"
            "    test rsi, 1\n"
            "    jz .Lipow_even\n"
            "    imul rax, rdi\n"
            ".Lipow_even:\n"
            "    imul rdi, rdi\n"
            "    shr rsi, 1\n"
            "    jnz .Lipow_loop\n"
            ".Lipow_done:\n"
            "    ret\n");
    }
    if (C->need_b2s) {
        asb_fmt(rt_ro, ".Ls_true:\n    .asciz \"true\"\n.Ls_false:\n    .asciz \"false\"\n");
        asb_fmt(rt_text,
            "\n_sub_b2s:\n"
            "    lea rax, [rip + .Ls_false]\n"
            "    lea rcx, [rip + .Ls_true]\n"
            "    test rdi, rdi\n"
            "    cmovnz rax, rcx\n"
            "    ret\n");
    }
    if (C->need_i2s) {
        asb_fmt(rt_ro, ".Lfmt_i2s:\n    .asciz \"%%lld\"\n");
        asb_fmt(rt_text,
            "\n_sub_i2s:\n"
            "    push rbp\n    mov rbp, rsp\n    push rbx\n    sub rsp, 8\n"
            "    mov rbx, rdi\n"
            "    mov edi, 32\n    call malloc@PLT\n"
            "    mov rdi, rax\n    push rax\n    sub rsp, 8\n"
            "    mov esi, 32\n    lea rdx, [rip + .Lfmt_i2s]\n    mov rcx, rbx\n"
            "    xor eax, eax\n    call snprintf@PLT\n"
            "    add rsp, 8\n    pop rax\n    add rsp, 8\n    pop rbx\n    leave\n    ret\n");
    }
    if (C->need_f2s) {
        asb_fmt(rt_ro, ".Lfmt_f2s:\n    .asciz \"%%g\"\n");
        asb_fmt(rt_text,
            "\n_sub_f2s:\n"
            "    push rbp\n    mov rbp, rsp\n    sub rsp, 16\n"
            "    movsd [rbp - 8], xmm0\n"
            "    mov edi, 64\n    call malloc@PLT\n"
            "    mov [rbp - 16], rax\n"
            "    mov rdi, rax\n    mov esi, 64\n    lea rdx, [rip + .Lfmt_f2s]\n"
            "    movsd xmm0, [rbp - 8]\n    mov eax, 1\n    call snprintf@PLT\n"
            "    mov rax, [rbp - 16]\n    leave\n    ret\n");
    }
    if (C->need_strcat) {
        asb_fmt(rt_text,
            "\n_sub_strcat:\n"
            "    push rbp\n    mov rbp, rsp\n    push rbx\n    push r12\n    push r13\n    push r14\n"
            "    mov r12, rdi\n    mov r13, rsi\n"
            "    mov rdi, r12\n    call strlen@PLT\n    mov rbx, rax\n"
            "    mov rdi, r13\n    call strlen@PLT\n    mov r14, rax\n"
            "    lea rdi, [rbx + r14 + 1]\n    call malloc@PLT\n    push rax\n    sub rsp, 8\n"
            "    mov rdi, rax\n    mov rsi, r12\n    mov rdx, rbx\n    call memcpy@PLT\n"
            "    mov rdi, [rsp + 8]\n    add rdi, rbx\n    mov rsi, r13\n    lea rdx, [r14 + 1]\n    call memcpy@PLT\n"
            "    add rsp, 8\n    pop rax\n    pop r14\n    pop r13\n    pop r12\n    pop rbx\n    leave\n    ret\n");
    }
    if (C->need_upper || C->need_lower) {
        if (C->need_upper) {
            asb_fmt(rt_text,
                "\n_sub_upper:\n"
                "    push rbp\n    mov rbp, rsp\n    push rbx\n    push r12\n"
                "    mov r12, rdi\n    call strlen@PLT\n    mov rbx, rax\n"
                "    lea rdi, [rbx + 1]\n    call malloc@PLT\n    mov rdx, rax\n"
                "    xor ecx, ecx\n"
                ".Lup_loop:\n"
                "    cmp rcx, rbx\n    jge .Lup_done\n"
                "    movzx r8d, byte ptr [r12 + rcx]\n"
                "    cmp r8b, 'a'\n    jb .Lup_st\n    cmp r8b, 'z'\n    ja .Lup_st\n"
                "    sub r8b, 32\n"
                ".Lup_st:\n"
                "    mov byte ptr [rdx + rcx], r8b\n    inc rcx\n    jmp .Lup_loop\n"
                ".Lup_done:\n"
                "    mov byte ptr [rdx + rbx], 0\n    mov rax, rdx\n"
                "    pop r12\n    pop rbx\n    leave\n    ret\n");
        }
        if (C->need_lower) {
            asb_fmt(rt_text,
                "\n_sub_lower:\n"
                "    push rbp\n    mov rbp, rsp\n    push rbx\n    push r12\n"
                "    mov r12, rdi\n    call strlen@PLT\n    mov rbx, rax\n"
                "    lea rdi, [rbx + 1]\n    call malloc@PLT\n    mov rdx, rax\n"
                "    xor ecx, ecx\n"
                ".Llo_loop:\n"
                "    cmp rcx, rbx\n    jge .Llo_done\n"
                "    movzx r8d, byte ptr [r12 + rcx]\n"
                "    cmp r8b, 'A'\n    jb .Llo_st\n    cmp r8b, 'Z'\n    ja .Llo_st\n"
                "    add r8b, 32\n"
                ".Llo_st:\n"
                "    mov byte ptr [rdx + rcx], r8b\n    inc rcx\n    jmp .Llo_loop\n"
                ".Llo_done:\n"
                "    mov byte ptr [rdx + rbx], 0\n    mov rax, rdx\n"
                "    pop r12\n    pop rbx\n    leave\n    ret\n");
        }
    }
    if (C->need_trim) {
        asb_fmt(rt_text,
            "\n_sub_trim:\n"
            "    push rbp\n    mov rbp, rsp\n    push rbx\n    push r12\n"
            "    mov r12, rdi\n    call strlen@PLT\n    mov rbx, rax\n"
            "    xor rcx, rcx\n"
            ".Ltr_l:\n"
            "    cmp rcx, rbx\n    jge .Ltr_r\n"
            "    movzx r8d, byte ptr [r12 + rcx]\n"
            "    cmp r8b, 32\n    je .Ltr_l_inc\n    cmp r8b, 9\n    je .Ltr_l_inc\n"
            "    cmp r8b, 10\n    je .Ltr_l_inc\n    cmp r8b, 13\n    jne .Ltr_r\n"
            ".Ltr_l_inc:\n    inc rcx\n    jmp .Ltr_l\n"
            ".Ltr_r:\n"
            "    cmp rbx, rcx\n    jle .Ltr_copy\n"
            "    movzx r8d, byte ptr [r12 + rbx - 1]\n"
            "    cmp r8b, 32\n    je .Ltr_r_dec\n    cmp r8b, 9\n    je .Ltr_r_dec\n"
            "    cmp r8b, 10\n    je .Ltr_r_dec\n    cmp r8b, 13\n    jne .Ltr_copy\n"
            ".Ltr_r_dec:\n    dec rbx\n    jmp .Ltr_r\n"
            ".Ltr_copy:\n"
            "    add r12, rcx\n    sub rbx, rcx\n"
            "    lea rdi, [rbx + 1]\n    call malloc@PLT\n    push rax\n    sub rsp, 8\n"
            "    mov rdi, rax\n    mov rsi, r12\n    mov rdx, rbx\n    call memcpy@PLT\n"
            "    add rsp, 8\n    pop rax\n    mov byte ptr [rax + rbx], 0\n"
            "    pop r12\n    pop rbx\n    leave\n    ret\n");
    }
    if (C->need_char_at) {
        asb_fmt(rt_ro, ".Lerr_ch:\n    .asciz \"RuntimeError: char_at index out of range\\n\"\n");
        asb_fmt(rt_text,
            "\n_sub_char_at:\n"
            "    push rbp\n    mov rbp, rsp\n    push rbx\n    push r12\n"
            "    mov r12, rdi\n    mov rbx, rsi\n"
            "    call strlen@PLT\n"
            "    test rbx, rbx\n    jns .Lca_pos\n    add rbx, rax\n"
            ".Lca_pos:\n"
            "    test rbx, rbx\n    js .Lca_err\n    cmp rbx, rax\n    jge .Lca_err\n"
            "    mov edi, 2\n    call malloc@PLT\n"
            "    movzx ecx, byte ptr [r12 + rbx]\n"
            "    mov byte ptr [rax], cl\n    mov byte ptr [rax + 1], 0\n"
            "    pop r12\n    pop rbx\n    leave\n    ret\n"
            ".Lca_err:\n"
            "    mov rdi, [rip + stderr@GOTPCREL]\n    mov rdi, [rdi]\n"
            "    lea rsi, [rip + .Lerr_ch]\n    xor eax, eax\n    call fprintf@PLT\n"
            "    mov edi, 70\n    call exit@PLT\n");
    }
    if (C->need_substr) {
        asb_fmt(rt_text,
            "\n_sub_substr:\n"
            "    push rbp\n    mov rbp, rsp\n    push rbx\n    push r12\n    push r13\n    push r14\n"
            "    mov r12, rdi\n    mov r13, rsi\n    mov r14, rdx\n    mov rbx, rcx\n"
            "    call strlen@PLT\n"
            "    test rbx, rbx\n    jnz .Lss_has_end\n    mov r14, rax\n"
            ".Lss_has_end:\n"
            "    test r13, r13\n    jns .Lss_s0\n    xor r13d, r13d\n"
            ".Lss_s0:\n    cmp r13, rax\n    jle .Lss_s1\n    mov r13, rax\n"
            ".Lss_s1:\n    test r14, r14\n    jns .Lss_e0\n    xor r14d, r14d\n"
            ".Lss_e0:\n    cmp r14, rax\n    jle .Lss_e1\n    mov r14, rax\n"
            ".Lss_e1:\n    cmp r13, r14\n    jle .Lss_ok\n    mov r13, r14\n"
            ".Lss_ok:\n    mov rbx, r14\n    sub rbx, r13\n"
            "    lea rdi, [rbx + 1]\n    call malloc@PLT\n    push rax\n    sub rsp, 8\n"
            "    mov rdi, rax\n    lea rsi, [r12 + r13]\n    mov rdx, rbx\n    call memcpy@PLT\n"
            "    add rsp, 8\n    pop rax\n    mov byte ptr [rax + rbx], 0\n"
            "    pop r14\n    pop r13\n    pop r12\n    pop rbx\n    leave\n    ret\n");
    }
    if (C->need_contains) {
        asb_fmt(rt_text,
            "\n_sub_contains:\n"
            "    push rbp\n    mov rbp, rsp\n"
            "    call strstr@PLT\n"
            "    test rax, rax\n    setnz al\n    movzx rax, al\n"
            "    leave\n    ret\n");
    }
    if (C->need_starts_with) {
        asb_fmt(rt_text,
            "\n_sub_starts_with:\n"
            "    push rbp\n    mov rbp, rsp\n    push r12\n    push r13\n"
            "    mov r12, rdi\n    mov r13, rsi\n"
            "    mov rdi, r13\n    call strlen@PLT\n"
            "    mov rdx, rax\n    mov rdi, r12\n    mov rsi, r13\n    call strncmp@PLT\n"
            "    test eax, eax\n    setz al\n    movzx rax, al\n"
            "    pop r13\n    pop r12\n    leave\n    ret\n");
    }
    if (C->need_ends_with) {
        asb_fmt(rt_text,
            "\n_sub_ends_with:\n"
            "    push rbp\n    mov rbp, rsp\n    push rbx\n    push r12\n    push r13\n    sub rsp, 8\n"
            "    mov r12, rdi\n    mov r13, rsi\n"
            "    call strlen@PLT\n    mov rbx, rax\n"
            "    mov rdi, r13\n    call strlen@PLT\n"
            "    cmp rax, rbx\n    jg .Lew_no\n"
            "    sub rbx, rax\n    lea rdi, [r12 + rbx]\n    mov rsi, r13\n    call strcmp@PLT\n"
            "    test eax, eax\n    setz al\n    movzx rax, al\n    jmp .Lew_done\n"
            ".Lew_no:\n    xor eax, eax\n"
            ".Lew_done:\n    add rsp, 8\n    pop r13\n    pop r12\n    pop rbx\n    leave\n    ret\n");
    }
    if (C->need_index_of) {
        asb_fmt(rt_text,
            "\n_sub_index_of:\n"
            "    push rbp\n    mov rbp, rsp\n    push r12\n    sub rsp, 8\n"
            "    mov r12, rdi\n"
            "    call strstr@PLT\n"
            "    test rax, rax\n    jz .Lio_no\n"
            "    sub rax, r12\n    jmp .Lio_done\n"
            ".Lio_no:\n    mov rax, -1\n"
            ".Lio_done:\n    add rsp, 8\n    pop r12\n    leave\n    ret\n");
    }
    if (C->need_replace) {
        asb_fmt(rt_text,
            "\n_sub_replace:\n"
            "    push rbp\n    mov rbp, rsp\n    push rbx\n    push r12\n    push r13\n    push r14\n    push r15\n    sub rsp, 24\n"
            "    mov r12, rdi\n    mov r13, rsi\n    mov r14, rdx\n"
            "    mov rdi, r13\n    call strlen@PLT\n    mov [rbp - 48], rax\n"
            "    test rax, rax\n    jnz .Lrp_go\n"
            "    mov rdi, r12\n    call strdup@PLT\n    jmp .Lrp_ret\n"
            ".Lrp_go:\n"
            "    mov rdi, r14\n    call strlen@PLT\n    mov [rbp - 56], rax\n"
            "    mov rdi, r12\n    call strlen@PLT\n    mov [rbp - 64], rax\n"
            "    /* Count occurrences */\n"
            "    xor r15d, r15d\n    mov rbx, r12\n"
            ".Lrp_cnt:\n"
            "    mov rdi, rbx\n    mov rsi, r13\n    call strstr@PLT\n"
            "    test rax, rax\n    jz .Lrp_alloc\n"
            "    inc r15\n    mov rbx, rax\n    add rbx, [rbp - 48]\n    jmp .Lrp_cnt\n"
            ".Lrp_alloc:\n"
            "    mov rax, [rbp - 56]\n    sub rax, [rbp - 48]\n    imul rax, r15\n"
            "    add rax, [rbp - 64]\n    inc rax\n    mov rdi, rax\n    call malloc@PLT\n"
            "    mov r15, rax\n    mov rbx, rax\n"
            ".Lrp_copy:\n"
            "    mov rdi, r12\n    mov rsi, r13\n    call strstr@PLT\n"
            "    test rax, rax\n    jz .Lrp_tail\n"
            "    push rax\n    sub rsp, 8\n"
            "    mov rdx, rax\n    sub rdx, r12\n    mov rdi, rbx\n    mov rsi, r12\n    call memcpy@PLT\n"
            "    add rsp, 8\n    pop rax\n"
            "    mov rcx, rax\n    sub rcx, r12\n    add rbx, rcx\n    lea r12, [rax]\n    add r12, [rbp - 48]\n"
            "    mov rdi, rbx\n    mov rsi, r14\n    mov rdx, [rbp - 56]\n    call memcpy@PLT\n"
            "    add rbx, [rbp - 56]\n    jmp .Lrp_copy\n"
            ".Lrp_tail:\n"
            "    mov rdi, rbx\n    mov rsi, r12\n    call strcpy@PLT\n"
            "    mov rax, r15\n"
            ".Lrp_ret:\n"
            "    add rsp, 24\n    pop r15\n    pop r14\n    pop r13\n    pop r12\n    pop rbx\n    leave\n    ret\n");
    }
    if (C->need_int_from_str) {
        asb_fmt(rt_text,
            "\n_sub_int_from_str:\n"
            "    push rbp\n    mov rbp, rsp\n"
            "    xor esi, esi\n    mov edx, 10\n    call strtoll@PLT\n"
            "    leave\n    ret\n");
    }
    if (C->need_flt_from_str) {
        asb_fmt(rt_text,
            "\n_sub_flt_from_str:\n"
            "    push rbp\n    mov rbp, rsp\n"
            "    xor esi, esi\n    call strtod@PLT\n"
            "    leave\n    ret\n");
    }
}

char* codegen_assembly(ASTNode *ast, const char *source) {
    (void)source;
    if (!ast) return NULL;
    if (asm_check_supported(ast, ast)) return NULL;

    AsmCtx *C = (AsmCtx*)calloc(1, sizeof(AsmCtx));
    if (!C) return NULL;
    C->text   = asb_new();
    C->rodata = asb_new();
    C->bss    = asb_new();
    C->next_lbl = 1;
    if (!C->text || !C->rodata || !C->bss) {
        asb_free(C->text); asb_free(C->rodata); asb_free(C->bss); free(C);
        return NULL;
    }

    globals_collect(&C->globals, ast);

    asb_fmt(C->rodata, ".section .rodata\n");
    asb_fmt(C->rodata, ".Lfmt_int_nl:\n    .asciz \"%%lld\\n\"\n");
    asb_fmt(C->rodata, ".Lfmt_int_sp:\n    .asciz \"%%lld \"\n");
    asb_fmt(C->rodata, ".Lfmt_flt_nl:\n    .asciz \"%%g\\n\"\n");
    asb_fmt(C->rodata, ".Lfmt_flt_sp:\n    .asciz \"%%g \"\n");
    asb_fmt(C->rodata, ".Lfmt_str_nl:\n    .asciz \"%%s\\n\"\n");
    asb_fmt(C->rodata, ".Lfmt_str_sp:\n    .asciz \"%%s \"\n");
    asb_fmt(C->rodata, ".Lfmt_nl:\n    .asciz \"\\n\"\n");

    asb_fmt(C->bss, "\n.section .bss\n    .balign 8\n");

    int main_slots = asm_count_slots(ast) + 8;
    int main_frame = ((main_slots * 8 + 15) / 16) * 16;
    if (main_frame < 16) main_frame = 16;

    asb_fmt(C->text, "\n.section .text\n");
    asb_fmt(C->text, ".globl main\n");
    asb_fmt(C->text, "main:\n");
    asb_fmt(C->text, "    push rbp\n");
    asb_fmt(C->text, "    mov rbp, rsp\n");
    asb_fmt(C->text, "    sub rsp, %d\n", main_frame);

    if (ast->type == AST_PROGRAM || ast->type == AST_BLOCK) {
        for (ASTNode *stmt = asm_block_first(ast); stmt; stmt = stmt->next) {
            if (stmt->type != AST_FUNCTION_DECL)
                asm_gen_stmt(C, stmt);
        }
    }

    asb_fmt(C->text, "    xor eax, eax\n");
    asb_fmt(C->text, "    leave\n");
    asb_fmt(C->text, "    ret\n");

    if (ast->type == AST_PROGRAM || ast->type == AST_BLOCK) {
        for (ASTNode *stmt = asm_block_first(ast); stmt; stmt = stmt->next) {
            if (stmt->type == AST_FUNCTION_DECL)
                asm_gen_function(C, stmt);
        }
    }

    AsmSB *rt_text = asb_new();
    AsmSB *rt_ro   = asb_new();
    asm_emit_helpers(C, rt_text, rt_ro);

    AsmSB *out = asb_new();
    asb_fmt(out, "# Generated x86-64 Assembly (GNU AS Intel Syntax) by SUB Compiler\n");
    asb_fmt(out, "# Build & run: gcc output.s -o output -lm && ./output\n");
    asb_fmt(out, ".intel_syntax noprefix\n\n");
    asb_fmt(out, "%s", C->rodata->buf);
    asb_fmt(out, "%s", rt_ro->buf);
    asb_fmt(out, "%s", C->bss->buf);
    asb_fmt(out, "%s", C->text->buf);
    asb_fmt(out, "%s", rt_text->buf);
    asb_fmt(out, "\n.section .note.GNU-stack,\"\",@progbits\n");

    asb_free(rt_text);
    asb_free(rt_ro);
    asb_free(C->text);
    asb_free(C->rodata);
    asb_free(C->bss);
    free(C);
    return asb_take(out);
}
