/* ========================================
   SUB Language - AST to NIR Lowering
   Compiles full SUB AST (types, globals, locals, shadowing, control flow,
   functions, recursion, arrays, objects, classes, builtins) into NIR.
   ======================================== */

#define _GNU_SOURCE
#include "nir.h"
#include "native_asm.h"
#include "codegen_globals.h"
#include "codegen_infer.h"
#include "codegen_switch.h"
#include "windows_compat.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------
   Compiler state
   ------------------------------------------------------------------------ */

typedef struct {
    const char *name;
    int         slot;
    DataType    type;
    DataType    elem;
    int         is_global;
    int         nullable;
} NVar;

typedef struct {
    const char *name;
    int         fn_id;
    int         nparams;
    DataType    ret_type;
    DataType    param_types[16];
    DataType    param_elems[16];
    DataType    ret_elem;
    ASTNode    *node;
} NFn;

typedef struct {
    int break_lbl;
    int cont_lbl;
    int is_switch;
} NLoop;

typedef struct {
    NirModule  *M;
    NirFunc    *F;
    DataType    ret_type;

    /* Functions table + open-addressed hash table */
    NFn        *fns;
    int         nfns, cfns;
    int        *fn_ht;
    int         fn_ht_cap;

    /* Classes table */
    ASTNode   **classes;
    int         nclasses, cclasses;

    /* Globals */
    NVar       *glbs;
    int         nglbs, cglbs;

    /* Current function locals (lexical stack) */
    NVar       *locs;
    int         nlocs, clocs;

    /* Active loop/switch stack */
    NLoop       loops[64];
    int         nloops;
} LowerCtx;

static uint32_t str_hash(const char *s) {
    if (!s) return 2166136261u;
    return sub_asm_fnv1a_32(s, strlen(s));
}

static void l_fail(LowerCtx *L, const char *fmt, ...) {
    if (L->M->failed) return;
    L->M->failed = 1;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(L->M->err, sizeof(L->M->err), fmt, ap);
    va_end(ap);
}

static int64_t f64_bits(double d) {
    int64_t b = 0; memcpy(&b, &d, 8); return b;
}

static int tag_for_type(DataType t) {
    switch (t) {
        case TYPE_INT:    return NIR_TAG_INT;
        case TYPE_FLOAT:  return NIR_TAG_FLOAT;
        case TYPE_STRING: return NIR_TAG_STRING;
        case TYPE_BOOL:   return NIR_TAG_BOOL;
        case TYPE_ARRAY:  return NIR_TAG_ARRAY;
        case TYPE_OBJECT: return NIR_TAG_OBJECT;
        default:          return NIR_TAG_NULL;
    }
}

static ASTNode *block_first(ASTNode *n) {
    if (!n) return NULL;
    if (n->body) return n->body;
    if (n->children && n->child_count > 0) return n->children[0];
    if (n->left) return n->left;
    return NULL;
}

/* ------------------------------------------------------------------------
   Symbol tables (functions, classes, globals, locals)
   ------------------------------------------------------------------------ */

static void fn_ht_rebuild(LowerCtx *L) {
    int ncap = L->fn_ht_cap ? L->fn_ht_cap * 2 : 64;
    while (ncap < L->nfns * 2) ncap *= 2;
    int *ht = malloc((size_t)ncap * sizeof(int));
    for (int i = 0; i < ncap; i++) ht[i] = -1;
    uint32_t mask = (uint32_t)(ncap - 1);
    for (int i = 0; i < L->nfns; i++) {
        uint32_t h = str_hash(L->fns[i].name) & mask;
        while (ht[h] >= 0) h = (h + 1) & mask;
        ht[h] = i;
    }
    free(L->fn_ht);
    L->fn_ht = ht; L->fn_ht_cap = ncap;
}

static NFn *fn_find(LowerCtx *L, const char *name) {
    if (!name || !L->fn_ht_cap) return NULL;
    uint32_t mask = (uint32_t)(L->fn_ht_cap - 1);
    uint32_t h = str_hash(name) & mask;
    while (L->fn_ht[h] >= 0) {
        NFn *f = &L->fns[L->fn_ht[h]];
        if (!strcmp(f->name, name)) return f;
        h = (h + 1) & mask;
    }
    return NULL;
}

static NFn *fn_add(LowerCtx *L, const char *name, int nparams, ASTNode *node) {
    if (L->nfns == L->cfns) {
        L->cfns = L->cfns ? L->cfns * 2 : 32;
        L->fns = realloc(L->fns, (size_t)L->cfns * sizeof(NFn));
    }
    int idx = L->nfns++;
    NFn *f = &L->fns[idx];
    memset(f, 0, sizeof(*f));
    f->name = name;
    f->nparams = nparams;
    f->fn_id = nir_add_func(L->M, name, nparams);
    f->ret_type = TYPE_INT;
    f->node = node;
    if (L->nfns * 2 >= L->fn_ht_cap) fn_ht_rebuild(L);
    else {
        uint32_t mask = (uint32_t)(L->fn_ht_cap - 1);
        uint32_t h = str_hash(name) & mask;
        while (L->fn_ht[h] >= 0) h = (h + 1) & mask;
        L->fn_ht[h] = idx;
    }
    return f;
}

static ASTNode *class_find(LowerCtx *L, const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < L->nclasses; i++)
        if (L->classes[i]->value && !strcmp(L->classes[i]->value, name))
            return L->classes[i];
    return NULL;
}

static NVar *glb_find(LowerCtx *L, const char *name) {
    if (!name) return NULL;
    for (int i = L->nglbs - 1; i >= 0; i--)
        if (L->glbs[i].name && !strcmp(L->glbs[i].name, name)) return &L->glbs[i];
    return NULL;
}

static NVar *glb_add(LowerCtx *L, const char *name, DataType t, DataType elem) {
    NVar *e = glb_find(L, name);
    if (e) { if (t != TYPE_UNKNOWN) e->type = t; if (elem != TYPE_UNKNOWN) e->elem = elem; return e; }
    if (L->nglbs == L->cglbs) {
        L->cglbs = L->cglbs ? L->cglbs * 2 : 32;
        L->glbs = realloc(L->glbs, (size_t)L->cglbs * sizeof(NVar));
    }
    NVar *v = &L->glbs[L->nglbs];
    memset(v, 0, sizeof(*v));
    v->name = name;
    v->slot = L->M->nglobals++;
    v->type = t;
    v->elem = elem;
    v->is_global = 1;
    L->nglbs++;
    return v;
}

static NVar *loc_find(LowerCtx *L, const char *name) {
    if (!name) return NULL;
    for (int i = L->nlocs - 1; i >= 0; i--)
        if (L->locs[i].name && !strcmp(L->locs[i].name, name)) return &L->locs[i];
    return glb_find(L, name);
}

static NVar *loc_add(LowerCtx *L, const char *name, DataType t, DataType elem) {
    if (L->nlocs == L->clocs) {
        L->clocs = L->clocs ? L->clocs * 2 : 64;
        L->locs = realloc(L->locs, (size_t)L->clocs * sizeof(NVar));
    }
    NVar *v = &L->locs[L->nlocs++];
    memset(v, 0, sizeof(*v));
    v->name = name;
    v->slot = nir_new_local(L->F);
    v->type = t;
    v->elem = elem;
    return v;
}

static NVar *loc_add_param(LowerCtx *L, const char *name, int slot, DataType t, DataType elem) {
    if (L->nlocs == L->clocs) {
        L->clocs = L->clocs ? L->clocs * 2 : 64;
        L->locs = realloc(L->locs, (size_t)L->clocs * sizeof(NVar));
    }
    NVar *v = &L->locs[L->nlocs++];
    memset(v, 0, sizeof(*v));
    v->name = name;
    v->slot = slot;
    v->type = t;
    v->elem = elem;
    return v;
}

/* ------------------------------------------------------------------------
   Type inference helpers
   ------------------------------------------------------------------------ */

static DataType concrete(DataType t) {
    if (t == TYPE_UNKNOWN || t == TYPE_AUTO || t == TYPE_GENERIC || t == TYPE_VOID)
        return TYPE_INT;
    return t;
}

static DataType infer_node_type(LowerCtx *L, ASTNode *n);

static DataType elem_type_of(LowerCtx *L, ASTNode *n) {
    if (!n) return TYPE_INT;
    if (n->type == AST_IDENTIFIER) {
        NVar *v = loc_find(L, n->value);
        if (v && v->elem != TYPE_UNKNOWN && v->elem != TYPE_AUTO) return v->elem;
        DataType vt = infer_elem_type_of_var(n->value);
        if (vt != TYPE_UNKNOWN && vt != TYPE_AUTO) return vt;
    }
    if (n->type == AST_ARRAY_LITERAL) {
        if (n->child_count == 0 && n->elem_type != TYPE_UNKNOWN && n->elem_type != TYPE_AUTO)
            return n->elem_type;
        if (n->child_count > 0) {
            DataType e = infer_node_type(L, n->children[0]);
            if (e != TYPE_UNKNOWN && e != TYPE_AUTO) return e;
        }
    }
    if (n->type == AST_CALL_EXPR && n->value) {
        if (!strcmp(n->value, "split") || !strcmp(n->value, "keys") ||
            !strcmp(n->value, "object_keys") || !strcmp(n->value, "args") ||
            !strcmp(n->value, "list_dir"))
            return TYPE_STRING;
        if (!strcmp(n->value, "read_bytes") || !strcmp(n->value, "range"))
            return TYPE_INT;
        if (!strcmp(n->value, "slice") && n->child_count >= 1) return elem_type_of(L, n->children[0]);
        NFn *fn = fn_find(L, n->value);
        if (fn && fn->ret_elem != TYPE_UNKNOWN && fn->ret_elem != TYPE_AUTO) return fn->ret_elem;
    }
    DataType ie = infer_elem_type(n);
    if (ie != TYPE_UNKNOWN && ie != TYPE_AUTO) return ie;
    return TYPE_INT;
}

static DataType builtin_ret_type(LowerCtx *L, const char *name, ASTNode *call) {
    if (!name) return TYPE_UNKNOWN;
    if (is_print_builtin(name)) return TYPE_VOID;
    if (!strcmp(name, "str") || !strcmp(name, "upper") || !strcmp(name, "lower") ||
        !strcmp(name, "trim") || !strcmp(name, "substr") || !strcmp(name, "substring") ||
        !strcmp(name, "char_at") || !strcmp(name, "replace") || !strcmp(name, "join") ||
        !strcmp(name, "chr") || !strcmp(name, "read_file") || !strcmp(name, "sha256") ||
        !strcmp(name, "type"))
        return TYPE_STRING;
    if (!strcmp(name, "int") || !strcmp(name, "len") || !strcmp(name, "find") ||
        !strcmp(name, "ord") || !strcmp(name, "push") || !strcmp(name, "append") ||
        !strcmp(name, "floor") || !strcmp(name, "ceil") || !strcmp(name, "round") ||
        !strcmp(name, "clear"))
        return TYPE_INT;
    if (!strcmp(name, "float") || !strcmp(name, "sqrt"))
        return TYPE_FLOAT;
    if (!strcmp(name, "bool") || !strcmp(name, "contains") || !strcmp(name, "starts_with") ||
        !strcmp(name, "ends_with") || !strcmp(name, "has_key") || !strcmp(name, "delete_key") ||
        !strcmp(name, "write_file") || !strcmp(name, "file_exists") || !strcmp(name, "mkdir") ||
        !strcmp(name, "remove_file") || !strcmp(name, "remove") || !strcmp(name, "rename") ||
        !strcmp(name, "chmod"))
        return TYPE_BOOL;
    if (!strcmp(name, "split") || !strcmp(name, "object_keys") || !strcmp(name, "slice"))
        return TYPE_ARRAY;
    if (!strcmp(name, "abs") || !strcmp(name, "min") || !strcmp(name, "max") || !strcmp(name, "pow")) {
        if (call && call->child_count >= 1 && infer_node_type(L, call->children[0]) == TYPE_FLOAT)
            return TYPE_FLOAT;
        if (call && call->child_count >= 2 && infer_node_type(L, call->children[1]) == TYPE_FLOAT)
            return TYPE_FLOAT;
        return TYPE_INT;
    }
    if ((!strcmp(name, "pop") || !strcmp(name, "remove")) && call && call->child_count >= 1)
        return elem_type_of(L, call->children[0]);
    return TYPE_UNKNOWN;
}

static DataType infer_node_type(LowerCtx *L, ASTNode *n) {
    if (!n) return TYPE_INT;
    switch (n->type) {
        case AST_LITERAL:
            if (n->data_type != TYPE_UNKNOWN && n->data_type != TYPE_AUTO) return n->data_type;
            return TYPE_INT;
        case AST_IDENTIFIER: {
            NVar *v = loc_find(L, n->value);
            if (v && v->type != TYPE_UNKNOWN && v->type != TYPE_AUTO) return v->type;
            return TYPE_INT;
        }
        case AST_ARRAY_LITERAL:  return TYPE_ARRAY;
        case AST_OBJECT_LITERAL: return TYPE_OBJECT;
        case AST_ARRAY_ACCESS: {
            DataType lt = infer_node_type(L, n->left);
            if (lt == TYPE_STRING) return TYPE_STRING;
            if (lt == TYPE_OBJECT) {
                DataType ie = infer_expr_type(n);
                if (ie != TYPE_UNKNOWN && ie != TYPE_AUTO) return ie;
                if (n->left && n->left->type == AST_IDENTIFIER && n->right &&
                    n->right->type == AST_LITERAL && n->right->data_type == TYPE_STRING && n->right->value) {
                    DataType pt = obj_prop_type(n->left->value, n->right->value);
                    if (pt != TYPE_UNKNOWN && pt != TYPE_AUTO) return pt;
                }
                return TYPE_INT;
            }
            return elem_type_of(L, n->left);
        }
        case AST_MEMBER_ACCESS: {
            if (n->value && !strcmp(n->value, "length")) return TYPE_INT;
            if (n->value && !strcmp(n->value, "new"))    return TYPE_OBJECT;
            DataType ie = infer_expr_type(n);
            if (ie != TYPE_UNKNOWN && ie != TYPE_AUTO) return ie;
            if (n->left && n->left->type == AST_IDENTIFIER && n->value) {
                DataType pt = obj_prop_type(n->left->value, n->value);
                if (pt != TYPE_UNKNOWN && pt != TYPE_AUTO) return pt;
            }
            return TYPE_INT;
        }
        case AST_CALL_EXPR: {
            if (n->left && n->left->type == AST_MEMBER_ACCESS && n->left->value) {
                const char *m = n->left->value;
                if (!strcmp(m, "upper") || !strcmp(m, "lower") || !strcmp(m, "trim") ||
                    !strcmp(m, "replace") || !strcmp(m, "substr") || !strcmp(m, "substring") ||
                    !strcmp(m, "char_at") || !strcmp(m, "join")) return TYPE_STRING;
                if (!strcmp(m, "len") || !strcmp(m, "find") || !strcmp(m, "push")) return TYPE_INT;
                if (!strcmp(m, "contains") || !strcmp(m, "starts_with") || !strcmp(m, "ends_with")) return TYPE_BOOL;
                if (!strcmp(m, "split") || !strcmp(m, "slice")) return TYPE_ARRAY;
                if (!strcmp(m, "pop") || !strcmp(m, "remove")) return elem_type_of(L, n->left->left);
            }
            DataType bt = builtin_ret_type(L, n->value, n);
            if (bt != TYPE_UNKNOWN) return bt;
            NFn *fn = fn_find(L, n->value);
            if (fn) return fn->ret_type;
            return TYPE_INT;
        }
        case AST_UNARY_EXPR: {
            if (n->value && !strcmp(n->value, "!")) return TYPE_BOOL;
            return infer_node_type(L, n->left ? n->left : n->right);
        }
        case AST_BINARY_EXPR: {
            const char *op = n->value ? n->value : "";
            if (!strcmp(op, "==") || !strcmp(op, "!=") || !strcmp(op, "<") || !strcmp(op, "<=") ||
                !strcmp(op, ">")  || !strcmp(op, ">=") || !strcmp(op, "&&") || !strcmp(op, "||"))
                return TYPE_BOOL;
            DataType lt = infer_node_type(L, n->left);
            DataType rt = infer_node_type(L, n->right);
            if (!strcmp(op, "+") && (lt == TYPE_STRING || rt == TYPE_STRING)) return TYPE_STRING;
            if (lt == TYPE_FLOAT || rt == TYPE_FLOAT) return TYPE_FLOAT;
            return TYPE_INT;
        }
        case AST_TERNARY_EXPR: {
            DataType a = infer_node_type(L, n->left), b = infer_node_type(L, n->right);
            if (a == TYPE_STRING || b == TYPE_STRING) return TYPE_STRING;
            if (a == TYPE_FLOAT  || b == TYPE_FLOAT)  return TYPE_FLOAT;
            return a;
        }
        default:
            return TYPE_INT;
    }
}

/* ------------------------------------------------------------------------
   Code emission helpers
   ------------------------------------------------------------------------ */

static void call_rt1(LowerCtx *L, NirRtId id, uint8_t dst, uint8_t a0) {
    nir_arg(L->F, 0, a0);
    nir_call(L->F, dst, L->M->rt_id[id], 1);
}
static void call_rt2(LowerCtx *L, NirRtId id, uint8_t dst, uint8_t a0, uint8_t a1) {
    nir_arg(L->F, 0, a0); nir_arg(L->F, 1, a1);
    nir_call(L->F, dst, L->M->rt_id[id], 2);
}
static void call_rt3(LowerCtx *L, NirRtId id, uint8_t dst, uint8_t a0, uint8_t a1, uint8_t a2) {
    nir_arg(L->F, 0, a0); nir_arg(L->F, 1, a1); nir_arg(L->F, 2, a2);
    nir_call(L->F, dst, L->M->rt_id[id], 3);
}
static void call_rt4(LowerCtx *L, NirRtId id, uint8_t dst, uint8_t a0, uint8_t a1, uint8_t a2, uint8_t a3) {
    nir_arg(L->F, 0, a0); nir_arg(L->F, 1, a1); nir_arg(L->F, 2, a2); nir_arg(L->F, 3, a3);
    nir_call(L->F, dst, L->M->rt_id[id], 4);
}

/* Convert value in V0 from `from` to `to`, leaving result in V0. */
static void emit_convert(LowerCtx *L, DataType from, DataType to) {
    if (from == to || to == TYPE_UNKNOWN || to == TYPE_AUTO || to == TYPE_VOID) return;
    if (to == TYPE_FLOAT) {
        if (from == TYPE_INT || from == TYPE_BOOL || from == TYPE_UNKNOWN) {
            nir_un(L->F, NIR_I2F, V0, V0);
        } else if (from == TYPE_STRING) {
            call_rt1(L, NRT_STRTOD, V0, V0);
        } else if (from == TYPE_NULL) {
            nir_imm(L->F, V0, f64_bits(0.0));
        }
    } else if (to == TYPE_INT) {
        if (from == TYPE_FLOAT) {
            nir_un(L->F, NIR_F2I, V0, V0);
        } else if (from == TYPE_STRING) {
            call_rt1(L, NRT_STRTOL, V0, V0);
        } else if (from == TYPE_NULL) {
            nir_imm(L->F, V0, 0);
        }
    } else if (to == TYPE_BOOL) {
        if (from == TYPE_FLOAT) {
            nir_imm(L->F, V1, f64_bits(0.0));
            nir_bin(L->F, NIR_FNE, V0, V0, V1);
        } else if (from == TYPE_STRING) {
            call_rt1(L, NRT_STRLEN, V0, V0);
            nir_imm(L->F, V1, 0);
            nir_bin(L->F, NIR_NE, V0, V0, V1);
        } else {
            nir_imm(L->F, V1, 0);
            nir_bin(L->F, NIR_NE, V0, V0, V1);
        }
    } else if (to == TYPE_STRING) {
        if (from == TYPE_INT || from == TYPE_UNKNOWN) {
            call_rt1(L, NRT_I2S, V0, V0);
        } else if (from == TYPE_FLOAT) {
            call_rt1(L, NRT_F2S, V0, V0);
        } else if (from == TYPE_BOOL) {
            call_rt1(L, NRT_B2S, V0, V0);
        } else if (from == TYPE_NULL) {
            nir_rodata(L->F, V0, nir_intern_str(L->M, "null"));
        }
    }
}

static DataType gen_expr(LowerCtx *L, ASTNode *n);
static void gen_stmt(LowerCtx *L, ASTNode *n);
static void gen_block(LowerCtx *L, ASTNode *n);

static void gen_as(LowerCtx *L, ASTNode *n, DataType want) {
    DataType got = gen_expr(L, n);
    emit_convert(L, got, want);
}

static void gen_var_load(LowerCtx *L, NVar *v, uint8_t dst) {
    if (v->is_global) nir_ld_glb(L->F, dst, v->slot);
    else              nir_ld_loc(L->F, dst, v->slot);
}

static void gen_var_store(LowerCtx *L, NVar *v, uint8_t src) {
    if (v->is_global) nir_st_glb(L->F, v->slot, src);
    else              nir_st_loc(L->F, v->slot, src);
}

/* ------------------------------------------------------------------------
   Builtins & Method Calls
   ------------------------------------------------------------------------ */

static int try_gen_method_call(LowerCtx *L, ASTNode *n, DataType *out_t) {
    if (!n->left || n->left->type != AST_MEMBER_ACCESS || !n->left->value) return 0;
    ASTNode *recv = n->left->left;
    const char *m = n->left->value;
    DataType rt = infer_node_type(L, recv);

    int s_recv = nir_new_local(L->F);
    gen_expr(L, recv);
    nir_st_loc(L->F, s_recv, V0);

    if (!strcmp(m, "len") || !strcmp(m, "length")) {
        nir_ld_loc(L->F, V0, s_recv);
        if (rt == TYPE_STRING) call_rt1(L, NRT_STRLEN, V0, V0);
        else if (rt == TYPE_OBJECT) nir_ld64(L->F, V0, V0, NIR_OBJ_COUNT);
        else nir_ld64(L->F, V0, V0, NIR_ARR_COUNT);
        *out_t = TYPE_INT; return 1;
    }
    if (rt == TYPE_STRING) {
        if (!strcmp(m, "upper")) {
            nir_ld_loc(L->F, V0, s_recv); nir_imm(L->F, V1, 1);
            call_rt2(L, NRT_STRCASE, V0, V0, V1); *out_t = TYPE_STRING; return 1;
        }
        if (!strcmp(m, "lower")) {
            nir_ld_loc(L->F, V0, s_recv); nir_imm(L->F, V1, 0);
            call_rt2(L, NRT_STRCASE, V0, V0, V1); *out_t = TYPE_STRING; return 1;
        }
        if (!strcmp(m, "trim")) {
            nir_ld_loc(L->F, V0, s_recv);
            call_rt1(L, NRT_TRIM, V0, V0); *out_t = TYPE_STRING; return 1;
        }
        if (!strcmp(m, "contains") && n->child_count >= 1) {
            gen_as(L, n->children[0], TYPE_STRING);
            nir_ld_loc(L->F, V1, s_recv);
            call_rt2(L, NRT_CONTAINS, V0, V1, V0); *out_t = TYPE_BOOL; return 1;
        }
        if (!strcmp(m, "find") && n->child_count >= 1) {
            gen_as(L, n->children[0], TYPE_STRING);
            nir_ld_loc(L->F, V1, s_recv);
            call_rt2(L, NRT_FIND, V0, V1, V0); *out_t = TYPE_INT; return 1;
        }
        if (!strcmp(m, "split") && n->child_count >= 1) {
            gen_as(L, n->children[0], TYPE_STRING);
            nir_ld_loc(L->F, V1, s_recv);
            call_rt2(L, NRT_SPLIT, V0, V1, V0); *out_t = TYPE_ARRAY; return 1;
        }
        if (!strcmp(m, "char_at") && n->child_count >= 1) {
            gen_as(L, n->children[0], TYPE_INT);
            nir_ld_loc(L->F, V1, s_recv);
            call_rt2(L, NRT_CHARAT, V0, V1, V0); *out_t = TYPE_STRING; return 1;
        }
        if (!strcmp(m, "substr") && n->child_count >= 2) {
            int s_a = nir_new_local(L->F);
            gen_as(L, n->children[0], TYPE_INT); nir_st_loc(L->F, s_a, V0);
            gen_as(L, n->children[1], TYPE_INT);
            nir_ld_loc(L->F, V1, s_recv); nir_ld_loc(L->F, V2, s_a);
            call_rt3(L, NRT_SUBSTR, V0, V1, V2, V0); *out_t = TYPE_STRING; return 1;
        }
        if (!strcmp(m, "replace") && n->child_count >= 2) {
            int s_a = nir_new_local(L->F);
            gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_a, V0);
            gen_as(L, n->children[1], TYPE_STRING);
            nir_ld_loc(L->F, V1, s_recv); nir_ld_loc(L->F, V2, s_a);
            call_rt3(L, NRT_REPLACE, V0, V1, V2, V0); *out_t = TYPE_STRING; return 1;
        }
        if (!strcmp(m, "starts_with") && n->child_count >= 1) {
            gen_as(L, n->children[0], TYPE_STRING);
            nir_ld_loc(L->F, V1, s_recv);
            call_rt2(L, NRT_FIND, V0, V1, V0);
            nir_imm(L->F, V1, 0); nir_bin(L->F, NIR_EQ, V0, V0, V1);
            *out_t = TYPE_BOOL; return 1;
        }
        if (!strcmp(m, "ends_with") && n->child_count >= 1) {
            int s_p = nir_new_local(L->F), s_sl = nir_new_local(L->F), s_pl = nir_new_local(L->F);
            gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_p, V0);
            call_rt1(L, NRT_STRLEN, V0, V0); nir_st_loc(L->F, s_pl, V0);
            nir_ld_loc(L->F, V0, s_recv); call_rt1(L, NRT_STRLEN, V0, V0); nir_st_loc(L->F, s_sl, V0);
            int L_no = nir_new_label(L->F), L_end = nir_new_label(L->F);
            nir_ld_loc(L->F, V1, s_pl);
            nir_bin(L->F, NIR_LT, V2, V0, V1); nir_jnz(L->F, V2, L_no);
            nir_bin(L->F, NIR_SUB, V2, V0, V1);
            nir_ld_loc(L->F, V0, s_recv); nir_bin(L->F, NIR_ADD, V0, V0, V2);
            nir_ld_loc(L->F, V1, s_p);
            call_rt2(L, NRT_STRCMP, V0, V0, V1);
            nir_imm(L->F, V1, 0); nir_bin(L->F, NIR_EQ, V0, V0, V1); nir_jmp(L->F, L_end);
            nir_label(L->F, L_no); nir_imm(L->F, V0, 0);
            nir_label(L->F, L_end);
            *out_t = TYPE_BOOL; return 1;
        }
    }
    if (rt == TYPE_ARRAY) {
        if ((!strcmp(m, "push") || !strcmp(m, "append")) && n->child_count >= 1) {
            gen_expr(L, n->children[0]);
            nir_ld_loc(L->F, V1, s_recv);
            call_rt2(L, NRT_ARR_PUSH, V0, V1, V0); *out_t = TYPE_INT; return 1;
        }
        if (!strcmp(m, "pop")) {
            nir_ld_loc(L->F, V0, s_recv);
            call_rt1(L, NRT_ARR_POP, V0, V0); *out_t = elem_type_of(L, recv); return 1;
        }
        if (!strcmp(m, "clear")) {
            nir_ld_loc(L->F, V0, s_recv);
            call_rt1(L, NRT_ARR_CLEAR, V0, V0); *out_t = TYPE_INT; return 1;
        }
        if (!strcmp(m, "remove") && n->child_count >= 1) {
            gen_as(L, n->children[0], TYPE_INT);
            nir_ld_loc(L->F, V1, s_recv);
            call_rt2(L, NRT_ARR_REMOVE, V0, V1, V0); *out_t = elem_type_of(L, recv); return 1;
        }
        if (!strcmp(m, "slice") && n->child_count >= 2) {
            int s_a = nir_new_local(L->F);
            gen_as(L, n->children[0], TYPE_INT); nir_st_loc(L->F, s_a, V0);
            gen_as(L, n->children[1], TYPE_INT);
            nir_ld_loc(L->F, V1, s_recv); nir_ld_loc(L->F, V2, s_a);
            call_rt3(L, NRT_ARR_SLICE, V0, V1, V2, V0); *out_t = TYPE_ARRAY; return 1;
        }
        if (!strcmp(m, "join")) {
            if (n->child_count >= 1) gen_as(L, n->children[0], TYPE_STRING);
            else nir_rodata(L->F, V0, nir_intern_str(L->M, ""));
            nir_ld_loc(L->F, V1, s_recv);
            nir_imm(L->F, V2, tag_for_type(elem_type_of(L, recv)));
            call_rt3(L, NRT_JOIN, V0, V1, V0, V2); *out_t = TYPE_STRING; return 1;
        }
    }
    return 0;
}

static int try_gen_builtin(LowerCtx *L, ASTNode *n, DataType *out_t) {
    const char *name = n->value;
    if (!name) return 0;

    if (is_print_builtin(name)) {
        for (int i = 0; i < n->child_count; i++) {
            if (i > 0) {
                nir_rodata(L->F, V0, nir_intern_str(L->M, " "));
                call_rt1(L, NRT_PUTS, V0, V0);
            }
            ASTNode *a = n->children[i];
            DataType at = gen_expr(L, a);
            if (at == TYPE_ARRAY) {
                nir_imm(L->F, V1, tag_for_type(elem_type_of(L, a)));
                call_rt2(L, NRT_ARR_STR, V0, V0, V1);
            } else if (at == TYPE_OBJECT) {
                call_rt1(L, NRT_OBJ_STR, V0, V0);
            } else {
                emit_convert(L, at, TYPE_STRING);
            }
            call_rt1(L, NRT_PUTS, V0, V0);
        }
        nir_rodata(L->F, V0, nir_intern_str(L->M, "\n"));
        call_rt1(L, NRT_PUTS, V0, V0);
        nir_imm(L->F, V0, 0);
        *out_t = TYPE_VOID;
        return 1;
    }

    if (!strcmp(name, "len") && n->child_count >= 1) {
        DataType t = gen_expr(L, n->children[0]);
        if (t == TYPE_STRING) call_rt1(L, NRT_STRLEN, V0, V0);
        else if (t == TYPE_OBJECT) nir_ld64(L->F, V0, V0, NIR_OBJ_COUNT);
        else nir_ld64(L->F, V0, V0, NIR_ARR_COUNT);
        *out_t = TYPE_INT; return 1;
    }
    if (!strcmp(name, "str") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_STRING); *out_t = TYPE_STRING; return 1;
    }
    if (!strcmp(name, "int") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_INT); *out_t = TYPE_INT; return 1;
    }
    if (!strcmp(name, "float") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_FLOAT); *out_t = TYPE_FLOAT; return 1;
    }
    if (!strcmp(name, "bool") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_BOOL); *out_t = TYPE_BOOL; return 1;
    }
    if (!strcmp(name, "type") && n->child_count >= 1) {
        DataType t = infer_node_type(L, n->children[0]);
        const char *ts = t == TYPE_INT ? "int" : t == TYPE_FLOAT ? "float" :
                         t == TYPE_STRING ? "string" : t == TYPE_BOOL ? "bool" :
                         t == TYPE_ARRAY ? "array" : t == TYPE_OBJECT ? "object" : "null";
        nir_rodata(L->F, V0, nir_intern_str(L->M, ts));
        *out_t = TYPE_STRING; return 1;
    }
    if (!strcmp(name, "abs") && n->child_count >= 1) {
        DataType t = gen_expr(L, n->children[0]);
        if (t == TYPE_FLOAT) {
            nir_imm(L->F, V1, 0x7FFFFFFFFFFFFFFFLL);
            nir_bin(L->F, NIR_AND, V0, V0, V1);
            *out_t = TYPE_FLOAT;
        } else {
            int L_p = nir_new_label(L->F);
            nir_imm(L->F, V1, 0); nir_bin(L->F, NIR_GE, V2, V0, V1); nir_jnz(L->F, V2, L_p);
            nir_un(L->F, NIR_NEG, V0, V0);
            nir_label(L->F, L_p);
            *out_t = TYPE_INT;
        }
        return 1;
    }
    if (!strcmp(name, "sqrt") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_FLOAT);
        nir_un(L->F, NIR_FSQRT, V0, V0);
        *out_t = TYPE_FLOAT; return 1;
    }
    if (!strcmp(name, "floor") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_FLOAT);
        int s_x = nir_new_local(L->F); nir_st_loc(L->F, s_x, V0);
        nir_un(L->F, NIR_F2I, V1, V0);
        nir_un(L->F, NIR_I2F, V2, V1);
        nir_ld_loc(L->F, V0, s_x);
        int L_ok = nir_new_label(L->F);
        nir_bin(L->F, NIR_FGE, V3, V0, V2); nir_jnz(L->F, V3, L_ok);
        nir_imm(L->F, V3, 1); nir_bin(L->F, NIR_SUB, V1, V1, V3);
        nir_label(L->F, L_ok);
        nir_mov(L->F, V0, V1); *out_t = TYPE_INT; return 1;
    }
    if (!strcmp(name, "ceil") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_FLOAT);
        int s_x = nir_new_local(L->F); nir_st_loc(L->F, s_x, V0);
        nir_un(L->F, NIR_F2I, V1, V0);
        nir_un(L->F, NIR_I2F, V2, V1);
        nir_ld_loc(L->F, V0, s_x);
        int L_ok = nir_new_label(L->F);
        nir_bin(L->F, NIR_FLE, V3, V0, V2); nir_jnz(L->F, V3, L_ok);
        nir_imm(L->F, V3, 1); nir_bin(L->F, NIR_ADD, V1, V1, V3);
        nir_label(L->F, L_ok);
        nir_mov(L->F, V0, V1); *out_t = TYPE_INT; return 1;
    }
    if (!strcmp(name, "round") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_FLOAT);
        int L_neg = nir_new_label(L->F), L_done = nir_new_label(L->F);
        nir_imm(L->F, V1, f64_bits(0.0)); nir_bin(L->F, NIR_FLT, V2, V0, V1); nir_jnz(L->F, V2, L_neg);
        nir_imm(L->F, V1, f64_bits(0.5)); nir_bin(L->F, NIR_FADD, V0, V0, V1); nir_jmp(L->F, L_done);
        nir_label(L->F, L_neg);
        nir_imm(L->F, V1, f64_bits(0.5)); nir_bin(L->F, NIR_FSUB, V0, V0, V1);
        nir_label(L->F, L_done);
        nir_un(L->F, NIR_F2I, V0, V0); *out_t = TYPE_INT; return 1;
    }
    if ((!strcmp(name, "min") || !strcmp(name, "max")) && n->child_count >= 2) {
        int is_max = !strcmp(name, "max");
        DataType t = (infer_node_type(L, n->children[0]) == TYPE_FLOAT ||
                      infer_node_type(L, n->children[1]) == TYPE_FLOAT) ? TYPE_FLOAT : TYPE_INT;
        int s_a = nir_new_local(L->F);
        gen_as(L, n->children[0], t); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], t);
        nir_ld_loc(L->F, V1, s_a);
        int L_keep = nir_new_label(L->F);
        if (t == TYPE_FLOAT) nir_bin(L->F, is_max ? NIR_FGT : NIR_FLT, V2, V0, V1);
        else                 nir_bin(L->F, is_max ? NIR_GT  : NIR_LT,  V2, V0, V1);
        nir_jnz(L->F, V2, L_keep);
        nir_mov(L->F, V0, V1);
        nir_label(L->F, L_keep);
        *out_t = t; return 1;
    }
    if (!strcmp(name, "pow") && n->child_count >= 2) {
        DataType t = (infer_node_type(L, n->children[0]) == TYPE_FLOAT ||
                      infer_node_type(L, n->children[1]) == TYPE_FLOAT) ? TYPE_FLOAT : TYPE_INT;
        int s_a = nir_new_local(L->F);
        gen_as(L, n->children[0], t); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], t);
        nir_ld_loc(L->F, V1, s_a);
        call_rt2(L, t == TYPE_FLOAT ? NRT_FPOW : NRT_IPOW, V0, V1, V0);
        *out_t = t; return 1;
    }

    /* String builtins */
    if (!strcmp(name, "upper") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_STRING); nir_imm(L->F, V1, 1);
        call_rt2(L, NRT_STRCASE, V0, V0, V1); *out_t = TYPE_STRING; return 1;
    }
    if (!strcmp(name, "lower") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_STRING); nir_imm(L->F, V1, 0);
        call_rt2(L, NRT_STRCASE, V0, V0, V1); *out_t = TYPE_STRING; return 1;
    }
    if (!strcmp(name, "trim") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_STRING);
        call_rt1(L, NRT_TRIM, V0, V0); *out_t = TYPE_STRING; return 1;
    }
    if (!strcmp(name, "find") && n->child_count >= 2) {
        int s_a = nir_new_local(L->F);
        gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], TYPE_STRING);
        nir_ld_loc(L->F, V1, s_a); call_rt2(L, NRT_FIND, V0, V1, V0); *out_t = TYPE_INT; return 1;
    }
    if (!strcmp(name, "contains") && n->child_count >= 2) {
        int s_a = nir_new_local(L->F);
        gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], TYPE_STRING);
        nir_ld_loc(L->F, V1, s_a); call_rt2(L, NRT_CONTAINS, V0, V1, V0); *out_t = TYPE_BOOL; return 1;
    }
    if ((!strcmp(name, "substring") || !strcmp(name, "substr")) && n->child_count >= 2) {
        /* SUB substring(s, start[, end]): both bounds clamped into [0, strlen(s)],
           length = max(0, end - start). */
        int s_str = nir_new_local(L->F), s_start = nir_new_local(L->F), s_end = nir_new_local(L->F);
        int L_s0 = nir_new_label(L->F), L_len = nir_new_label(L->F);
        gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_str, V0);
        gen_as(L, n->children[1], TYPE_INT);
        /* clamp negative start to 0 before computing (end - start) */
        nir_imm(L->F, V1, 0);
        nir_bin(L->F, NIR_GE, V2, V0, V1); nir_jnz(L->F, V2, L_s0);
        nir_imm(L->F, V0, 0);
        nir_label(L->F, L_s0);
        nir_st_loc(L->F, s_start, V0);
        if (n->child_count >= 3) {
            gen_as(L, n->children[2], TYPE_INT);
        } else {
            nir_ld_loc(L->F, V0, s_str);
            call_rt1(L, NRT_STRLEN, V0, V0);
        }
        nir_st_loc(L->F, s_end, V0);
        nir_ld_loc(L->F, V1, s_start);
        nir_bin(L->F, NIR_SUB, V2, V0, V1); /* len = end - start */
        nir_imm(L->F, V3, 0);
        nir_bin(L->F, NIR_GE, V4, V2, V3); nir_jnz(L->F, V4, L_len);
        nir_imm(L->F, V2, 0);
        nir_label(L->F, L_len);
        nir_ld_loc(L->F, V0, s_str);
        call_rt3(L, NRT_SUBSTR, V0, V0, V1, V2); *out_t = TYPE_STRING; return 1;
    }
    if (!strcmp(name, "char_at") && n->child_count >= 2) {
        int s_a = nir_new_local(L->F);
        gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], TYPE_INT);
        nir_ld_loc(L->F, V1, s_a); call_rt2(L, NRT_CHARAT, V0, V1, V0); *out_t = TYPE_STRING; return 1;
    }
    if (!strcmp(name, "replace") && n->child_count >= 3) {
        int s_a = nir_new_local(L->F), s_b = nir_new_local(L->F);
        gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], TYPE_STRING); nir_st_loc(L->F, s_b, V0);
        gen_as(L, n->children[2], TYPE_STRING);
        nir_ld_loc(L->F, V1, s_a); nir_ld_loc(L->F, V2, s_b);
        call_rt3(L, NRT_REPLACE, V0, V1, V2, V0); *out_t = TYPE_STRING; return 1;
    }
    if (!strcmp(name, "split") && n->child_count >= 1) {
        int s_a = nir_new_local(L->F);
        gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_a, V0);
        if (n->child_count >= 2) gen_as(L, n->children[1], TYPE_STRING);
        else nir_rodata(L->F, V0, nir_intern_str(L->M, " "));
        nir_ld_loc(L->F, V1, s_a); call_rt2(L, NRT_SPLIT, V0, V1, V0); *out_t = TYPE_ARRAY; return 1;
    }
    if (!strcmp(name, "join") && n->child_count >= 1) {
        int s_a = nir_new_local(L->F);
        gen_expr(L, n->children[0]); nir_st_loc(L->F, s_a, V0);
        if (n->child_count >= 2) gen_as(L, n->children[1], TYPE_STRING);
        else nir_rodata(L->F, V0, nir_intern_str(L->M, ""));
        nir_ld_loc(L->F, V1, s_a);
        nir_imm(L->F, V2, tag_for_type(elem_type_of(L, n->children[0])));
        call_rt3(L, NRT_JOIN, V0, V1, V0, V2); *out_t = TYPE_STRING; return 1;
    }
    if (!strcmp(name, "ord") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_STRING); call_rt1(L, NRT_ORD, V0, V0); *out_t = TYPE_INT; return 1;
    }
    if (!strcmp(name, "chr") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_INT); call_rt1(L, NRT_CHR, V0, V0); *out_t = TYPE_STRING; return 1;
    }
    if (!strcmp(name, "starts_with") && n->child_count >= 2) {
        int s_a = nir_new_local(L->F);
        gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], TYPE_STRING);
        nir_ld_loc(L->F, V1, s_a); call_rt2(L, NRT_FIND, V0, V1, V0);
        nir_imm(L->F, V1, 0); nir_bin(L->F, NIR_EQ, V0, V0, V1); *out_t = TYPE_BOOL; return 1;
    }
    if (!strcmp(name, "ends_with") && n->child_count >= 2) {
        int s_s = nir_new_local(L->F), s_p = nir_new_local(L->F), s_sl = nir_new_local(L->F), s_pl = nir_new_local(L->F);
        gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_s, V0);
        call_rt1(L, NRT_STRLEN, V0, V0); nir_st_loc(L->F, s_sl, V0);
        gen_as(L, n->children[1], TYPE_STRING); nir_st_loc(L->F, s_p, V0);
        call_rt1(L, NRT_STRLEN, V0, V0); nir_st_loc(L->F, s_pl, V0);
        int L_no = nir_new_label(L->F), L_end = nir_new_label(L->F);
        nir_ld_loc(L->F, V0, s_sl); nir_ld_loc(L->F, V1, s_pl);
        nir_bin(L->F, NIR_LT, V2, V0, V1); nir_jnz(L->F, V2, L_no);
        nir_bin(L->F, NIR_SUB, V2, V0, V1);
        nir_ld_loc(L->F, V0, s_s); nir_bin(L->F, NIR_ADD, V0, V0, V2);
        nir_ld_loc(L->F, V1, s_p); call_rt2(L, NRT_STRCMP, V0, V0, V1);
        nir_imm(L->F, V1, 0); nir_bin(L->F, NIR_EQ, V0, V0, V1); nir_jmp(L->F, L_end);
        nir_label(L->F, L_no); nir_imm(L->F, V0, 0);
        nir_label(L->F, L_end); *out_t = TYPE_BOOL; return 1;
    }

    /* Array builtins */
    if ((!strcmp(name, "push") || !strcmp(name, "append")) && n->child_count >= 2) {
        int s_a = nir_new_local(L->F);
        gen_expr(L, n->children[0]); nir_st_loc(L->F, s_a, V0);
        gen_expr(L, n->children[1]);
        nir_ld_loc(L->F, V1, s_a); call_rt2(L, NRT_ARR_PUSH, V0, V1, V0); *out_t = TYPE_INT; return 1;
    }
    if (!strcmp(name, "pop") && n->child_count >= 1) {
        gen_expr(L, n->children[0]); call_rt1(L, NRT_ARR_POP, V0, V0);
        *out_t = elem_type_of(L, n->children[0]); return 1;
    }
    if (!strcmp(name, "slice") && n->child_count >= 3) {
        int s_a = nir_new_local(L->F), s_b = nir_new_local(L->F);
        gen_expr(L, n->children[0]); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], TYPE_INT); nir_st_loc(L->F, s_b, V0);
        gen_as(L, n->children[2], TYPE_INT);
        nir_ld_loc(L->F, V1, s_a); nir_ld_loc(L->F, V2, s_b);
        call_rt3(L, NRT_ARR_SLICE, V0, V1, V2, V0); *out_t = TYPE_ARRAY; return 1;
    }
    if (!strcmp(name, "remove") && n->child_count >= 2) {
        int s_a = nir_new_local(L->F);
        gen_expr(L, n->children[0]); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], TYPE_INT);
        nir_ld_loc(L->F, V1, s_a); call_rt2(L, NRT_ARR_REMOVE, V0, V1, V0);
        *out_t = elem_type_of(L, n->children[0]); return 1;
    }
    if (!strcmp(name, "clear") && n->child_count >= 1) {
        gen_expr(L, n->children[0]); call_rt1(L, NRT_ARR_CLEAR, V0, V0); *out_t = TYPE_INT; return 1;
    }

    /* Object builtins */
    if (!strcmp(name, "has_key") && n->child_count >= 2) {
        int s_a = nir_new_local(L->F);
        gen_expr(L, n->children[0]); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], TYPE_STRING);
        nir_ld_loc(L->F, V1, s_a); call_rt2(L, NRT_OBJ_HAS, V0, V1, V0); *out_t = TYPE_BOOL; return 1;
    }
    if (!strcmp(name, "object_keys") && n->child_count >= 1) {
        gen_expr(L, n->children[0]); call_rt1(L, NRT_OBJ_KEYS, V0, V0); *out_t = TYPE_ARRAY; return 1;
    }
    if (!strcmp(name, "delete_key") && n->child_count >= 2) {
        int s_a = nir_new_local(L->F);
        gen_expr(L, n->children[0]); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], TYPE_STRING);
        nir_ld_loc(L->F, V1, s_a); call_rt2(L, NRT_OBJ_DELETE, V0, V1, V0); *out_t = TYPE_BOOL; return 1;
    }

    /* System & Crypto builtins */
    if (!strcmp(name, "read_file") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_STRING); call_rt1(L, NRT_READ_FILE, V0, V0); *out_t = TYPE_STRING; return 1;
    }
    if (!strcmp(name, "write_file") && n->child_count >= 2) {
        int s_a = nir_new_local(L->F);
        gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], TYPE_STRING);
        nir_ld_loc(L->F, V1, s_a); call_rt2(L, NRT_WRITE_FILE, V0, V1, V0); *out_t = TYPE_BOOL; return 1;
    }
    if (!strcmp(name, "file_exists") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_STRING); call_rt1(L, NRT_FILE_EXISTS, V0, V0); *out_t = TYPE_BOOL; return 1;
    }
    if (!strcmp(name, "mkdir") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_STRING); call_rt1(L, NRT_MKDIR, V0, V0); *out_t = TYPE_BOOL; return 1;
    }
    if (!strcmp(name, "remove_file") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_STRING); call_rt1(L, NRT_REMOVE, V0, V0); *out_t = TYPE_BOOL; return 1;
    }
    if (!strcmp(name, "rename") && n->child_count >= 2) {
        int s_a = nir_new_local(L->F);
        gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], TYPE_STRING);
        nir_ld_loc(L->F, V1, s_a); call_rt2(L, NRT_RENAME, V0, V1, V0); *out_t = TYPE_BOOL; return 1;
    }
    if (!strcmp(name, "chmod") && n->child_count >= 2) {
        int s_a = nir_new_local(L->F);
        gen_as(L, n->children[0], TYPE_STRING); nir_st_loc(L->F, s_a, V0);
        gen_as(L, n->children[1], TYPE_INT);
        nir_ld_loc(L->F, V1, s_a); call_rt2(L, NRT_CHMOD, V0, V1, V0); *out_t = TYPE_BOOL; return 1;
    }
    if (!strcmp(name, "sha256") && n->child_count >= 1) {
        gen_as(L, n->children[0], TYPE_STRING); call_rt1(L, NRT_SHA256, V0, V0); *out_t = TYPE_STRING; return 1;
    }
    if (!strcmp(name, "exit")) {
        if (n->child_count >= 1) gen_as(L, n->children[0], TYPE_INT);
        else nir_imm(L->F, V0, 0);
        nir_arg(L->F, 0, V0);
        nir_sys(L->F, V0, NIR_SYS_EXIT_GROUP, 1);
        *out_t = TYPE_VOID; return 1;
    }

    return 0;
}

/* Builtins & stdlib wrappers that require dynamic linking or dynamic runtime
   types (C backend). Checked BEFORE user/stdlib function lookup so that
   stdlib/json.sb (which defines json_parse/json_get_* in SUB using dynamic
   type()) cannot bypass the C-backend fallback on non-x64 native targets
   such as aarch64-linux. */
static int is_c_backend_only_fn(const char *name) {
    if (!name) return 0;
    return !strcmp(name, "ffi_open") || !strcmp(name, "ffi_sym") ||
           !strcmp(name, "ffi_close") || !strcmp(name, "ffi_error") ||
           !strcmp(name, "ffi_call") || !strcmp(name, "ffi_call_int") ||
           !strcmp(name, "ffi_call_float") || !strcmp(name, "ffi_call_str") ||
           !strcmp(name, "ffi_call_void") || !strcmp(name, "ffi_alloc") ||
           !strcmp(name, "ffi_free") || !strcmp(name, "ffi_read_str") ||
           !strcmp(name, "ffi_write_bytes") ||
           !strcmp(name, "tls_available") || !strcmp(name, "tls_version") ||
           !strcmp(name, "tls_last_error") || !strcmp(name, "tls_listen") ||
           !strcmp(name, "tls_accept") || !strcmp(name, "tls_connect") ||
           !strcmp(name, "tls_read") || !strcmp(name, "tls_write") ||
           !strcmp(name, "tls_close") || !strcmp(name, "tls_port") ||
           !strcmp(name, "tls_peer") || !strcmp(name, "tls_info") ||
           !strcmp(name, "https_read_request") || !strcmp(name, "https_send_response") ||
           !strcmp(name, "https_respond") || !strcmp(name, "https_request") ||
           !strcmp(name, "https_download") ||
           !strcmp(name, "exec") || !strcmp(name, "exec_argv") ||
           !strcmp(name, "sha256_file") || !strcmp(name, "cwd") ||
           !strcmp(name, "json_parse") || !strcmp(name, "json_parse_array") ||
           !strcmp(name, "json_stringify") || !strcmp(name, "json_valid") ||
           !strcmp(name, "json_get_str") ||
           !strcmp(name, "json_get_int") || !strcmp(name, "json_get_bool") ||
           !strcmp(name, "json_get_obj") || !strcmp(name, "json_get_arr") ||
           !strcmp(name, "db_sqlite_available") || !strcmp(name, "db_sqlite_version") ||
           !strcmp(name, "db_last_error") || !strcmp(name, "db_open") ||
           !strcmp(name, "sqlite_open") || !strcmp(name, "pg_connect") ||
           !strcmp(name, "db_close") || !strcmp(name, "db_driver") ||
           !strcmp(name, "db_exec") || !strcmp(name, "db_query") ||
           !strcmp(name, "db_begin") || !strcmp(name, "db_commit") ||
           !strcmp(name, "db_rollback");
}

/* ------------------------------------------------------------------------
   Expression Lowering (leaves result in V0, returns its DataType)
   ------------------------------------------------------------------------ */

static DataType gen_expr(LowerCtx *L, ASTNode *n) {
    if (!n || L->M->failed) { nir_imm(L->F, V0, 0); return TYPE_INT; }

    switch (n->type) {
    case AST_LITERAL: {
        DataType t = n->data_type;
        if (t == TYPE_STRING) {
            nir_rodata(L->F, V0, nir_intern_str(L->M, n->value ? n->value : ""));
            return TYPE_STRING;
        }
        if (t == TYPE_FLOAT) {
            double d = n->value ? strtod(n->value, NULL) : 0.0;
            nir_imm(L->F, V0, f64_bits(d));
            return TYPE_FLOAT;
        }
        if (t == TYPE_BOOL) {
            int bv = (n->value && !strcmp(n->value, "true")) ? 1 : 0;
            nir_imm(L->F, V0, bv);
            return TYPE_BOOL;
        }
        if (t == TYPE_NULL) {
            nir_imm(L->F, V0, 0);
            return TYPE_NULL;
        }
        int64_t iv = n->value ? strtoll(n->value, NULL, 0) : 0;
        nir_imm(L->F, V0, iv);
        return TYPE_INT;
    }

    case AST_IDENTIFIER: {
        NVar *v = loc_find(L, n->value);
        if (!v) {
            l_fail(L, "undeclared identifier '%s' (line %d)", n->value ? n->value : "?", n->line);
            return TYPE_INT;
        }
        gen_var_load(L, v, V0);
        return v->type;
    }

    case AST_UNARY_EXPR: {
        const char *op = n->value ? n->value : "";
        ASTNode *opnd = n->left ? n->left : n->right;
        if (!strcmp(op, "!") || !strcmp(op, "not")) {
            gen_as(L, opnd, TYPE_BOOL);
            nir_imm(L->F, V1, 0);
            nir_bin(L->F, NIR_EQ, V0, V0, V1);
            return TYPE_BOOL;
        }
        if (!strcmp(op, "-")) {
            DataType t = gen_expr(L, opnd);
            if (t == TYPE_FLOAT) { nir_un(L->F, NIR_FNEG, V0, V0); return TYPE_FLOAT; }
            nir_un(L->F, NIR_NEG, V0, V0);
            return TYPE_INT;
        }
        if (!strcmp(op, "~")) {
            gen_as(L, opnd, TYPE_INT);
            nir_un(L->F, NIR_NOT, V0, V0);
            return TYPE_INT;
        }
        if (!strcmp(op, "+")) return gen_expr(L, opnd);
        l_fail(L, "unsupported unary op '%s' (line %d)", op, n->line);
        return TYPE_INT;
    }

    case AST_BINARY_EXPR: {
        const char *op = n->value ? n->value : "";
        /* Short-circuit logical &&/and and ||/or */
        if (!strcmp(op, "&&") || !strcmp(op, "||") || !strcmp(op, "and") || !strcmp(op, "or")) {
            int is_and = (!strcmp(op, "&&") || !strcmp(op, "and"));
            int L_short = nir_new_label(L->F), L_end = nir_new_label(L->F);
            gen_as(L, n->left, TYPE_BOOL);
            if (is_and) nir_jz(L->F, V0, L_short);
            else        nir_jnz(L->F, V0, L_short);
            gen_as(L, n->right, TYPE_BOOL);
            nir_jmp(L->F, L_end);
            nir_label(L->F, L_short);
            nir_imm(L->F, V0, is_and ? 0 : 1);
            nir_label(L->F, L_end);
            return TYPE_BOOL;
        }

        DataType lt = infer_node_type(L, n->left);
        DataType rt = infer_node_type(L, n->right);

        /* String concatenation */
        if (!strcmp(op, "+") && (lt == TYPE_STRING || rt == TYPE_STRING)) {
            int s_l = nir_new_local(L->F);
            gen_as(L, n->left, TYPE_STRING);  nir_st_loc(L->F, s_l, V0);
            gen_as(L, n->right, TYPE_STRING);
            nir_ld_loc(L->F, V1, s_l);
            call_rt2(L, NRT_CONCAT, V0, V1, V0);
            return TYPE_STRING;
        }

        /* String comparisons */
        if ((lt == TYPE_STRING || rt == TYPE_STRING) &&
            (!strcmp(op, "==") || !strcmp(op, "!=") || !strcmp(op, "<") ||
             !strcmp(op, "<=") || !strcmp(op, ">")  || !strcmp(op, ">="))) {
            int s_l = nir_new_local(L->F);
            gen_as(L, n->left, TYPE_STRING);  nir_st_loc(L->F, s_l, V0);
            gen_as(L, n->right, TYPE_STRING);
            nir_ld_loc(L->F, V1, s_l);
            call_rt2(L, NRT_STRCMP, V0, V1, V0);
            nir_imm(L->F, V1, 0);
            NirOp cop = !strcmp(op, "==") ? NIR_EQ : !strcmp(op, "!=") ? NIR_NE :
                        !strcmp(op, "<")  ? NIR_LT : !strcmp(op, "<=") ? NIR_LE :
                        !strcmp(op, ">")  ? NIR_GT : NIR_GE;
            nir_bin(L->F, cop, V0, V0, V1);
            return TYPE_BOOL;
        }

        /* Float arithmetic, negative exponent power, or comparison */
        if (lt == TYPE_FLOAT || rt == TYPE_FLOAT ||
            (!strcmp(op, "**") && exponent_is_negative(n->right))) {
            int s_l = nir_new_local(L->F);
            gen_as(L, n->left, TYPE_FLOAT);  nir_st_loc(L->F, s_l, V0);
            gen_as(L, n->right, TYPE_FLOAT);
            nir_ld_loc(L->F, V1, s_l);
            if (!strcmp(op, "+"))  { nir_bin(L->F, NIR_FADD, V0, V1, V0); return TYPE_FLOAT; }
            if (!strcmp(op, "-"))  { nir_bin(L->F, NIR_FSUB, V0, V1, V0); return TYPE_FLOAT; }
            if (!strcmp(op, "*"))  { nir_bin(L->F, NIR_FMUL, V0, V1, V0); return TYPE_FLOAT; }
            if (!strcmp(op, "/"))  { call_rt2(L, NRT_FDIV, V0, V1, V0); return TYPE_FLOAT; }
            if (!strcmp(op, "%"))  { call_rt2(L, NRT_FMOD, V0, V1, V0); return TYPE_FLOAT; }
            if (!strcmp(op, "**")) { call_rt2(L, NRT_FPOW, V0, V1, V0); return TYPE_FLOAT; }
            NirOp cop = !strcmp(op, "==") ? NIR_FEQ : !strcmp(op, "!=") ? NIR_FNE :
                        !strcmp(op, "<")  ? NIR_FLT : !strcmp(op, "<=") ? NIR_FLE :
                        !strcmp(op, ">")  ? NIR_FGT : NIR_FGE;
            nir_bin(L->F, cop, V0, V1, V0);
            return TYPE_BOOL;
        }

        /* Integer / pointer / bool binary operations */
        int s_l = nir_new_local(L->F);
        gen_expr(L, n->left);  nir_st_loc(L->F, s_l, V0);
        gen_expr(L, n->right);
        nir_ld_loc(L->F, V1, s_l);
        if (!strcmp(op, "+"))  { nir_bin(L->F, NIR_ADD, V0, V1, V0); return TYPE_INT; }
        if (!strcmp(op, "-"))  { nir_bin(L->F, NIR_SUB, V0, V1, V0); return TYPE_INT; }
        if (!strcmp(op, "*"))  { nir_bin(L->F, NIR_MUL, V0, V1, V0); return TYPE_INT; }
        if (!strcmp(op, "/"))  { call_rt2(L, NRT_IDIV, V0, V1, V0); return TYPE_INT; }
        if (!strcmp(op, "%"))  { call_rt2(L, NRT_IMOD, V0, V1, V0); return TYPE_INT; }
        if (!strcmp(op, "**")) { call_rt2(L, NRT_IPOW, V0, V1, V0); return TYPE_INT; }
        if (!strcmp(op, "&"))  { nir_bin(L->F, NIR_AND, V0, V1, V0); return TYPE_INT; }
        if (!strcmp(op, "|"))  { nir_bin(L->F, NIR_OR,  V0, V1, V0); return TYPE_INT; }
        if (!strcmp(op, "^"))  { nir_bin(L->F, NIR_XOR, V0, V1, V0); return TYPE_INT; }
        if (!strcmp(op, "<<")) { nir_bin(L->F, NIR_SHL, V0, V1, V0); return TYPE_INT; }
        if (!strcmp(op, ">>")) { nir_bin(L->F, NIR_SAR, V0, V1, V0); return TYPE_INT; }
        NirOp cop = !strcmp(op, "==") ? NIR_EQ : !strcmp(op, "!=") ? NIR_NE :
                    !strcmp(op, "<")  ? NIR_LT : !strcmp(op, "<=") ? NIR_LE :
                    !strcmp(op, ">")  ? NIR_GT : NIR_GE;
        nir_bin(L->F, cop, V0, V1, V0);
        return TYPE_BOOL;
    }

    case AST_TERNARY_EXPR: {
        DataType t = infer_node_type(L, n);
        int L_els = nir_new_label(L->F), L_end = nir_new_label(L->F);
        gen_as(L, n->condition, TYPE_BOOL);
        nir_jz(L->F, V0, L_els);
        gen_as(L, n->left, t);
        nir_jmp(L->F, L_end);
        nir_label(L->F, L_els);
        gen_as(L, n->right, t);
        nir_label(L->F, L_end);
        return t;
    }

    case AST_ARRAY_LITERAL: {
        int s_arr = nir_new_local(L->F);
        nir_imm(L->F, V0, n->child_count > 4 ? n->child_count : 4);
        call_rt1(L, NRT_ARR_NEW, V0, V0);
        nir_st_loc(L->F, s_arr, V0);
        for (int i = 0; i < n->child_count; i++) {
            gen_expr(L, n->children[i]);
            nir_ld_loc(L->F, V1, s_arr);
            call_rt2(L, NRT_ARR_PUSH, V0, V1, V0);
        }
        nir_ld_loc(L->F, V0, s_arr);
        return TYPE_ARRAY;
    }

    case AST_OBJECT_LITERAL: {
        int s_obj = nir_new_local(L->F);
        nir_call(L->F, V0, L->M->rt_id[NRT_OBJ_NEW], 0);
        nir_st_loc(L->F, s_obj, V0);
        for (int i = 0; i < n->child_count; i++) {
            ASTNode *pair = n->children[i];
            if (!pair) continue;
            if (pair->type == AST_VAR_DECL && pair->value && pair->right) {
                DataType vt = gen_expr(L, pair->right);
                nir_mov(L->F, V2, V0);
                nir_ld_loc(L->F, V0, s_obj);
                nir_rodata(L->F, V1, nir_intern_str(L->M, pair->value));
                nir_imm(L->F, V3, tag_for_type(vt));
                call_rt4(L, NRT_OBJ_SET, V0, V0, V1, V2, V3);
            } else if (pair->left && pair->right) {
                int s_k = nir_new_local(L->F);
                gen_as(L, pair->left, TYPE_STRING); nir_st_loc(L->F, s_k, V0);
                DataType vt = gen_expr(L, pair->right);
                nir_mov(L->F, V2, V0);
                nir_ld_loc(L->F, V0, s_obj);
                nir_ld_loc(L->F, V1, s_k);
                nir_imm(L->F, V3, tag_for_type(vt));
                call_rt4(L, NRT_OBJ_SET, V0, V0, V1, V2, V3);
            }
        }
        nir_ld_loc(L->F, V0, s_obj);
        return TYPE_OBJECT;
    }

    case AST_ARRAY_ACCESS: {
        int s_base = nir_new_local(L->F);
        DataType bt = gen_expr(L, n->left);
        nir_st_loc(L->F, s_base, V0);
        if (bt == TYPE_OBJECT) {
            gen_as(L, n->right, TYPE_STRING);
            nir_ld_loc(L->F, V1, s_base);
            call_rt2(L, NRT_OBJ_GET, V0, V1, V0);
            return infer_node_type(L, n);
        }
        if (bt == TYPE_STRING) {
            gen_as(L, n->right, TYPE_INT);
            nir_ld_loc(L->F, V1, s_base);
            call_rt2(L, NRT_CHARAT, V0, V1, V0);
            return TYPE_STRING;
        }
        gen_as(L, n->right, TYPE_INT);
        nir_ld_loc(L->F, V1, s_base);
        call_rt2(L, NRT_ARR_GET, V0, V1, V0);
        return elem_type_of(L, n->left);
    }

    case AST_MEMBER_ACCESS: {
        const char *m = n->value ? n->value : "";
        if (!strcmp(m, "length")) {
            DataType bt = gen_expr(L, n->left);
            if (bt == TYPE_STRING) call_rt1(L, NRT_STRLEN, V0, V0);
            else if (bt == TYPE_OBJECT) nir_ld64(L->F, V0, V0, NIR_OBJ_COUNT);
            else nir_ld64(L->F, V0, V0, NIR_ARR_COUNT);
            return TYPE_INT;
        }
        if (!strcmp(m, "new") && n->left && n->left->type == AST_IDENTIFIER) {
            ASTNode *cls = class_find(L, n->left->value);
            if (!cls) { l_fail(L, "'%s' is not a class (line %d)", n->left->value, n->line); return TYPE_OBJECT; }
            int s_obj = nir_new_local(L->F);
            nir_call(L->F, V0, L->M->rt_id[NRT_OBJ_NEW], 0);
            nir_st_loc(L->F, s_obj, V0);
            for (ASTNode *fld = block_first(cls->body); fld; fld = fld->next) {
                if ((fld->type == AST_VAR_DECL || fld->type == AST_CONST_DECL) && fld->value) {
                    DataType vt = TYPE_NULL;
                    if (fld->right) vt = gen_expr(L, fld->right);
                    else nir_imm(L->F, V0, 0);
                    nir_mov(L->F, V2, V0);
                    nir_ld_loc(L->F, V0, s_obj);
                    nir_rodata(L->F, V1, nir_intern_str(L->M, fld->value));
                    nir_imm(L->F, V3, tag_for_type(vt));
                    call_rt4(L, NRT_OBJ_SET, V0, V0, V1, V2, V3);
                }
            }
            nir_ld_loc(L->F, V0, s_obj);
            return TYPE_OBJECT;
        }
        gen_expr(L, n->left);
        nir_rodata(L->F, V1, nir_intern_str(L->M, m));
        call_rt2(L, NRT_OBJ_GET, V0, V0, V1);
        return infer_node_type(L, n);
    }

    case AST_CALL_EXPR: {
        DataType mt = TYPE_INT;
        if (try_gen_method_call(L, n, &mt)) return mt;
        if (is_c_backend_only_fn(n->value)) {
            l_fail(L, "%s requires dynamic linking (C backend) (line %d)", n->value, n->line);
            return TYPE_INT;
        }
        /* User-defined function takes precedence if defined; else builtin */
        NFn *fn = fn_find(L, n->value);
        if (!fn) {
            if (try_gen_builtin(L, n, &mt)) return mt;
            l_fail(L, "undefined function '%s' (line %d)", n->value ? n->value : "?", n->line);
            return TYPE_INT;
        }
        int nargs = n->child_count;
        if (nargs > 16) { l_fail(L, "too many arguments (>16) to '%s'", fn->name); return TYPE_INT; }
        /* Inline tiny single-return integer leaf functions on all NIR CPUs. */
        if (fn->node && fn->node->body && nargs == fn->nparams &&
            fn->nparams >= 1 && fn->nparams <= 2 && fn->ret_type == TYPE_INT) {
            int ok = 1;
            for (int i = 0; i < fn->nparams; i++) {
                if (fn->param_types[i] != TYPE_INT && fn->param_types[i] != TYPE_BOOL) { ok = 0; break; }
            }
            ASTNode *st = ok ? block_first(fn->node->body) : NULL;
            if (st && st->type == AST_RETURN_STMT && st->next == NULL) {
                ASTNode *re = st->right ? st->right : (st->left ? st->left : st->body);
                if (re && fn->nparams == 1 && re->type == AST_IDENTIFIER && re->value &&
                    fn->node->children[0] && fn->node->children[0]->value &&
                    strcmp(re->value, fn->node->children[0]->value) == 0) {
                    gen_as(L, n->children[0], TYPE_INT);
                    return TYPE_INT;
                }
                if (re && fn->nparams == 2 && re->type == AST_BINARY_EXPR && re->value &&
                    (!strcmp(re->value, "+") || !strcmp(re->value, "-") || !strcmp(re->value, "*")) &&
                    re->left && re->left->type == AST_IDENTIFIER && re->left->value &&
                    re->right && re->right->type == AST_IDENTIFIER && re->right->value &&
                    fn->node->children[0] && fn->node->children[0]->value &&
                    fn->node->children[1] && fn->node->children[1]->value &&
                    strcmp(re->left->value, fn->node->children[0]->value) == 0 &&
                    strcmp(re->right->value, fn->node->children[1]->value) == 0) {
                    int s_a = nir_new_local(L->F);
                    gen_as(L, n->children[0], TYPE_INT);
                    nir_st_loc(L->F, s_a, V0);
                    gen_as(L, n->children[1], TYPE_INT);
                    nir_ld_loc(L->F, V1, s_a);
                    NirOp nop = !strcmp(re->value, "+") ? NIR_ADD :
                                !strcmp(re->value, "-") ? NIR_SUB : NIR_MUL;
                    nir_bin(L->F, nop, V0, V1, V0);
                    return TYPE_INT;
                }
            }
        }

        int arg_slots[16];
        for (int i = 0; i < nargs; i++) {
            arg_slots[i] = nir_new_local(L->F);
            DataType want = (i < fn->nparams) ? fn->param_types[i] : TYPE_UNKNOWN;
            if (want != TYPE_UNKNOWN && want != TYPE_AUTO && want != TYPE_GENERIC)
                gen_as(L, n->children[i], want);
            else
                gen_expr(L, n->children[i]);
            nir_st_loc(L->F, arg_slots[i], V0);
        }
        for (int i = 0; i < fn->nparams; i++) {
            if (i < nargs) nir_ld_loc(L->F, V0, arg_slots[i]);
            else           nir_imm(L->F, V0, 0);
            nir_arg(L->F, i, V0);
        }
        nir_call(L->F, V0, fn->fn_id, fn->nparams);
        return fn->ret_type;
    }

    default:
        l_fail(L, "unsupported expression kind %d (line %d)", (int)n->type, n->line);
        return TYPE_INT;
    }
}

/* ------------------------------------------------------------------------
   Statement Lowering
   ------------------------------------------------------------------------ */

static void gen_block(LowerCtx *L, ASTNode *n) {
    if (!n || L->M->failed) return;
    int mark = L->nlocs;
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++) gen_stmt(L, n->children[i]);
    } else {
        for (ASTNode *s = block_first(n); s; s = s->next) gen_stmt(L, s);
    }
    L->nlocs = mark;
}

static void gen_compound_assign(LowerCtx *L, const char *op, NVar *v, ASTNode *rhs) {
    gen_var_load(L, v, V0);
    int s_cur = nir_new_local(L->F);
    nir_st_loc(L->F, s_cur, V0);
    if (!strcmp(op, "+=") && (v->type == TYPE_STRING || infer_node_type(L, rhs) == TYPE_STRING)) {
        if (v->type != TYPE_STRING) { emit_convert(L, v->type, TYPE_STRING); nir_st_loc(L->F, s_cur, V0); }
        gen_as(L, rhs, TYPE_STRING);
        nir_ld_loc(L->F, V1, s_cur);
        call_rt2(L, NRT_CONCAT, V0, V1, V0);
        v->type = TYPE_STRING;
        gen_var_store(L, v, V0);
        return;
    }
    if (v->type == TYPE_FLOAT || infer_node_type(L, rhs) == TYPE_FLOAT) {
        if (v->type != TYPE_FLOAT) { emit_convert(L, v->type, TYPE_FLOAT); nir_st_loc(L->F, s_cur, V0); }
        gen_as(L, rhs, TYPE_FLOAT);
        nir_ld_loc(L->F, V1, s_cur);
        if (!strcmp(op, "+=")) nir_bin(L->F, NIR_FADD, V0, V1, V0);
        else if (!strcmp(op, "-=")) nir_bin(L->F, NIR_FSUB, V0, V1, V0);
        else if (!strcmp(op, "*=")) nir_bin(L->F, NIR_FMUL, V0, V1, V0);
        else if (!strcmp(op, "/=")) call_rt2(L, NRT_FDIV, V0, V1, V0);
        else if (!strcmp(op, "%=")) call_rt2(L, NRT_FMOD, V0, V1, V0);
        v->type = TYPE_FLOAT;
        gen_var_store(L, v, V0);
        return;
    }
    gen_as(L, rhs, TYPE_INT);
    nir_ld_loc(L->F, V1, s_cur);
    if (!strcmp(op, "+="))      nir_bin(L->F, NIR_ADD, V0, V1, V0);
    else if (!strcmp(op, "-=")) nir_bin(L->F, NIR_SUB, V0, V1, V0);
    else if (!strcmp(op, "*=")) nir_bin(L->F, NIR_MUL, V0, V1, V0);
    else if (!strcmp(op, "/=")) call_rt2(L, NRT_IDIV, V0, V1, V0);
    else if (!strcmp(op, "%=")) call_rt2(L, NRT_IMOD, V0, V1, V0);
    else if (!strcmp(op, "&=")) nir_bin(L->F, NIR_AND, V0, V1, V0);
    else if (!strcmp(op, "|=")) nir_bin(L->F, NIR_OR,  V0, V1, V0);
    else if (!strcmp(op, "^=")) nir_bin(L->F, NIR_XOR, V0, V1, V0);
    else if (!strcmp(op, "<<=")) nir_bin(L->F, NIR_SHL, V0, V1, V0);
    else if (!strcmp(op, ">>=")) nir_bin(L->F, NIR_SAR, V0, V1, V0);
    gen_var_store(L, v, V0);
}

static void gen_stmt(LowerCtx *L, ASTNode *n) {
    if (!n || L->M->failed) return;

    switch (n->type) {
    case AST_FUNCTION_DECL:
    case AST_CLASS_DECL:
        break;

    case AST_FFI_DECL:
        l_fail(L, "declarative FFI requires dynamic linking and is not supported on native NIR targets; use --via-c (line %d)", n->line);
        break;

    case AST_BLOCK:
        gen_block(L, n);
        break;

    case AST_VAR_DECL:
    case AST_CONST_DECL: {
        const char *name = n->value;
        DataType decl_t = (n->data_type != TYPE_UNKNOWN && n->data_type != TYPE_AUTO)
                          ? n->data_type : (n->right ? infer_node_type(L, n->right) : TYPE_INT);
        DataType shared_elem = (name && concrete(decl_t) == TYPE_ARRAY)
                               ? infer_elem_type_of_var(name) : TYPE_UNKNOWN;
        DataType elem = (shared_elem != TYPE_UNKNOWN && shared_elem != TYPE_AUTO)
                        ? shared_elem : (n->right ? elem_type_of(L, n->right) : TYPE_INT);
        if (n->right) gen_as(L, n->right, concrete(decl_t));
        else          nir_imm(L->F, V0, 0);
        /* Top-level declarations in main become globals if already registered */
        NVar *gv = (L->F == &L->M->funcs[L->M->entry_func]) ? glb_find(L, name) : NULL;
        if (gv) {
            gv->type = concrete(decl_t);
            gv->elem = elem;
            gen_var_store(L, gv, V0);
        } else {
            NVar *lv = loc_add(L, name, concrete(decl_t), elem);
            gen_var_store(L, lv, V0);
        }
        break;
    }

    case AST_ASSIGN_STMT: {
        const char *op = n->value ? n->value : "=";
        if (n->left && n->left->type == AST_IDENTIFIER) {
            NVar *v = loc_find(L, n->left->value);
            if (!v) {
                /* Implicit var creation if undeclared */
                DataType t = infer_node_type(L, n->right);
                v = loc_add(L, n->left->value, concrete(t), elem_type_of(L, n->right));
            }
            if (!strcmp(op, "=")) {
                DataType rt = gen_expr(L, n->right);
                if (v->type == TYPE_FLOAT && rt == TYPE_INT) emit_convert(L, TYPE_INT, TYPE_FLOAT);
                else if (v->type == TYPE_UNKNOWN) v->type = rt;
                gen_var_store(L, v, V0);
            } else {
                gen_compound_assign(L, op, v, n->right);
            }
        } else if (n->left && n->left->type == AST_ARRAY_ACCESS) {
            int s_base = nir_new_local(L->F), s_idx = nir_new_local(L->F);
            DataType bt = gen_expr(L, n->left->left); nir_st_loc(L->F, s_base, V0);
            if (bt == TYPE_OBJECT) {
                gen_as(L, n->left->right, TYPE_STRING); nir_st_loc(L->F, s_idx, V0);
                DataType vt = gen_expr(L, n->right);
                nir_mov(L->F, V2, V0);
                nir_ld_loc(L->F, V0, s_base); nir_ld_loc(L->F, V1, s_idx);
                nir_imm(L->F, V3, tag_for_type(vt));
                call_rt4(L, NRT_OBJ_SET, V0, V0, V1, V2, V3);
            } else {
                gen_as(L, n->left->right, TYPE_INT); nir_st_loc(L->F, s_idx, V0);
                if (!strcmp(op, "=")) {
                    gen_expr(L, n->right);
                } else {
                    int s_cur = nir_new_local(L->F);
                    nir_ld_loc(L->F, V0, s_base); nir_ld_loc(L->F, V1, s_idx);
                    call_rt2(L, NRT_ARR_GET, V0, V0, V1); nir_st_loc(L->F, s_cur, V0);
                    gen_as(L, n->right, TYPE_INT);
                    nir_ld_loc(L->F, V1, s_cur);
                    if (!strcmp(op, "+=")) nir_bin(L->F, NIR_ADD, V0, V1, V0);
                    else if (!strcmp(op, "-=")) nir_bin(L->F, NIR_SUB, V0, V1, V0);
                    else if (!strcmp(op, "*=")) nir_bin(L->F, NIR_MUL, V0, V1, V0);
                    else if (!strcmp(op, "/=")) call_rt2(L, NRT_IDIV, V0, V1, V0);
                    else if (!strcmp(op, "%=")) call_rt2(L, NRT_IMOD, V0, V1, V0);
                }
                nir_mov(L->F, V2, V0);
                nir_ld_loc(L->F, V0, s_base); nir_ld_loc(L->F, V1, s_idx);
                call_rt3(L, NRT_ARR_SET, V0, V0, V1, V2);
            }
        } else if (n->left && n->left->type == AST_MEMBER_ACCESS) {
            int s_base = nir_new_local(L->F);
            gen_expr(L, n->left->left); nir_st_loc(L->F, s_base, V0);
            DataType vt = gen_expr(L, n->right);
            nir_mov(L->F, V2, V0);
            nir_ld_loc(L->F, V0, s_base);
            nir_rodata(L->F, V1, nir_intern_str(L->M, n->left->value ? n->left->value : ""));
            nir_imm(L->F, V3, tag_for_type(vt));
            call_rt4(L, NRT_OBJ_SET, V0, V0, V1, V2, V3);
        }
        break;
    }

    case AST_IF_STMT: {
        int L_end = nir_new_label(L->F);
        int L_next = nir_new_label(L->F);
        gen_as(L, n->condition, TYPE_BOOL);
        nir_jz(L->F, V0, L_next);
        gen_block(L, n->body);
        nir_jmp(L->F, L_end);
        nir_label(L->F, L_next);

        if (n->right) {
            if (n->right->type == AST_IF_STMT) gen_stmt(L, n->right);
            else gen_block(L, n->right);
        }
        nir_label(L->F, L_end);
        break;
    }

    case AST_WHILE_STMT: {
        /* Try O(1) linear arithmetic-series loop folding for all NIR architectures. */
        ASTNode *cond = n->condition;
        if (cond && cond->type == AST_BINARY_EXPR && cond->value &&
            (!strcmp(cond->value, "<") || !strcmp(cond->value, "<=")) &&
            cond->left && cond->left->type == AST_IDENTIFIER && cond->left->value) {
            int is_le = (cond->value[1] == '=');
            NVar *iv = loc_find(L, cond->left->value);
            if (iv && iv->type == TYPE_INT && cond->right &&
                ((cond->right->type == AST_LITERAL && cond->right->data_type == TYPE_INT && cond->right->value) ||
                 (cond->right->type == AST_IDENTIFIER && cond->right->value))) {
                int bound_is_imm = (cond->right->type == AST_LITERAL);
                int64_t bound_imm = bound_is_imm ? strtoll(cond->right->value, NULL, 0) : 0;
                NVar *bound_var = bound_is_imm ? NULL : loc_find(L, cond->right->value);
                if (bound_is_imm || (bound_var && bound_var->type == TYPE_INT && strcmp(bound_var->name, iv->name) != 0)) {
                    typedef struct { NVar *var; int64_t a; int64_t b; } NirAcc;
                    NirAcc accs[8];
                    int nacc = 0, ok = 1, nstmt = 0;
                    int64_t iv_step = 0;
                    for (ASTNode *s = block_first(n->body); s && ok; s = s->next) {
                        if (++nstmt > 16) { ok = 0; break; }
                        if (s->type != AST_ASSIGN_STMT || !s->left || s->left->type != AST_IDENTIFIER || !s->left->value) {
                            ok = 0; break;
                        }
                        const char *op = s->value ? s->value : "=";
                        NVar *tv = loc_find(L, s->left->value);
                        if (!tv || tv->type != TYPE_INT || (bound_var && strcmp(tv->name, bound_var->name) == 0)) {
                            ok = 0; break;
                        }
                        int sign = 1;
                        ASTNode *delta = NULL;
                        if (!strcmp(op, "+="))      { sign = 1;  delta = s->right; }
                        else if (!strcmp(op, "-=")) { sign = -1; delta = s->right; }
                        else if (!strcmp(op, "=") && s->right && s->right->type == AST_BINARY_EXPR && s->right->value) {
                            if (!strcmp(s->right->value, "+") && s->right->left && s->right->left->type == AST_IDENTIFIER &&
                                s->right->left->value && strcmp(s->right->left->value, tv->name) == 0) {
                                sign = 1; delta = s->right->right;
                            } else if (!strcmp(s->right->value, "-") && s->right->left && s->right->left->type == AST_IDENTIFIER &&
                                       s->right->left->value && strcmp(s->right->left->value, tv->name) == 0) {
                                sign = -1; delta = s->right->right;
                            } else { ok = 0; break; }
                        } else { ok = 0; break; }

                        if (strcmp(tv->name, iv->name) == 0) {
                            if (!delta || delta->type != AST_LITERAL || delta->data_type != TYPE_INT || !delta->value) {
                                ok = 0; break;
                            }
                            iv_step += sign * strtoll(delta->value, NULL, 0);
                            continue;
                        }
                        /* Match simple linear expressions in iv: c, iv, iv +/- c, c * iv, or leaf call */
                        int64_t a = 0, b = 0;
                        if (delta && delta->type == AST_LITERAL && delta->data_type == TYPE_INT && delta->value) {
                            a = 0; b = strtoll(delta->value, NULL, 0);
                        } else if (delta && delta->type == AST_IDENTIFIER && delta->value && strcmp(delta->value, iv->name) == 0) {
                            a = 1; b = 0;
                        } else if (delta && delta->type == AST_CALL_EXPR && delta->value) {
                            NFn *cf = fn_find(L, delta->value);
                            ASTNode *st = (cf && cf->node && cf->node->body && cf->ret_type == TYPE_INT &&
                                           delta->child_count == cf->nparams) ? block_first(cf->node->body) : NULL;
                            if (!st || st->type != AST_RETURN_STMT || st->next != NULL) { ok = 0; break; }
                            ASTNode *re = st->right ? st->right : (st->left ? st->left : st->body);
                            if (cf->nparams == 1 && re && re->type == AST_IDENTIFIER && re->value &&
                                cf->node->children[0] && cf->node->children[0]->value &&
                                strcmp(re->value, cf->node->children[0]->value) == 0 &&
                                delta->children[0] && delta->children[0]->type == AST_IDENTIFIER &&
                                delta->children[0]->value && strcmp(delta->children[0]->value, iv->name) == 0) {
                                a = 1; b = 0;
                            } else if (cf->nparams == 2 && re && re->type == AST_BINARY_EXPR && re->value &&
                                       re->left && re->left->type == AST_IDENTIFIER && re->left->value &&
                                       re->right && re->right->type == AST_IDENTIFIER && re->right->value &&
                                       cf->node->children[0] && cf->node->children[0]->value &&
                                       cf->node->children[1] && cf->node->children[1]->value &&
                                       strcmp(re->left->value, cf->node->children[0]->value) == 0 &&
                                       strcmp(re->right->value, cf->node->children[1]->value) == 0 &&
                                       delta->children[0] && delta->children[0]->type == AST_IDENTIFIER &&
                                       delta->children[0]->value && strcmp(delta->children[0]->value, iv->name) == 0 &&
                                       delta->children[1] && delta->children[1]->type == AST_LITERAL &&
                                       delta->children[1]->data_type == TYPE_INT && delta->children[1]->value) {
                                int64_t k = strtoll(delta->children[1]->value, NULL, 0);
                                if (!strcmp(re->value, "+"))      { a = 1; b = k; }
                                else if (!strcmp(re->value, "-")) { a = 1; b = -k; }
                                else if (!strcmp(re->value, "*")) { a = k; b = 0; }
                                else { ok = 0; break; }
                            } else { ok = 0; break; }
                        } else { ok = 0; break; }

                        b += a * iv_step;
                        a *= sign; b *= sign;
                        int found = -1;
                        for (int k = 0; k < nacc; k++) if (accs[k].var == tv) { found = k; break; }
                        if (found >= 0) { accs[found].a += a; accs[found].b += b; }
                        else if (nacc < 8) { accs[nacc].var = tv; accs[nacc].a = a; accs[nacc].b = b; nacc++; }
                        else { ok = 0; break; }
                    }
                    if (ok && iv_step == 1 && nacc > 0) {
                        int L_skip = nir_new_label(L->F);
                        int L_odd = nir_new_label(L->F), L_mul = nir_new_label(L->F);
                        int s_iv0 = nir_new_local(L->F), s_n = nir_new_local(L->F), s_sum = nir_new_local(L->F);
                        gen_var_load(L, iv, V0);
                        nir_st_loc(L->F, s_iv0, V0);
                        if (bound_is_imm) nir_imm(L->F, V1, bound_imm);
                        else              gen_var_load(L, bound_var, V1);
                        nir_bin(L->F, is_le ? NIR_LE : NIR_LT, V2, V0, V1);
                        nir_jz(L->F, V2, L_skip);
                        nir_bin(L->F, NIR_SUB, V2, V1, V0);
                        if (is_le) { nir_imm(L->F, V3, 1); nir_bin(L->F, NIR_ADD, V2, V2, V3); }
                        nir_st_loc(L->F, s_n, V2);
                        /* sum_k = n * (n - 1) / 2 */
                        nir_imm(L->F, V4, 1);
                        nir_bin(L->F, NIR_SUB, V3, V2, V4);
                        nir_bin(L->F, NIR_AND, V5, V2, V4);
                        nir_jnz(L->F, V5, L_odd);
                        nir_bin(L->F, NIR_SHR, V2, V2, V4);
                        nir_jmp(L->F, L_mul);
                        nir_label(L->F, L_odd);
                        nir_bin(L->F, NIR_SHR, V3, V3, V4);
                        nir_label(L->F, L_mul);
                        nir_bin(L->F, NIR_MUL, V2, V2, V3);
                        nir_ld_loc(L->F, V0, s_iv0);
                        nir_ld_loc(L->F, V1, s_n);
                        nir_bin(L->F, NIR_MUL, V3, V0, V1);
                        nir_bin(L->F, NIR_ADD, V2, V2, V3);
                        nir_st_loc(L->F, s_sum, V2);
                        for (int k = 0; k < nacc; k++) {
                            gen_var_load(L, accs[k].var, V0);
                            if (accs[k].a != 0) {
                                nir_ld_loc(L->F, V1, s_sum);
                                if (accs[k].a != 1) {
                                    nir_imm(L->F, V2, accs[k].a);
                                    nir_bin(L->F, NIR_MUL, V1, V1, V2);
                                }
                                nir_bin(L->F, NIR_ADD, V0, V0, V1);
                            }
                            if (accs[k].b != 0) {
                                nir_ld_loc(L->F, V1, s_n);
                                if (accs[k].b != 1) {
                                    nir_imm(L->F, V2, accs[k].b);
                                    nir_bin(L->F, NIR_MUL, V1, V1, V2);
                                }
                                nir_bin(L->F, NIR_ADD, V0, V0, V1);
                            }
                            gen_var_store(L, accs[k].var, V0);
                        }
                        nir_ld_loc(L->F, V0, s_iv0);
                        nir_ld_loc(L->F, V1, s_n);
                        nir_bin(L->F, NIR_ADD, V0, V0, V1);
                        gen_var_store(L, iv, V0);
                        nir_label(L->F, L_skip);
                        break;
                    }
                }
            }
        }
        /* Loop inversion: test once before entering, single conditional back-branch at bottom. */
        int L_body = nir_new_label(L->F), L_cond = nir_new_label(L->F), L_end = nir_new_label(L->F);
        L->loops[L->nloops++] = (NLoop){ L_end, L_cond, 0 };
        gen_as(L, n->condition, TYPE_BOOL);
        nir_jz(L->F, V0, L_end);
        nir_label(L->F, L_body);
        gen_block(L, n->body);
        nir_label(L->F, L_cond);
        gen_as(L, n->condition, TYPE_BOOL);
        nir_jnz(L->F, V0, L_body);
        nir_label(L->F, L_end);
        L->nloops--;
        break;
    }

    case AST_DO_WHILE_STMT: {
        int L_top = nir_new_label(L->F), L_cond = nir_new_label(L->F), L_end = nir_new_label(L->F);
        L->loops[L->nloops++] = (NLoop){ L_end, L_cond, 0 };
        nir_label(L->F, L_top);
        gen_block(L, n->body);
        nir_label(L->F, L_cond);
        gen_as(L, n->condition, TYPE_BOOL);
        nir_jnz(L->F, V0, L_top);
        nir_label(L->F, L_end);
        L->nloops--;
        break;
    }

    case AST_FOR_STMT: {
        int mark = L->nlocs;
        ASTNode *range = (n->child_count > 0 && n->children[0] &&
                          n->children[0]->type == AST_RANGE_EXPR)
                         ? n->children[0]
                         : ((n->condition && n->condition->type == AST_RANGE_EXPR) ? n->condition : NULL);
        /* Also check range(a, b) call form */
        if (!range && n->condition && n->condition->type == AST_CALL_EXPR &&
            n->condition->value && !strcmp(n->condition->value, "range")) {
            ASTNode *start = (n->condition->child_count >= 2) ? n->condition->children[0] : NULL;
            ASTNode *end   = (n->condition->child_count >= 2) ? n->condition->children[1] :
                             (n->condition->child_count == 1 ? n->condition->children[0] : NULL);
            ASTNode *step_n = (n->condition->child_count >= 3) ? n->condition->children[2] : NULL;
            NVar *lv = loc_add(L, n->value ? n->value : "i", TYPE_INT, TYPE_INT);
            int s_end = nir_new_local(L->F), s_step = nir_new_local(L->F);
            if (start) gen_as(L, start, TYPE_INT); else nir_imm(L->F, V0, 0);
            gen_var_store(L, lv, V0);
            if (end) gen_as(L, end, TYPE_INT); else nir_imm(L->F, V0, 0);
            nir_st_loc(L->F, s_end, V0);
            if (step_n) gen_as(L, step_n, TYPE_INT); else nir_imm(L->F, V0, 1);
            nir_st_loc(L->F, s_step, V0);

            int L_top = nir_new_label(L->F), L_step = nir_new_label(L->F), L_end = nir_new_label(L->F);
            L->loops[L->nloops++] = (NLoop){ L_end, L_step, 0 };
            nir_label(L->F, L_top);
            gen_var_load(L, lv, V0); nir_ld_loc(L->F, V1, s_end);
            nir_ld_loc(L->F, V2, s_step); nir_imm(L->F, V3, 0);
            int L_neg = nir_new_label(L->F), L_go = nir_new_label(L->F);
            nir_bin(L->F, NIR_LT, V4, V2, V3); nir_jnz(L->F, V4, L_neg);
            nir_bin(L->F, NIR_LT, V4, V0, V1); nir_jz(L->F, V4, L_end); nir_jmp(L->F, L_go);
            nir_label(L->F, L_neg);
            nir_bin(L->F, NIR_GT, V4, V0, V1); nir_jz(L->F, V4, L_end);
            nir_label(L->F, L_go);
            gen_block(L, n->body);
            nir_label(L->F, L_step);
            gen_var_load(L, lv, V0); nir_ld_loc(L->F, V1, s_step);
            nir_bin(L->F, NIR_ADD, V0, V0, V1); gen_var_store(L, lv, V0);
            nir_jmp(L->F, L_top);
            nir_label(L->F, L_end);
            L->nloops--;
            L->nlocs = mark;
            break;
        }
        if (range) {
            ASTNode *start = range->right ? range->left  : NULL;
            ASTNode *end   = range->right ? range->right : range->left;
            NVar *lv = loc_add(L, n->value ? n->value : "i", TYPE_INT, TYPE_INT);
            int s_end = nir_new_local(L->F);
            if (start) gen_as(L, start, TYPE_INT); else nir_imm(L->F, V0, 0);
            gen_var_store(L, lv, V0);
            if (end) gen_as(L, end, TYPE_INT); else nir_imm(L->F, V0, 10);
            nir_st_loc(L->F, s_end, V0);

            int L_top = nir_new_label(L->F), L_step = nir_new_label(L->F), L_end = nir_new_label(L->F);
            L->loops[L->nloops++] = (NLoop){ L_end, L_step, 0 };
            nir_label(L->F, L_top);
            gen_var_load(L, lv, V0); nir_ld_loc(L->F, V1, s_end);
            nir_bin(L->F, NIR_LT, V2, V0, V1); nir_jz(L->F, V2, L_end);
            gen_block(L, n->body);
            nir_label(L->F, L_step);
            gen_var_load(L, lv, V0); nir_imm(L->F, V1, 1);
            nir_bin(L->F, NIR_ADD, V0, V0, V1); gen_var_store(L, lv, V0);
            nir_jmp(L->F, L_top);
            nir_label(L->F, L_end);
            L->nloops--;
            L->nlocs = mark;
            break;
        }
        /* for x in collection (array or string) */
        DataType ct = infer_node_type(L, n->condition);
        int s_coll = nir_new_local(L->F), s_idx = nir_new_local(L->F), s_len = nir_new_local(L->F);
        gen_expr(L, n->condition); nir_st_loc(L->F, s_coll, V0);
        if (ct == TYPE_STRING) call_rt1(L, NRT_STRLEN, V0, V0);
        else nir_ld64(L->F, V0, V0, NIR_ARR_COUNT);
        nir_st_loc(L->F, s_len, V0);
        nir_imm(L->F, V0, 0); nir_st_loc(L->F, s_idx, V0);
        DataType elem = (ct == TYPE_STRING) ? TYPE_STRING : elem_type_of(L, n->condition);
        NVar *lv = loc_add(L, n->value ? n->value : "item", elem, TYPE_INT);

        int L_top = nir_new_label(L->F), L_step = nir_new_label(L->F), L_end = nir_new_label(L->F);
        L->loops[L->nloops++] = (NLoop){ L_end, L_step, 0 };
        nir_label(L->F, L_top);
        nir_ld_loc(L->F, V0, s_idx); nir_ld_loc(L->F, V1, s_len);
        nir_bin(L->F, NIR_LT, V2, V0, V1); nir_jz(L->F, V2, L_end);
        nir_ld_loc(L->F, V1, s_coll);
        if (ct == TYPE_STRING) call_rt2(L, NRT_CHARAT, V0, V1, V0);
        else call_rt2(L, NRT_ARR_GET, V0, V1, V0);
        gen_var_store(L, lv, V0);
        gen_block(L, n->body);
        nir_label(L->F, L_step);
        nir_ld_loc(L->F, V0, s_idx); nir_imm(L->F, V1, 1);
        nir_bin(L->F, NIR_ADD, V0, V0, V1); nir_st_loc(L->F, s_idx, V0);
        nir_jmp(L->F, L_top);
        nir_label(L->F, L_end);
        L->nloops--;
        L->nlocs = mark;
        break;
    }

    case AST_SWITCH_STMT: {
        DataType st = concrete(infer_node_type(L, n->condition));
        int s_sw = nir_new_local(L->F);
        gen_as(L, n->condition, st); nir_st_loc(L->F, s_sw, V0);
        int L_end = nir_new_label(L->F);
        L->loops[L->nloops++] = (NLoop){ L_end, -1, 1 };
        ASTNode *deflt = switch_default_clause(n);

        for (int i = 0; i < n->child_count; i++) {
            ASTNode *c = n->children[i];
            if (!c || c->type != AST_CASE_CLAUSE || c->child_count == 0) continue;
            int L_body = nir_new_label(L->F), L_miss = nir_new_label(L->F);
            for (int j = 0; j < c->child_count; j++) {
                gen_as(L, c->children[j], st);
                nir_ld_loc(L->F, V1, s_sw);
                if (st == TYPE_STRING) {
                    call_rt2(L, NRT_STRCMP, V0, V1, V0);
                    nir_imm(L->F, V2, 0); nir_bin(L->F, NIR_EQ, V0, V0, V2);
                } else if (st == TYPE_FLOAT) {
                    nir_bin(L->F, NIR_FEQ, V0, V1, V0);
                } else {
                    nir_bin(L->F, NIR_EQ, V0, V1, V0);
                }
                nir_jnz(L->F, V0, L_body);
            }
            nir_jmp(L->F, L_miss);
            nir_label(L->F, L_body);
            gen_block(L, c->body);
            nir_jmp(L->F, L_end);
            nir_label(L->F, L_miss);
        }
        if (deflt) gen_block(L, deflt->body);
        nir_label(L->F, L_end);
        L->nloops--;
        break;
    }

    case AST_BREAK_STMT: {
        if (L->nloops == 0) { l_fail(L, "'break' outside loop/switch (line %d)", n->line); break; }
        nir_jmp(L->F, L->loops[L->nloops - 1].break_lbl);
        break;
    }

    case AST_CONTINUE_STMT: {
        int found = -1;
        for (int i = L->nloops - 1; i >= 0; i--)
            if (!L->loops[i].is_switch) { found = i; break; }
        if (found < 0) { l_fail(L, "'continue' outside loop (line %d)", n->line); break; }
        nir_jmp(L->F, L->loops[found].cont_lbl);
        break;
    }

    case AST_RETURN_STMT: {
        ASTNode *rv = n->right ? n->right : n->left;
        if (!rv) rv = n->body;
        if (rv) gen_as(L, rv, L->ret_type);
        else    nir_imm(L->F, V0, 0);
        nir_ret(L->F, V0);
        break;
    }

    default:
        gen_expr(L, n);
        break;
    }
}

/* ------------------------------------------------------------------------
   Top-level program collection & lowering
   ------------------------------------------------------------------------ */

static void collect_decls(LowerCtx *L, ASTNode *n) {
    if (!n) return;
    if (n->type == AST_CLASS_DECL) {
        if (L->nclasses == L->cclasses) {
            L->cclasses = L->cclasses ? L->cclasses * 2 : 8;
            L->classes = realloc(L->classes, (size_t)L->cclasses * sizeof(ASTNode *));
        }
        L->classes[L->nclasses++] = n;
        return;
    }
    if (n->type == AST_FUNCTION_DECL && n->value) {
        int nparams = n->child_count;
        if (nparams > 16) nparams = 16;
        NFn *fn = fn_add(L, n->value, nparams, n);
        DataType rt = n->data_type;
        if (rt == TYPE_UNKNOWN || rt == TYPE_AUTO) rt = infer_return_type(n->body);
        fn->ret_type = (rt == TYPE_UNKNOWN || rt == TYPE_AUTO || rt == TYPE_VOID) ? TYPE_INT : rt;
        fn->ret_elem = (n->elem_type != TYPE_UNKNOWN && n->elem_type != TYPE_AUTO)
                       ? n->elem_type : TYPE_INT;
        for (int i = 0; i < nparams; i++) {
            ASTNode *p = n->children[i];
            DataType pt = (p && p->data_type != TYPE_UNKNOWN && p->data_type != TYPE_AUTO)
                          ? p->data_type : param_type_of(n->value, i);
            fn->param_types[i] = (pt == TYPE_UNKNOWN || pt == TYPE_AUTO) ? TYPE_INT : pt;
            DataType pe = (p && p->elem_type != TYPE_UNKNOWN && p->elem_type != TYPE_AUTO)
                          ? p->elem_type
                          : ((p && p->value) ? infer_elem_type_of_var(p->value) : TYPE_UNKNOWN);
            fn->param_elems[i] = (pe == TYPE_UNKNOWN || pe == TYPE_AUTO) ? TYPE_INT : pe;
        }
        return;
    }
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++) collect_decls(L, n->children[i]);
        if (n->body && n->children[0] != n->body) collect_decls(L, n->body);
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next) collect_decls(L, s);
    }
}

static void collect_top_globals(LowerCtx *L, ASTNode *program) {
    if (!program) return;
    if (program->child_count > 0) {
        for (int i = 0; i < program->child_count; i++) {
            ASTNode *s = program->children[i];
            if (s && (s->type == AST_VAR_DECL || s->type == AST_CONST_DECL) && s->value) {
                DataType t = (s->data_type != TYPE_UNKNOWN && s->data_type != TYPE_AUTO)
                             ? s->data_type : (s->right ? infer_node_type(L, s->right) : TYPE_INT);
                DataType se = (concrete(t) == TYPE_ARRAY) ? infer_elem_type_of_var(s->value) : TYPE_UNKNOWN;
                DataType el = (se != TYPE_UNKNOWN && se != TYPE_AUTO) ? se : (s->right ? elem_type_of(L, s->right) : TYPE_INT);
                glb_add(L, s->value, concrete(t), el);
            }
        }
    } else {
        for (ASTNode *s = block_first(program); s; s = s->next) {
            if ((s->type == AST_VAR_DECL || s->type == AST_CONST_DECL) && s->value) {
                DataType t = (s->data_type != TYPE_UNKNOWN && s->data_type != TYPE_AUTO)
                             ? s->data_type : (s->right ? infer_node_type(L, s->right) : TYPE_INT);
                DataType se = (concrete(t) == TYPE_ARRAY) ? infer_elem_type_of_var(s->value) : TYPE_UNKNOWN;
                DataType el = (se != TYPE_UNKNOWN && se != TYPE_AUTO) ? se : (s->right ? elem_type_of(L, s->right) : TYPE_INT);
                glb_add(L, s->value, concrete(t), el);
            }
        }
    }
}

static int nir_match_self_sub(ASTNode *e, const char *fn_name, const char *pname, int64_t *out_d) {
    if (!e || e->type != AST_CALL_EXPR || !e->value || strcmp(e->value, fn_name) != 0 ||
        e->child_count != 1) return 0;
    ASTNode *a = e->children[0];
    if (!a || a->type != AST_BINARY_EXPR || !a->value || strcmp(a->value, "-") != 0 ||
        !a->left || a->left->type != AST_IDENTIFIER || !a->left->value ||
        strcmp(a->left->value, pname) != 0 ||
        !a->right || a->right->type != AST_LITERAL || a->right->data_type != TYPE_INT || !a->right->value)
        return 0;
    int64_t d = strtoll(a->right->value, NULL, 0);
    if (d < 1 || d > 1000000) return 0;
    *out_d = d;
    return 1;
}

static int try_lower_recursive_binadd_nir(LowerCtx *L, NFn *fn) {
    ASTNode *n = fn->node;
    if (!n || !n->body || fn->nparams != 1 || fn->ret_type != TYPE_INT ||
        fn->param_types[0] != TYPE_INT)
        return 0;
    ASTNode *p = n->children[0];
    if (!p || !p->value) return 0;
    const char *pname = p->value;
    ASTNode *s1 = block_first(n->body);
    if (!s1 || s1->type != AST_IF_STMT || s1->right != NULL || !s1->next) return 0;
    ASTNode *s2 = s1->next;
    if (s2->next != NULL || s2->type != AST_RETURN_STMT) return 0;

    ASTNode *cond = s1->condition;
    if (!cond || cond->type != AST_BINARY_EXPR || !cond->value ||
        !cond->left || cond->left->type != AST_IDENTIFIER || !cond->left->value ||
        strcmp(cond->left->value, pname) != 0 ||
        !cond->right || cond->right->type != AST_LITERAL || cond->right->data_type != TYPE_INT || !cond->right->value)
        return 0;
    int64_t c_imm = strtoll(cond->right->value, NULL, 0);
    int64_t c_le;
    if (!strcmp(cond->value, "<="))     c_le = c_imm;
    else if (!strcmp(cond->value, "<")) c_le = c_imm - 1;
    else return 0;
    if (c_le < -1000000 || c_le > 1000000) return 0;

    ASTNode *b1 = block_first(s1->body);
    if (!b1 || b1->type != AST_RETURN_STMT || b1->next != NULL) return 0;
    ASTNode *be = b1->right ? b1->right : (b1->left ? b1->left : b1->body);
    if (!be) return 0;
    int base_is_param = 0;
    int64_t base_k = 0;
    if (be->type == AST_IDENTIFIER && be->value && strcmp(be->value, pname) == 0) {
        base_is_param = 1;
    } else if (be->type == AST_LITERAL && be->data_type == TYPE_INT && be->value) {
        base_k = strtoll(be->value, NULL, 0);
    } else return 0;

    ASTNode *re = s2->right ? s2->right : (s2->left ? s2->left : s2->body);
    if (!re || re->type != AST_BINARY_EXPR || !re->value || strcmp(re->value, "+") != 0)
        return 0;
    int64_t d1 = 0, d2 = 0;
    if (!nir_match_self_sub(re->left, fn->name, pname, &d1) ||
        !nir_match_self_sub(re->right, fn->name, pname, &d2))
        return 0;
    if (d1 > d2) { int64_t tmp = d1; d1 = d2; d2 = tmp; }

    /* Emit tail-accumulator loop in NIR for AArch64, ARM32, RISC-V 64/32, x86-32. */
    int s_n = 0; /* param 0 slot */
    int s_acc = nir_new_local(L->F);
    int L_loop = nir_new_label(L->F), L_done = nir_new_label(L->F), L_b1 = nir_new_label(L->F);

    nir_imm(L->F, V0, 0);
    nir_st_loc(L->F, s_acc, V0);

    nir_ld_loc(L->F, V0, s_n);
    nir_imm(L->F, V1, c_le + d1);
    nir_bin(L->F, NIR_GT, V2, V0, V1);
    nir_jz(L->F, V2, L_done);

    nir_label(L->F, L_loop);
    nir_ld_loc(L->F, V0, s_n);
    nir_imm(L->F, V1, d1);
    nir_bin(L->F, NIR_SUB, V0, V0, V1);
    nir_arg(L->F, 0, V0);
    nir_call(L->F, V0, fn->fn_id, 1);
    nir_ld_loc(L->F, V1, s_acc);
    nir_bin(L->F, NIR_ADD, V1, V1, V0);
    nir_st_loc(L->F, s_acc, V1);

    nir_ld_loc(L->F, V0, s_n);
    nir_imm(L->F, V1, d2);
    nir_bin(L->F, NIR_SUB, V0, V0, V1);
    nir_st_loc(L->F, s_n, V0);
    nir_imm(L->F, V1, c_le + d1);
    nir_bin(L->F, NIR_GT, V2, V0, V1);
    nir_jnz(L->F, V2, L_loop);

    nir_label(L->F, L_done);
    nir_ld_loc(L->F, V0, s_n);
    nir_imm(L->F, V1, c_le);
    nir_bin(L->F, NIR_LE, V2, V0, V1);
    nir_jnz(L->F, V2, L_b1);
    /* c_le < n <= c_le + d1 -> add base(n - d1) + base(n - d2) */
    nir_ld_loc(L->F, V3, s_acc);
    if (base_is_param) {
        nir_bin(L->F, NIR_ADD, V0, V0, V0);
        nir_imm(L->F, V1, d1 + d2);
        nir_bin(L->F, NIR_SUB, V0, V0, V1);
    } else {
        nir_imm(L->F, V0, base_k * 2);
    }
    nir_bin(L->F, NIR_ADD, V0, V3, V0);
    nir_ret(L->F, V0);

    nir_label(L->F, L_b1);
    nir_ld_loc(L->F, V3, s_acc);
    if (!base_is_param) nir_imm(L->F, V0, base_k);
    nir_bin(L->F, NIR_ADD, V0, V3, V0);
    nir_ret(L->F, V0);
    return 1;
}

static void lower_user_func(LowerCtx *L, NFn *fn) {
    L->F = &L->M->funcs[fn->fn_id];
    L->ret_type = fn->ret_type;
    L->nlocs = 0;

    ASTNode *n = fn->node;
    ASTNode *prev_fn = infer_enter_function(n);
    for (int i = 0; i < n->child_count && i < fn->nparams; i++) {
        ASTNode *p = n->children[i];
        if (!p || !p->value) continue;
        DataType pt = (p->data_type != TYPE_UNKNOWN && p->data_type != TYPE_AUTO)
                      ? p->data_type : fn->param_types[i];
        loc_add_param(L, p->value, i, concrete(pt), fn->param_elems[i]);
    }

    if (!try_lower_recursive_binadd_nir(L, fn)) {
        gen_block(L, n->body);
        nir_imm(L->F, V0, 0);
        nir_ret(L->F, V0);
    }
    infer_enter_function(prev_fn);
}

int nir_lower_program(ASTNode *program, NirModule *m) {
    infer_function_signatures(program);
    nir_module_init(m);
    nir_emit_runtime(m);

    LowerCtx L;
    memset(&L, 0, sizeof(L));
    L.M = m;

    collect_decls(&L, program);
    collect_top_globals(&L, program);

    if (fn_find(&L, "_json_parse_value") &&
        fn_find(&L, "_json_parse_string") &&
        fn_find(&L, "_json_parse_number") &&
        fn_find(&L, "json_parse_array")) {
        l_fail(&L, "JSON stdlib requires dynamic typing (C backend)");
    }

    /* Create entry function `_sub_main` */
    m->entry_func = nir_add_func(m, "_sub_main", 0);

    /* Lower all user functions */
    for (int i = 0; i < L.nfns && !m->failed; i++)
        lower_user_func(&L, &L.fns[i]);

    /* Lower top-level statements into `_sub_main` */
    if (!m->failed) {
        L.F = &m->funcs[m->entry_func];
        L.ret_type = TYPE_INT;
        L.nlocs = 0;
        if (program->child_count > 0) {
            for (int i = 0; i < program->child_count && !m->failed; i++)
                gen_stmt(&L, program->children[i]);
        } else {
            for (ASTNode *s = block_first(program); s && !m->failed; s = s->next)
                gen_stmt(&L, s);
        }
        /* If user defined a `main()` function and nothing explicitly called it at top-level,
           check if top-level had only decls: actually SUB executes top-level directly and
           calls `main()` only if explicitly called, matching `subi` and `x64_codegen.c`. */
        nir_imm(L.F, V0, 0);
        nir_ret(L.F, V0);
    }

    if (!m->failed) nir_optimize(m);

    free(L.fns);
    free(L.fn_ht);
    free(L.classes);
    free(L.glbs);
    free(L.locs);
    return m->failed ? 1 : 0;
}
