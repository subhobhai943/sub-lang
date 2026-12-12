#define _GNU_SOURCE
/* ========================================
   SUB Language - AST to x86-64 machine code
   ----------------------------------------
   A straightforward single-accumulator code generator: every expression
   leaves its result in RAX, and a binary operator evaluates its left side,
   pushes it, evaluates its right side, and pops. That is not the fastest
   shape a compiler can take, but it is the one whose correctness is easiest
   to see, and it means adding a construct never requires thinking about
   register allocation.

   Values are statically typed. The types come from the same inference pass
   the C, Rust, Java, Go, Swift and Kotlin backends use (codegen_infer.c), so
   a program compiled here and the same program transpiled elsewhere agree
   about what every expression is - and a fix to inference fixes all of them
   at once. An integer or boolean occupies RAX directly, a double occupies
   RAX as its raw bit pattern, and a string is a pointer into the bump heap.

   Anything this backend cannot compile is reported through nc_fail() rather
   than mis-compiled; the driver falls back to the C backend and says why.
   ======================================== */

#include "x64_internal.h"
#include "pe64.h"
#include "../codegen/codegen_switch.h"
#include "../codegen/codegen_globals.h"
#include "sub_compiler.h"
#include "codegen_infer.h"
#include "windows_compat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T (&C->text)

/* Quiet NaN, used as the "no value" sentinel for functions that can return
   null as well as a number - the same representation the statically typed
   transpiler backends use, so the two agree. */
#define NULL_F64  0x7FF8000000000000ULL

/* `elem` is meaningful only when type is TYPE_ARRAY: SUB arrays are
   homogeneous in practice, and the element type decides how an element is
   loaded, stored and printed. */
/* `global` picks where the value lives: a frame slot off RBP, or a fixed
   cell in the BSS. `slot` indexes whichever it is. */
typedef struct { char *name; int slot; DataType type; DataType elem;
                 int global; int reg; int reg_idx; } Local;

typedef struct LoopCtx {
    struct LoopCtx *prev;
    size_t *brk;  int nbrk,  cbrk;
    size_t *cont; int ncont, ccont;
    int is_switch;   /* catches `break`, but `continue` belongs to a loop */
} LoopCtx;

typedef struct { char *name; ASTNode *decl; } FnRec;

static NCtx *C;

/* Element type to give the next array literal, when the declaration it is
   being bound to knows better than the literal does - `let a = []` followed
   by push(a, "x"). Consumed by the literal that reads it. */
static DataType g_literal_elem = TYPE_UNKNOWN;

static const int CALLEE_REGS[5] = { RBX, R12, R13, R14, R15 };

/* Current function being emitted. */
static struct {
    Local   *locals; int nloc, cloc;
    int      nstack; /* active stack-allocated local slots */
    int      peak;   /* most stack slots live at once: what the frame must hold */
    int      nsaved; /* callee-saved regs (0..5) saved in this function's prologue */
    uint8_t  reg_used;
    DataType ret_type;
    int      ret_nullable;
    size_t  *rets;   int nrets, crets;
    LoopCtx *loop;
} F;

static FnRec *g_fns; static int g_nfns, g_cfns;

static void gen_stmt(ASTNode *n);
static void gen_expr(ASTNode *n);
static void gen_as(ASTNode *n, DataType want);
static DataType ty(ASTNode *n);
static void gen_do_while(ASTNode *n);
static void gen_switch(ASTNode *n);
static ASTNode *block_first(ASTNode *n);

/* ----------------------------------------------------------------
   Small growable arrays
   ---------------------------------------------------------------- */

static void *grow(void *p, int *cap, size_t elem) {
    int n = *cap ? *cap * 2 : 16;
    void *q = realloc(p, (size_t)n * elem);
    if (!q) abort();
    *cap = n;
    return q;
}

static void push_site(size_t **arr, int *n, int *cap, size_t site) {
    if (*n == *cap) *arr = grow(*arr, cap, sizeof(size_t));
    (*arr)[(*n)++] = site;
}

static void here(size_t site) { e_patch_rel32(T, site, C->text.len); }

/* ----------------------------------------------------------------
   Locals
   ---------------------------------------------------------------- */

/* Class declarations, so `Point.new` can find its field defaults wherever
   the class was declared. The registry points into the program AST and owns
   nothing; it is rebuilt per compilation. */
static ASTNode **g_native_classes;
static int g_native_class_count, g_native_class_cap;

static void native_classes_collect(ASTNode *n) {
    if (!n) return;
    if (n->type == AST_CLASS_DECL) {
        if (g_native_class_count == g_native_class_cap)
            g_native_classes = grow(g_native_classes, &g_native_class_cap,
                                    sizeof(ASTNode *));
        g_native_classes[g_native_class_count++] = n;
    }
    native_classes_collect(n->left);
    native_classes_collect(n->right);
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++)
            native_classes_collect(n->children[i]);
        if (n->body && n->children[0] != n->body)
            native_classes_collect(n->body);
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next)
            native_classes_collect(s);
    }
}

static ASTNode *native_class_lookup(const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < g_native_class_count; i++)
        if (g_native_classes[i]->value &&
            strcmp(g_native_classes[i]->value, name) == 0)
            return g_native_classes[i];
    return NULL;
}

/* The program's top-level variables. Unlike F.locals these outlive a
   function, so reset_fn() leaves them alone. */
static Local GLOB[X64_G_GLOBAL_N];
static int   NGLOB = 0;
static Globals g_globals;

static Local *glob_find(const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < NGLOB; i++)
        if (strcmp(GLOB[i].name, name) == 0) return &GLOB[i];
    return NULL;
}

/* Backwards, so an inner declaration shadows an outer one of the same name.
   A local always wins over a global of the same name, which is what a
   parameter or a `let` inside the function means. */
static Local *loc_find(const char *name) {
    if (!name) return NULL;
    for (int i = F.nloc - 1; i >= 0; i--)
        if (strcmp(F.locals[i].name, name) == 0) return &F.locals[i];
    for (int i = 0; i < NGLOB; i++)
        if (strcmp(GLOB[i].name, name) == 0) return &GLOB[i];
    return NULL;
}

/* Slots live until the block that declared them ends. A loop body is a block,
   which is what makes `for i in ...` around an outer `i` shadow it rather
   than overwrite it -- the interpreter gives each iteration its own scope, so
   the outer name still holds its old value once the loop is done. */
static int loc_mark(void) { return F.nloc; }

static void loc_release(int mark) {
    for (int i = F.nloc - 1; i >= mark; i--) {
        if (F.locals[i].reg >= 0)
            F.reg_used &= (uint8_t)~(1u << F.locals[i].reg_idx);
        else
            F.nstack--;
        free(F.locals[i].name);
    }
    F.nloc = mark;
}

/* Locals only. A global is never what a declaration or a parameter inside a
   function means -- `fn takes(shadowed)` binds the parameter, and a `let` of
   the name binds a new local -- so this must not see one. */
static Local *loc_find_local(const char *name) {
    if (!name) return NULL;
    for (int i = F.nloc - 1; i >= 0; i--)
        if (strcmp(F.locals[i].name, name) == 0) return &F.locals[i];
    return NULL;
}

static Local *loc_alloc_slot(const char *name, DataType t, int allow_reg) {
    if (F.nloc == F.cloc) F.locals = grow(F.locals, &F.cloc, sizeof(Local));
    Local *e = &F.locals[F.nloc];
    e->name = strdup(name ? name : "_");
    e->type = t;
    e->elem = TYPE_INT;
    e->global = 0;
    e->reg = -1;
    e->reg_idx = -1;
    e->slot = -1;
    if (allow_reg) {
        for (int r = 0; r < F.nsaved; r++) {
            if (!(F.reg_used & (uint8_t)(1u << r))) {
                F.reg_used |= (uint8_t)(1u << r);
                e->reg = CALLEE_REGS[r];
                e->reg_idx = r;
                break;
            }
        }
    }
    if (e->reg < 0) {
        e->slot = F.nstack++;
        if (F.nstack > F.peak) F.peak = F.nstack;
    }
    F.nloc++;
    return e;
}

static Local *loc_add(const char *name, DataType t) {
    Local *e = loc_find_local(name);
    if (e) { if (e->type == TYPE_UNKNOWN) e->type = t; return e; }
    return loc_alloc_slot(name, t, 1);
}

/* A fresh slot even when the name is already taken: what a loop variable
   needs, so that assigning to it cannot reach the outer one. */
static Local *loc_declare(const char *name, DataType t) {
    return loc_alloc_slot(name, t, 1);
}

/* A name no SUB program can write, for hidden compiler temporaries (switch
   scrutinee, loop cursors). Always stack-allocated so disp(slot) is valid. */
static Local *loc_add_hidden(const char *what) {
    static int n = 0;
    char buf[32];
    snprintf(buf, sizeof(buf), " %s%d", what, n++);
    return loc_alloc_slot(buf, TYPE_INT, 0);
}

/* Frame displacement of a stack slot (sits below saved callee-saved regs). */
static int32_t disp(int slot) { return -8 * (F.nsaved + slot + 1); }

static int32_t slot_disp(const Local *l) { return disp(l->slot); }

/* Read or write a variable wherever it lives (callee-saved register, frame
   slot, or BSS global). R11 is the scratch for BSS addresses. */
static void var_load(int reg, const Local *l) {
    if (l->reg >= 0) { e_mov_r_r(T, reg, l->reg); return; }
    if (!l->global) { e_mov_r_mem(T, reg, RBP, slot_disp(l)); return; }
    nc_load_bss(C, R11, 0x400 + 8ULL * (uint64_t)l->slot);
    e_mov_r_mem(T, reg, R11, 0);
}

static void var_store(const Local *l, int reg) {
    if (l->reg >= 0) { e_mov_r_r(T, l->reg, reg); return; }
    if (!l->global) { e_mov_mem_r(T, RBP, slot_disp(l), reg); return; }
    nc_load_bss(C, R11, 0x400 + 8ULL * (uint64_t)l->slot);
    e_mov_mem_r(T, R11, 0, reg);
}

/* ----------------------------------------------------------------
   Function registry
   ---------------------------------------------------------------- */

#define X64_FN_HASH_SZ 16384
static int g_fn_ht[X64_FN_HASH_SZ];
static int g_fn_ht_built = 0;

static uint32_t x64_name_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

static void fn_ht_reset(void) {
    memset(g_fn_ht, -1, sizeof(g_fn_ht));
    g_fn_ht_built = 1;
}

static void fn_ht_insert(const char *name, int idx) {
    if (!g_fn_ht_built) fn_ht_reset();
    uint32_t slot = x64_name_hash(name) & (X64_FN_HASH_SZ - 1);
    for (int probe = 0; probe < X64_FN_HASH_SZ; probe++) {
        int cur = g_fn_ht[slot];
        if (cur < 0) { g_fn_ht[slot] = idx; return; }
        if (strcmp(g_fns[cur].name, name) == 0) return;
        slot = (slot + 1) & (X64_FN_HASH_SZ - 1);
    }
}

static ASTNode *fn_find(const char *name) {
    if (!name || g_nfns == 0) return NULL;
    if (g_fn_ht_built) {
        uint32_t slot = x64_name_hash(name) & (X64_FN_HASH_SZ - 1);
        for (int probe = 0; probe < X64_FN_HASH_SZ; probe++) {
            int cur = g_fn_ht[slot];
            if (cur < 0) return NULL;
            if (strcmp(g_fns[cur].name, name) == 0) return g_fns[cur].decl;
            slot = (slot + 1) & (X64_FN_HASH_SZ - 1);
        }
    }
    for (int i = 0; i < g_nfns; i++)
        if (strcmp(g_fns[i].name, name) == 0) return g_fns[i].decl;
    return NULL;
}

static void fn_register(ASTNode *n) {
    if (!n) return;
    if (n->type == AST_FUNCTION_DECL && n->value) {
        if (g_nfns == g_cfns) g_fns = grow(g_fns, &g_cfns, sizeof(FnRec));
        g_fns[g_nfns].name = strdup(n->value);
        g_fns[g_nfns].decl = n;
        fn_ht_insert(g_fns[g_nfns].name, g_nfns);
        g_nfns++;
    }
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++) fn_register(n->children[i]);
        if (n->body && n->children[0] != n->body) {
            for (ASTNode *s = n->body; s; s = s->next) fn_register(s);
        }
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next) fn_register(s);
    }
    if (n->type != AST_FUNCTION_DECL) {
        if (n->left)  fn_register(n->left);
        if (n->right) fn_register(n->right);
    }
}

/* ----------------------------------------------------------------
   Types
   ---------------------------------------------------------------- */

static int is_cmp_op(const char *op) {
    return op && (!strcmp(op, "==") || !strcmp(op, "!=") || !strcmp(op, "<") ||
                  !strcmp(op, ">")  || !strcmp(op, "<=") || !strcmp(op, ">="));
}

static int is_logic_op(const char *op) {
    return op && (!strcmp(op, "&&") || !strcmp(op, "||") ||
                  !strcmp(op, "and") || !strcmp(op, "or"));
}

/* Builtins whose result type does not depend on the argument. */
static int builtin_fixed_type(const char *name, DataType *out) {
    static const struct { const char *n; DataType t; } tab[] = {
        {"str", TYPE_STRING}, {"to_string", TYPE_STRING}, {"upper", TYPE_STRING},
        {"lower", TYPE_STRING}, {"trim", TYPE_STRING}, {"type", TYPE_STRING},
        {"chr", TYPE_STRING}, {"ord", TYPE_INT},
        {"int", TYPE_INT}, {"len", TYPE_INT}, {"floor", TYPE_INT},
        {"ceil", TYPE_INT}, {"round", TYPE_INT},
        {"float", TYPE_FLOAT}, {"sqrt", TYPE_FLOAT},
        {"print", TYPE_VOID}, {"println", TYPE_VOID}, {"show", TYPE_VOID},
        {"eprint", TYPE_VOID}, {"eprintln", TYPE_VOID},
        {"read_file", TYPE_STRING}, {"sha256", TYPE_STRING}, {"write_file", TYPE_INT},
        {"append_file", TYPE_INT}, {"read_bytes", TYPE_ARRAY}, {"write_bytes", TYPE_INT},
        {"file_exists", TYPE_BOOL}, {"is_dir", TYPE_BOOL}, {"mkdir", TYPE_BOOL},
        {"list_dir", TYPE_ARRAY}, {"remove", TYPE_BOOL}, {"rename", TYPE_BOOL},
        {"chmod", TYPE_BOOL}, {"env", TYPE_STRING}, {"args", TYPE_ARRAY},
        {"exec", TYPE_OBJECT}, {"keys", TYPE_ARRAY}, {"object_keys", TYPE_ARRAY},
        {"has_key", TYPE_BOOL}, {"exit", TYPE_VOID},
        {"net_fetch", TYPE_STRING}, {"net_post", TYPE_STRING}, {"net_download", TYPE_INT},
        {"tcp_listen", TYPE_INT}, {"tcp_accept", TYPE_INT}, {"tcp_connect", TYPE_INT},
        {"tcp_read", TYPE_STRING}, {"tcp_write", TYPE_INT}, {"tcp_close", TYPE_BOOL},
        {"tcp_peer", TYPE_STRING}, {"tcp_port", TYPE_INT},
        {"http_read_request", TYPE_OBJECT}, {"http_send_response", TYPE_INT},
        {"http_respond", TYPE_INT},
        {"time_ms", TYPE_INT}, {"sleep_ms", TYPE_VOID},
        {"ffi_open", TYPE_INT}, {"ffi_sym", TYPE_INT}, {"ffi_close", TYPE_BOOL},
        {"ffi_error", TYPE_STRING}, {"ffi_call_int", TYPE_INT},
        {"ffi_call_float", TYPE_FLOAT}, {"ffi_call_str", TYPE_STRING},
        {"ffi_call_void", TYPE_VOID}, {"ffi_alloc", TYPE_INT},
        {"ffi_free", TYPE_VOID}, {"ffi_read_str", TYPE_STRING},
        {"ffi_write_bytes", TYPE_INT},
        {NULL, TYPE_UNKNOWN}
    };
    for (int i = 0; tab[i].n; i++)
        if (strcmp(name, tab[i].n) == 0) { *out = tab[i].t; return 1; }
    return 0;
}

static DataType elem_type_of(ASTNode *n);

static DataType num_merge(DataType a, DataType b) {
    if (a == TYPE_FLOAT || b == TYPE_FLOAT) return TYPE_FLOAT;
    return TYPE_INT;
}

static DataType ty(ASTNode *n) {
    if (!n) return TYPE_UNKNOWN;
    switch (n->type) {
    case AST_ARRAY_LITERAL:
        return TYPE_ARRAY;
    case AST_OBJECT_LITERAL:
        return TYPE_OBJECT;
    case AST_ARRAY_ACCESS: {
        DataType lt = n->left ? ty(n->left) : TYPE_UNKNOWN;
        if (lt == TYPE_OBJECT || (n->left && infer_expr_type(n->left) == TYPE_OBJECT))
            return infer_expr_type(n);
        if (lt == TYPE_STRING) return TYPE_STRING;
        return elem_type_of(n->left);
    }
    case AST_MEMBER_ACCESS:
        if (n->value && !strcmp(n->value, "length")) return TYPE_INT;
        if (n->value && !strcmp(n->value, "new")) return TYPE_OBJECT;
        return infer_expr_type(n);
    case AST_IDENTIFIER: {
        Local *l = loc_find(n->value);
        if (l && l->type != TYPE_UNKNOWN) return l->type;
        break;
    }
    case AST_BINARY_EXPR: {
        const char *op = n->value;
        if (is_cmp_op(op) || is_logic_op(op)) return TYPE_BOOL;
        if (op && (!strcmp(op, "&") || !strcmp(op, "|") || !strcmp(op, "^") ||
                   !strcmp(op, "<<") || !strcmp(op, ">>")))
            return TYPE_INT;
        DataType lt = ty(n->left), rt = ty(n->right);
        if (op && !strcmp(op, "+") && (lt == TYPE_STRING || rt == TYPE_STRING))
            return TYPE_STRING;
        if (op && !strcmp(op, "**")) {
            if (lt == TYPE_INT && rt == TYPE_INT && !exponent_is_negative(n->right))
                return TYPE_INT;
            return TYPE_FLOAT;
        }
        return num_merge(lt, rt);
    }
    case AST_UNARY_EXPR: {
        const char *op = n->value;
        if (op && (!strcmp(op, "!") || !strcmp(op, "not"))) return TYPE_BOOL;
        if (op && !strcmp(op, "~")) return TYPE_INT;
        return ty(n->right ? n->right : n->left);
    }
    case AST_TERNARY_EXPR: {
        DataType a = ty(n->left), b = ty(n->right);
        if (a == b) return a;
        if (a == TYPE_UNKNOWN || a == TYPE_NULL) return b;
        if (b == TYPE_UNKNOWN || b == TYPE_NULL) return a;
        return num_merge(a, b);
    }
    case AST_CALL_EXPR: {
        DataType t;
        if (n->value && builtin_fixed_type(n->value, &t)) return t;
        if (n->value && (!strcmp(n->value, "abs") || !strcmp(n->value, "min") ||
                         !strcmp(n->value, "max"))) {
            DataType a = ty(n->child_count > 0 ? n->children[0] : NULL);
            DataType b = n->child_count > 1 ? ty(n->children[1]) : a;
            return num_merge(a, b);
        }
        if (n->value && !strcmp(n->value, "pop") && n->child_count > 0)
            return elem_type_of(n->children[0]);
        if (n->value && (!strcmp(n->value, "push") ||
                         !strcmp(n->value, "append")))
            return TYPE_NULL;
        ASTNode *d = fn_find(n->value);
        if (d && d->data_type != TYPE_UNKNOWN && d->data_type != TYPE_AUTO)
            return d->data_type;
        break;
    }
    default: break;
    }
    DataType t = infer_expr_type(n);
    if (t == TYPE_AUTO || t == TYPE_GENERIC) t = TYPE_UNKNOWN;
    return t;
}

/* The element type of an array-valued expression. */
static DataType elem_type_of(ASTNode *n) {
    if (!n) return TYPE_INT;
    if (n->type == AST_ARRAY_LITERAL) {
        if (n->child_count == 0 && n->elem_type != TYPE_UNKNOWN &&
            n->elem_type != TYPE_AUTO)
            return n->elem_type;
        DataType t = TYPE_UNKNOWN;
        for (int i = 0; i < n->child_count; i++) {
            DataType e = ty(n->children[i]);
            if (e == TYPE_UNKNOWN || e == TYPE_NULL) continue;
            if (t == TYPE_UNKNOWN) { t = e; continue; }
            if (t == e) continue;
            if ((t == TYPE_INT && e == TYPE_FLOAT) ||
                (t == TYPE_FLOAT && e == TYPE_INT)) { t = TYPE_FLOAT; continue; }
            return TYPE_GENERIC;
        }
        if (t == TYPE_INT || t == TYPE_BOOL) {
            for (int i = 0; i < n->child_count; i++) {
                if (expr_is_null_literal(n->children[i])) return TYPE_GENERIC;
            }
        }
        return t == TYPE_UNKNOWN ? TYPE_INT : t;
    }
    if (n->type == AST_IDENTIFIER) {
        Local *l = loc_find(n->value);
        if (l && l->type == TYPE_ARRAY && l->elem != TYPE_UNKNOWN) return l->elem;
        DataType t = infer_elem_type_of_var(n->value);
        if (t != TYPE_UNKNOWN) return t;
    }
    if (n->type == AST_MEMBER_ACCESS || n->type == AST_ARRAY_ACCESS) {
        DataType t = infer_elem_type(n);
        if (t != TYPE_UNKNOWN && t != TYPE_AUTO) return t;
    }
    if (n->type == AST_CALL_EXPR && n->value) {
        if (!strcmp(n->value, "split") || !strcmp(n->value, "keys") ||
            !strcmp(n->value, "object_keys") || !strcmp(n->value, "args") ||
            !strcmp(n->value, "list_dir"))
            return TYPE_STRING;
        if (!strcmp(n->value, "read_bytes") || !strcmp(n->value, "range"))
            return TYPE_INT;
        ASTNode *decl = fn_find(n->value);
        if (decl && decl->elem_type != TYPE_UNKNOWN &&
            decl->elem_type != TYPE_AUTO)
            return decl->elem_type;
    }
    return TYPE_INT;
}

static int vk_from_type(DataType t) {
    switch (t) {
    case TYPE_FLOAT:   return VK_FLOAT;
    case TYPE_STRING:  return VK_STRING;
    case TYPE_BOOL:    return VK_BOOL;
    case TYPE_NULL:    return VK_NULL;
    case TYPE_ARRAY:   return VK_ARRAY;
    case TYPE_OBJECT:  return VK_OBJECT;
    case TYPE_GENERIC: return VK_DYNAMIC;
    default:           return VK_INT;
    }
}

/* The tag stored in an array header, so the runtime can format/push elements. */
static int array_kind(DataType elem) {
    if (elem == TYPE_GENERIC || elem == TYPE_UNKNOWN || elem == TYPE_AUTO)
        return elem == TYPE_GENERIC ? AK_DYNAMIC : AK_INT;
    return vk_from_type(elem);
}

/* An unresolved type is compiled as an integer: that is what the semantic
   pass already assumes for un-annotated declarations, and it keeps a stray
   TYPE_UNKNOWN from silently producing a different representation here than
   in the other backends. */
static DataType concrete(DataType t) {
    switch (t) {
    case TYPE_FLOAT: case TYPE_STRING: case TYPE_BOOL:
    case TYPE_INT:   case TYPE_ARRAY:
    case TYPE_OBJECT:                    return t;
    default: return TYPE_INT;
    }
}

/* Names for the AST node kinds this backend may refuse, so a fallback
   message says "an array literal" rather than "expression form 29". */
static const char *ast_kind_name(ASTNodeType t) {
    switch (t) {
    case AST_ARRAY_LITERAL:   return "an array literal";
    case AST_OBJECT_LITERAL:  return "an object literal";
    case AST_ARRAY_ACCESS:    return "array indexing";
    case AST_MEMBER_ACCESS:   return "member access";
    case AST_NEW_EXPR:        return "`new`";
    case AST_ARROW_FUNCTION:  return "an arrow function";
    case AST_TRY_STMT:        return "try/catch";
    case AST_THROW_STMT:      return "throw";
    case AST_SWITCH_STMT:     return "switch";
    case AST_DO_WHILE_STMT:   return "do/while";
    case AST_ARRAY_ITERATION: return "iterating a collection";
    case AST_UI_COMPONENT:    return "a UI declaration";
    case AST_EMBED_CODE:
    case AST_EMBED_C:
    case AST_EMBED_CPP:       return "an embedded code block";
    case AST_RANGE_EXPR:      return "a bare range()";
    case AST_FFI_DECL:        return "FFI declarations";
    default:                  return NULL;
    }
}

/* Report an unsupported construct by name where one is known. */
static void fail_unsupported(ASTNode *n, const char *what) {
    const char *name = ast_kind_name(n->type);
    if (name)
        nc_fail(C, "%s is not supported by the native backend (line %d)",
                name, n->line);
    else
        nc_fail(C, "this %s is not supported by the native backend "
                   "(node kind %d, line %d)", what, (int)n->type, n->line);
}

static int is_unresolved_obj_read(ASTNode *n) {
    if (!n) return 0;
    if (n->type == AST_ARRAY_ACCESS && n->left &&
        (ty(n->left) == TYPE_OBJECT || infer_expr_type(n->left) == TYPE_OBJECT)) {
        DataType t = infer_expr_type(n);
        return (t == TYPE_UNKNOWN || t == TYPE_AUTO || t == TYPE_GENERIC || t == TYPE_NULL);
    }
    if (n->type == AST_MEMBER_ACCESS && n->left && n->value &&
        strcmp(n->value, "length") != 0 && strcmp(n->value, "new") != 0 &&
        (ty(n->left) == TYPE_OBJECT || ty(n->left) == TYPE_GENERIC ||
         infer_expr_type(n->left) == TYPE_OBJECT)) {
        DataType t = infer_expr_type(n);
        return (t == TYPE_UNKNOWN || t == TYPE_AUTO || t == TYPE_GENERIC || t == TYPE_NULL);
    }
    return 0;
}

static int is_obj_slot_expr(ASTNode *n) {
    if (!n) return 0;
    if (n->type == AST_ARRAY_ACCESS && n->left &&
        (ty(n->left) == TYPE_OBJECT || infer_expr_type(n->left) == TYPE_OBJECT))
        return 1;
    if (n->type == AST_MEMBER_ACCESS && n->left && n->value &&
        strcmp(n->value, "length") != 0 && strcmp(n->value, "new") != 0 &&
        (ty(n->left) == TYPE_OBJECT || ty(n->left) == TYPE_GENERIC ||
         infer_expr_type(n->left) == TYPE_OBJECT))
        return 1;
    return 0;
}

/* Evaluate base object -> RDI and key string -> RSI. */
static void gen_obj_base_and_key(ASTNode *n) {
    gen_expr(n->left);
    e_push(T, RAX);
    if (n->type == AST_MEMBER_ACCESS) {
        nc_load_cstr(C, RSI, n->value ? n->value : "");
    } else if (n->right && n->right->type == AST_LITERAL &&
               n->right->data_type == TYPE_STRING && n->right->value) {
        nc_load_cstr(C, RSI, n->right->value);
    } else {
        gen_as(n->right, TYPE_STRING);
        e_mov_r_r(T, RSI, RAX);
    }
    e_pop(T, RDI);
}

static void convert(DataType from, DataType want, ASTNode *src) {
    from = concrete(from);
    want = concrete(want);
    if (from == want) return;

    if (want == TYPE_FLOAT && (from == TYPE_INT || from == TYPE_BOOL)) {
        e_cvtsi2sd(T, XMM0, RAX);
        e_movq_r_x(T, RAX, XMM0);
        return;
    }
    if (want == TYPE_INT && from == TYPE_FLOAT) {
        e_movq_x_r(T, XMM0, RAX);
        e_cvttsd2si(T, RAX, XMM0);
        return;
    }
    if (want == TYPE_INT && from == TYPE_STRING) {
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_STRTOL);
        return;
    }
    if (want == TYPE_INT && from == TYPE_BOOL) return;
    if (want == TYPE_BOOL && (from == TYPE_INT)) return;

    if (want == TYPE_STRING) {
        e_mov_r_r(T, RDI, RAX);
        if (from == TYPE_FLOAT)      nc_call_rt(C, RT_F2S);
        else if (from == TYPE_BOOL)  nc_call_rt(C, RT_B2S);
        else if (from == TYPE_ARRAY) nc_call_rt(C, RT_ARR_STR);
        else if (from == TYPE_OBJECT) nc_call_rt(C, RT_OBJ_STR);
        else                         nc_call_rt(C, RT_I2S);
        return;
    }
    if (from == TYPE_NULL) {
        if (want == TYPE_FLOAT)  { e_mov_r_imm64(T, RAX, NULL_F64); return; }
        if (want == TYPE_STRING) { nc_load_cstr(C, RAX, "null"); return; }
        return;
    }
    if ((from == TYPE_GENERIC || want == TYPE_GENERIC) && want != TYPE_FLOAT)
        return;
    if (from == TYPE_ARRAY || want == TYPE_ARRAY) {
        nc_fail(C, "an array cannot be used as a number here (line %d)",
                src ? src->line : 0);
        return;
    }
    if (from == TYPE_STRING) {
        if (want == TYPE_INT) {
            e_mov_r_r(T, RDI, RAX);
            nc_call_rt(C, RT_STRTOL);
            return;
        }
        if (want == TYPE_FLOAT) {
            e_mov_r_r(T, RDI, RAX);
            nc_call_rt(C, RT_STRTOD);
            return;
        }
        nc_fail(C, "cannot convert a string to a number at line %d",
                src ? src->line : 0);
        return;
    }
    nc_fail(C, "unsupported conversion at line %d", src ? src->line : 0);
}

/* Bind a value expression with D3 reference semantics: arrays and objects
   share references across bindings and function calls cleanly. */
static void gen_bind(ASTNode *n, DataType want) {
    gen_as(n, want);
}

static void gen_as(ASTNode *n, DataType want) {
    DataType have = ty(n);
    if (expr_is_null_literal(n)) {
        DataType cw = concrete(want);
        if (cw == TYPE_FLOAT)  e_mov_r_imm64(T, RAX, NULL_F64);
        else if (cw == TYPE_STRING) nc_load_cstr(C, RAX, "null");
        else e_xor_r_r(T, RAX, RAX);
        return;
    }
    if (concrete(want) == TYPE_STRING && is_unresolved_obj_read(n)) {
        gen_obj_base_and_key(n);
        nc_call_rt(C, RT_OBJ_GETS);
        return;
    }
    gen_expr(n);
    convert(have, want, n);
}

/* Evaluate `v` converted to `target_t`, returning value in RAX and runtime VK_* in RDX. */
static void gen_expr_with_vk(ASTNode *v, DataType target_t) {
    if (v && expr_is_null_literal(v)) {
        if (concrete(target_t) == TYPE_FLOAT) e_mov_r_imm64(T, RAX, NULL_F64);
        else e_xor_r_r(T, RAX, RAX);
        e_mov_r_imm64(T, RDX, VK_NULL);
        return;
    }
    if (is_unresolved_obj_read(v)) {
        gen_obj_base_and_key(v);
        e_push(T, RDI); e_push(T, RSI);
        nc_call_rt(C, RT_OBJ_GET_KIND);
        e_pop(T, RSI); e_pop(T, RDI);
        e_push(T, RAX);
        nc_call_rt(C, RT_OBJ_GET);
        e_pop(T, RDX);
        return;
    }
    DataType eff = (target_t != TYPE_UNKNOWN && target_t != TYPE_AUTO && target_t != TYPE_GENERIC)
                       ? target_t : ty(v);
    gen_as(v, eff);
    e_mov_r_imm64(T, RDX, (uint64_t)vk_from_type(eff));
}

/* ----------------------------------------------------------------
   Literals
   ---------------------------------------------------------------- */

static void gen_literal(ASTNode *n) {
    const char *v = n->value ? n->value : "0";
    DataType t = ty(n);

    if (t == TYPE_STRING) { nc_load_cstr(C, RAX, v); return; }
    if (expr_is_null_literal(n)) { e_xor_r_r(T, RAX, RAX); return; }
    if (!strcmp(v, "true"))  { e_mov_r_imm(T, RAX, 1); return; }
    if (!strcmp(v, "false")) { e_xor_r_r(T, RAX, RAX); return; }

    if (t == TYPE_FLOAT) {
        double d = strtod(v, NULL);
        uint64_t bits;
        memcpy(&bits, &d, 8);
        e_mov_r_imm(T, RAX, bits);
        return;
    }
    e_mov_r_imm(T, RAX, (uint64_t)sub_parse_int_literal(v));
}

/* ---------------- Pure int constant folding & simple-operand helpers ---------------- */

static int try_const_int(ASTNode *n, int64_t *out) {
    if (!n) return 0;
    if (n->type == AST_LITERAL) {
        const char *v = n->value ? n->value : "0";
        DataType t = ty(n);
        if (t == TYPE_STRING || t == TYPE_FLOAT || expr_is_null_literal(n)) return 0;
        if (!strcmp(v, "true"))  { *out = 1; return 1; }
        if (!strcmp(v, "false")) { *out = 0; return 1; }
        *out = sub_parse_int_literal(v);
        return 1;
    }
    if (n->type == AST_UNARY_EXPR) {
        const char *op = n->value ? n->value : "-";
        ASTNode *v = n->right ? n->right : n->left;
        int64_t x;
        if (!try_const_int(v, &x)) return 0;
        if (!strcmp(op, "+")) { *out = x; return 1; }
        if (!strcmp(op, "-")) { *out = (int64_t)(-(uint64_t)x); return 1; }
        if (!strcmp(op, "~")) { *out = ~x; return 1; }
        return 0;
    }
    if (n->type == AST_BINARY_EXPR && n->value) {
        int64_t a, b;
        if (!try_const_int(n->left, &a) || !try_const_int(n->right, &b)) return 0;
        const char *op = n->value;
        if (!strcmp(op, "+")) { *out = (int64_t)((uint64_t)a + (uint64_t)b); return 1; }
        if (!strcmp(op, "-")) { *out = (int64_t)((uint64_t)a - (uint64_t)b); return 1; }
        if (!strcmp(op, "*")) { *out = (int64_t)((uint64_t)a * (uint64_t)b); return 1; }
        if (!strcmp(op, "&")) { *out = a & b; return 1; }
        if (!strcmp(op, "|")) { *out = a | b; return 1; }
        if (!strcmp(op, "^")) { *out = a ^ b; return 1; }
        if (!strcmp(op, "<<") && b >= 0 && b < 64) { *out = (int64_t)((uint64_t)a << (uint64_t)b); return 1; }
        if (!strcmp(op, ">>") && b >= 0 && b < 64) { *out = a >> b; return 1; }
        return 0;
    }
    return 0;
}

static int fits_i32(int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; }

static Local *simple_int_local(ASTNode *n) {
    if (!n || n->type != AST_IDENTIFIER) return NULL;
    Local *l = loc_find(n->value);
    if (!l) return NULL;
    DataType ct = concrete(l->type);
    if (ct == TYPE_INT || ct == TYPE_BOOL) return l;
    return NULL;
}

static int ctz64_pow2(int64_t v) {
    if (v <= 0 || (v & (v - 1)) != 0) return -1;
    int s = 0;
    uint64_t u = (uint64_t)v;
    while ((u & 1ULL) == 0) { u >>= 1; s++; }
    return s;
}

/* ----------------------------------------------------------------
   Conditions
   ---------------------------------------------------------------- */

static void gen_truth(ASTNode *n) {
    if (is_unresolved_obj_read(n)) {
        gen_obj_base_and_key(n);
        e_push(T, RDI); e_push(T, RSI);
        nc_call_rt(C, RT_OBJ_GET_KIND);
        e_pop(T, RSI); e_pop(T, RDI);
        e_push(T, RAX);                      /* kind */
        nc_call_rt(C, RT_OBJ_GET);           /* val in RAX */
        e_pop(T, RCX);                       /* kind in RCX */

        e_cmp_r_imm(T, RCX, VK_NULL);
        size_t is_null = e_jcc(T, CC_E);
        e_cmp_r_imm(T, RCX, VK_STRING);
        size_t is_str = e_jcc(T, CC_E);
        e_cmp_r_imm(T, RCX, VK_ARRAY);
        size_t is_arr = e_jcc(T, CC_E);
        e_cmp_r_imm(T, RCX, VK_OBJECT);
        size_t is_obj = e_jcc(T, CC_E);

        /* int/bool/float raw non-zero check */
        e_test_r_r(T, RAX, RAX);
        e_setcc(T, CC_NE, RAX);
        e_movzx_r_r8(T, RAX, RAX);
        size_t done_p = e_jmp(T);

        here(is_str);
        e_test_r_r(T, RAX, RAX);
        size_t sn = e_jcc(T, CC_E);
        e_movzx_r_mem8(T, RAX, RAX, 0);
        e_test_r_r(T, RAX, RAX);
        e_setcc(T, CC_NE, RAX);
        e_movzx_r_r8(T, RAX, RAX);
        size_t done_s = e_jmp(T);

        here(is_arr);
        e_test_r_r(T, RAX, RAX);
        size_t an = e_jcc(T, CC_E);
        e_mov_r_mem(T, RAX, RAX, ARR_COUNT);
        e_test_r_r(T, RAX, RAX);
        e_setcc(T, CC_NE, RAX);
        e_movzx_r_r8(T, RAX, RAX);
        size_t done_a = e_jmp(T);

        here(is_obj);
        e_test_r_r(T, RAX, RAX);
        size_t on = e_jcc(T, CC_E);
        e_mov_r_mem(T, RAX, RAX, OBJ_COUNT);
        e_test_r_r(T, RAX, RAX);
        e_setcc(T, CC_NE, RAX);
        e_movzx_r_r8(T, RAX, RAX);
        size_t done_o = e_jmp(T);

        here(is_null); here(sn); here(an); here(on);
        e_xor_r_r(T, RAX, RAX);
        here(done_p); here(done_s); here(done_a); here(done_o);
        return;
    }

    DataType t = concrete(ty(n));
    gen_expr(n);
    if (t == TYPE_INT || t == TYPE_BOOL) {
        e_test_r_r(T, RAX, RAX);
        e_setcc(T, CC_NE, RAX);
        e_movzx_r_r8(T, RAX, RAX);
    } else if (t == TYPE_FLOAT) {
        e_movq_x_r(T, XMM0, RAX);
        e_xorpd(T, XMM1, XMM1);
        e_ucomisd(T, XMM0, XMM1);
        e_setcc(T, CC_NE, RAX);
        e_setcc(T, CC_P, RCX);
        e_or_r_r(T, RAX, RCX);
        e_movzx_r_r8(T, RAX, RAX);
    } else if (t == TYPE_ARRAY) {
        e_test_r_r(T, RAX, RAX);
        size_t az = e_jcc(T, CC_E);
        e_mov_r_mem(T, RAX, RAX, ARR_COUNT);
        here(az);
        e_test_r_r(T, RAX, RAX);
        e_setcc(T, CC_NE, RAX);
        e_movzx_r_r8(T, RAX, RAX);
    } else if (t == TYPE_OBJECT) {
        e_test_r_r(T, RAX, RAX);
        size_t oz = e_jcc(T, CC_E);
        e_mov_r_mem(T, RAX, RAX, OBJ_COUNT);
        here(oz);
        e_test_r_r(T, RAX, RAX);
        e_setcc(T, CC_NE, RAX);
        e_movzx_r_r8(T, RAX, RAX);
    } else {
        e_test_r_r(T, RAX, RAX);
        size_t empty = e_jcc(T, CC_E);
        e_movzx_r_mem8(T, RAX, RAX, 0);
        here(empty);
        e_test_r_r(T, RAX, RAX);
        e_setcc(T, CC_NE, RAX);
        e_movzx_r_r8(T, RAX, RAX);
    }
}

static int cmp_cc(const char *op, int is_float) {
    /* ucomisd sets the flags as if the comparison were unsigned, so the
       float forms use the below/above conditions rather than less/greater. */
    if (!strcmp(op, "==")) return CC_E;
    if (!strcmp(op, "!=")) return CC_NE;
    if (!strcmp(op, "<"))  return is_float ? CC_B  : CC_L;
    if (!strcmp(op, ">"))  return is_float ? CC_A  : CC_G;
    if (!strcmp(op, "<=")) return is_float ? CC_BE : CC_LE;
    return is_float ? CC_AE : CC_GE;
}

/* Emit a conditional branch taken when `n` is truthy (`jump_if_true=1`) or
   falsy (`jump_if_true=0`). Fuses integer comparisons directly into CMP+Jcc. */
static size_t gen_jump_cond(ASTNode *n, int jump_if_true) {
    if (n && n->type == AST_BINARY_EXPR && n->value && is_cmp_op(n->value) &&
        !expr_is_null_literal(n->left) && !expr_is_null_literal(n->right)) {
        DataType lt = ty(n->left), rt = ty(n->right);
        if (lt != TYPE_STRING && rt != TYPE_STRING) {
            DataType common = num_merge(concrete(lt), concrete(rt));
            if (common != TYPE_FLOAT) {
                int cc = cmp_cc(n->value, 0);
                if (!jump_if_true) cc ^= 1;
                Local *ll = simple_int_local(n->left);
                Local *rl = simple_int_local(n->right);
                int64_t rimm = 0;
                int has_rimm = try_const_int(n->right, &rimm) && fits_i32(rimm);

                if (ll && ll->reg >= 0 && has_rimm) {
                    e_cmp_r_imm(T, ll->reg, (int32_t)rimm);
                    return e_jcc(T, cc);
                }
                if (ll && ll->reg >= 0 && rl && rl->reg >= 0) {
                    e_cmp_r_r(T, ll->reg, rl->reg);
                    return e_jcc(T, cc);
                }
                if (ll && ll->reg >= 0 && rl) {
                    var_load(RCX, rl);
                    e_cmp_r_r(T, ll->reg, RCX);
                    return e_jcc(T, cc);
                }
                gen_as(n->left, common);
                if (has_rimm) {
                    e_cmp_r_imm(T, RAX, (int32_t)rimm);
                    return e_jcc(T, cc);
                }
                if (rl && rl->reg >= 0) {
                    e_cmp_r_r(T, RAX, rl->reg);
                    return e_jcc(T, cc);
                }
                if (rl) {
                    var_load(RCX, rl);
                    e_cmp_r_r(T, RAX, RCX);
                    return e_jcc(T, cc);
                }
                e_push(T, RAX);
                gen_as(n->right, common);
                e_mov_r_r(T, RCX, RAX);
                e_pop(T, RAX);
                e_cmp_r_r(T, RAX, RCX);
                return e_jcc(T, cc);
            }
        }
    }
    gen_truth(n);
    e_test_r_r(T, RAX, RAX);
    return e_jcc(T, jump_if_true ? CC_NE : CC_E);
}

/* Emit a jump taken when `n` is false; returns the site to patch. */
static size_t gen_jump_if_false(ASTNode *n) {
    return gen_jump_cond(n, 0);
}

/* ----------------------------------------------------------------
   Binary operators
   ---------------------------------------------------------------- */

/* `x == null` / `x != null`. For a float that means testing for the NaN
   sentinel; for anything else, testing against zero. */
static int gen_null_compare(ASTNode *n) {
    const char *op = n->value;
    if (!op || (strcmp(op, "==") && strcmp(op, "!="))) return 0;

    ASTNode *val = NULL;
    if (expr_is_null_literal(n->right))      val = n->left;
    else if (expr_is_null_literal(n->left))  val = n->right;
    else return 0;

    int eq = !strcmp(op, "==");
    if (is_obj_slot_expr(val)) {
        gen_obj_base_and_key(val);
        e_push(T, RDI); e_push(T, RSI);
        nc_call_rt(C, RT_OBJ_GET_KIND);
        e_pop(T, RSI); e_pop(T, RDI);
        e_push(T, RAX);
        nc_call_rt(C, RT_OBJ_GET);
        e_pop(T, RCX);                       /* kind */
        e_cmp_r_imm(T, RCX, VK_NULL);
        size_t is_null = e_jcc(T, CC_E);
        e_cmp_r_imm(T, RCX, VK_STRING);
        size_t chk_ptr1 = e_jcc(T, CC_E);
        e_cmp_r_imm(T, RCX, VK_ARRAY);
        size_t chk_ptr2 = e_jcc(T, CC_E);
        e_cmp_r_imm(T, RCX, VK_OBJECT);
        size_t chk_ptr3 = e_jcc(T, CC_E);
        /* VK_INT / VK_BOOL / VK_FLOAT (unless NaN, treat int/bool 0 != null) */
        e_mov_r_imm64(T, RAX, eq ? 0 : 1);
        size_t done1 = e_jmp(T);
        here(chk_ptr1); here(chk_ptr2); here(chk_ptr3);
        e_test_r_r(T, RAX, RAX);
        e_setcc(T, eq ? CC_E : CC_NE, RAX);
        e_movzx_r_r8(T, RAX, RAX);
        size_t done2 = e_jmp(T);
        here(is_null);
        e_mov_r_imm64(T, RAX, eq ? 1 : 0);
        here(done1); here(done2);
        return 1;
    }

    DataType vt = concrete(ty(val));
    gen_expr(val);
    if (vt == TYPE_FLOAT) {
        e_movq_x_r(T, XMM0, RAX);
        e_ucomisd(T, XMM0, XMM0);        /* only NaN is unordered with itself */
        e_setcc(T, eq ? CC_P : CC_NP, RAX);
    } else {
        e_test_r_r(T, RAX, RAX);
        e_setcc(T, eq ? CC_E : CC_NE, RAX);
    }
    e_movzx_r_r8(T, RAX, RAX);
    return 1;
}

static void gen_logic(ASTNode *n) {
    int is_and = (!strcmp(n->value, "&&") || !strcmp(n->value, "and"));
    gen_truth(n->left);
    e_test_r_r(T, RAX, RAX);
    size_t shortcut = e_jcc(T, is_and ? CC_E : CC_NE);
    gen_truth(n->right);
    size_t done = e_jmp(T);
    here(shortcut);
    e_mov_r_imm64(T, RAX, is_and ? 0 : 1);
    here(done);
}

static void gen_binary(ASTNode *n) {
    const char *op = n->value ? n->value : "+";

    if (is_logic_op(op))    { gen_logic(n); return; }
    if (gen_null_compare(n)) return;

    DataType lt = ty(n->left), rt = ty(n->right);

    /* String concatenation and string comparison */
    if (lt == TYPE_STRING || rt == TYPE_STRING) {
        if (!strcmp(op, "+")) {
            gen_as(n->left, TYPE_STRING);
            e_push(T, RAX);
            gen_as(n->right, TYPE_STRING);
            e_mov_r_r(T, RSI, RAX);
            e_pop(T, RDI);
            nc_call_rt(C, RT_CONCAT);
            return;
        }
        if (is_cmp_op(op)) {
            int l_unres = is_unresolved_obj_read(n->left);
            int r_unres = is_unresolved_obj_read(n->right);
            if ((!strcmp(op, "==") || !strcmp(op, "!=")) && (l_unres ^ r_unres)) {
                ASTNode *slot_node = l_unres ? n->left : n->right;
                ASTNode *str_node  = l_unres ? n->right : n->left;
                gen_as(str_node, TYPE_STRING);
                e_push(T, RAX);
                gen_obj_base_and_key(slot_node);
                e_push(T, RDI); e_push(T, RSI);
                nc_call_rt(C, RT_OBJ_GET_KIND);
                e_pop(T, RSI); e_pop(T, RDI);
                e_push(T, RAX);
                nc_call_rt(C, RT_OBJ_GET);
                e_pop(T, RCX);               /* kind */
                e_pop(T, RSI);               /* other string */
                e_cmp_r_imm(T, RCX, VK_STRING);
                size_t not_str = e_jcc(T, CC_NE);
                e_mov_r_r(T, RDI, RAX);
                nc_call_rt(C, RT_STRCMP);
                e_cmp_r_imm(T, RAX, 0);
                e_setcc(T, cmp_cc(op, 0), RAX);
                e_movzx_r_r8(T, RAX, RAX);
                size_t done = e_jmp(T);
                here(not_str);
                e_mov_r_imm64(T, RAX, !strcmp(op, "!=") ? 1 : 0);
                here(done);
                return;
            }
            gen_as(n->left, TYPE_STRING);
            e_push(T, RAX);
            gen_as(n->right, TYPE_STRING);
            e_mov_r_r(T, RSI, RAX);
            e_pop(T, RDI);
            nc_call_rt(C, RT_STRCMP);
            e_cmp_r_imm(T, RAX, 0);
            e_setcc(T, cmp_cc(op, 0), RAX);
            e_movzx_r_r8(T, RAX, RAX);
            return;
        }
        nc_fail(C, "operator '%s' is not defined for strings (line %d)",
                op, n->line);
        return;
    }

    if (!strcmp(op, "&") || !strcmp(op, "|") || !strcmp(op, "^") ||
        !strcmp(op, "<<") || !strcmp(op, ">>")) {
        int64_t folded;
        if (try_const_int(n, &folded)) {
            e_mov_r_imm(T, RAX, (uint64_t)folded);
            return;
        }
        int64_t rimm = 0;
        int has_rimm = try_const_int(n->right, &rimm);
        Local *rl = simple_int_local(n->right);
        gen_as(n->left, TYPE_INT);
        if (has_rimm && (!strcmp(op, "<<") || !strcmp(op, ">>")) && rimm >= 0 && rimm < 64) {
            if (rimm > 0) {
                if (!strcmp(op, "<<")) e_shl_r_imm8(T, RAX, (uint8_t)rimm);
                else                   e_sar_r_imm8(T, RAX, (uint8_t)rimm);
            }
            return;
        }
        if (has_rimm && fits_i32(rimm) && (!strcmp(op, "&") || !strcmp(op, "|") || !strcmp(op, "^"))) {
            if (!strcmp(op, "&"))      e_and_r_imm(T, RAX, (int32_t)rimm);
            else if (!strcmp(op, "|")) e_or_r_imm(T, RAX, (int32_t)rimm);
            else                       e_xor_r_imm(T, RAX, (int32_t)rimm);
            return;
        }
        if (rl && (!strcmp(op, "&") || !strcmp(op, "|") || !strcmp(op, "^"))) {
            int rhs_r = rl->reg >= 0 ? rl->reg : RCX;
            if (rl->reg < 0) var_load(RCX, rl);
            if (!strcmp(op, "&"))      e_and_r_r(T, RAX, rhs_r);
            else if (!strcmp(op, "|")) e_or_r_r(T, RAX, rhs_r);
            else                       e_xor_r_r(T, RAX, rhs_r);
            return;
        }
        e_push(T, RAX);
        gen_as(n->right, TYPE_INT);
        e_mov_r_r(T, RCX, RAX);
        e_pop(T, RAX);
        if (!strcmp(op, "&"))      e_and_r_r(T, RAX, RCX);
        else if (!strcmp(op, "|")) e_or_r_r(T, RAX, RCX);
        else if (!strcmp(op, "^")) e_xor_r_r(T, RAX, RCX);
        else {
            e_cmp_r_imm(T, RCX, 64);
            size_t ok = e_jcc(T, CC_B);
            nc_load_cstr(C, RDI, "shift count out of range [0, 64)");
            nc_call_rt(C, RT_DIE);
            here(ok);
            if (!strcmp(op, "<<")) e_shl_r_cl(T, RAX);
            else                   e_sar_r_cl(T, RAX);
        }
        return;
    }

    /* `**` on two non-negative integers stays integral; everything else
       about it is floating point, which is what the interpreter does. */
    if (!strcmp(op, "**")) {
        int as_int = (concrete(lt) == TYPE_INT && concrete(rt) == TYPE_INT &&
                      !exponent_is_negative(n->right));
        DataType t = as_int ? TYPE_INT : TYPE_FLOAT;
        gen_as(n->left, t);
        e_push(T, RAX);
        gen_as(n->right, as_int ? TYPE_INT : TYPE_FLOAT);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, as_int ? RT_IPOW : RT_FPOW);
        return;
    }

    DataType common = num_merge(concrete(lt), concrete(rt));
    int isf = (common == TYPE_FLOAT);

    /* Fast integer path: constant folding, immediate RHS, and register/local RHS (zero push/pop). */
    if (!isf && (!strcmp(op, "+") || !strcmp(op, "-") || !strcmp(op, "*") || is_cmp_op(op))) {
        int64_t folded;
        if (!is_cmp_op(op) && try_const_int(n, &folded)) {
            e_mov_r_imm(T, RAX, (uint64_t)folded);
            return;
        }
        int64_t rimm = 0;
        int has_rimm = try_const_int(n->right, &rimm) && fits_i32(rimm);
        Local *ll = simple_int_local(n->left);
        Local *rl = simple_int_local(n->right);

        if (!strcmp(op, "+") && ll && ll->reg >= 0 && has_rimm) {
            e_lea_r_mem(T, RAX, ll->reg, (int32_t)rimm);
            return;
        }
        if (!strcmp(op, "-") && ll && ll->reg >= 0 && has_rimm && rimm != INT32_MIN) {
            e_lea_r_mem(T, RAX, ll->reg, -(int32_t)rimm);
            return;
        }
        if (has_rimm || rl) {
            gen_as(n->left, common);
            if (has_rimm) {
                if (!strcmp(op, "+"))      e_add_r_imm(T, RAX, (int32_t)rimm);
                else if (!strcmp(op, "-")) e_sub_r_imm(T, RAX, (int32_t)rimm);
                else if (!strcmp(op, "*")) {
                    int sh = ctz64_pow2(rimm);
                    if (rimm == 0)      e_xor_r_r(T, RAX, RAX);
                    else if (rimm == 1) { /* no-op */ }
                    else if (sh > 0)    e_shl_r_imm8(T, RAX, (uint8_t)sh);
                    else                e_imul_r_r_imm(T, RAX, RAX, (int32_t)rimm);
                } else {
                    e_cmp_r_imm(T, RAX, (int32_t)rimm);
                    e_setcc(T, cmp_cc(op, 0), RAX);
                    e_movzx_r_r8(T, RAX, RAX);
                }
                return;
            }
            int rhs_r = rl->reg >= 0 ? rl->reg : RCX;
            if (rl->reg < 0) var_load(RCX, rl);
            if (!strcmp(op, "+"))      e_add_r_r(T, RAX, rhs_r);
            else if (!strcmp(op, "-")) e_sub_r_r(T, RAX, rhs_r);
            else if (!strcmp(op, "*")) e_imul_r_r(T, RAX, rhs_r);
            else {
                e_cmp_r_r(T, RAX, rhs_r);
                e_setcc(T, cmp_cc(op, 0), RAX);
                e_movzx_r_r8(T, RAX, RAX);
            }
            return;
        }
    }

    gen_as(n->left, common);
    e_push(T, RAX);
    gen_as(n->right, common);
    e_mov_r_r(T, RCX, RAX);
    e_pop(T, RAX);                        /* RAX = left, RCX = right */

    if (is_cmp_op(op)) {
        if (isf) {
            e_movq_x_r(T, XMM0, RAX);
            e_movq_x_r(T, XMM1, RCX);
            e_ucomisd(T, XMM0, XMM1);
        } else {
            e_cmp_r_r(T, RAX, RCX);
        }
        e_setcc(T, cmp_cc(op, isf), RAX);
        e_movzx_r_r8(T, RAX, RAX);
        return;
    }

    if (!strcmp(op, "/")) {
        /* Both forms go through the runtime so that dividing by zero
           reports the interpreter's error rather than trapping (integers)
           or yielding an infinity (floats). */
        e_mov_r_r(T, RDI, RAX);
        e_mov_r_r(T, RSI, RCX);
        nc_call_rt(C, isf ? RT_FDIV : RT_IDIV);
        return;
    }
    if (!strcmp(op, "%")) {
        e_mov_r_r(T, RDI, RAX);
        e_mov_r_r(T, RSI, RCX);
        nc_call_rt(C, isf ? RT_FMOD : RT_IMOD);
        return;
    }

    if (isf) {
        e_movq_x_r(T, XMM0, RAX);
        e_movq_x_r(T, XMM1, RCX);
        if (!strcmp(op, "+"))      e_addsd(T, XMM0, XMM1);
        else if (!strcmp(op, "-")) e_subsd(T, XMM0, XMM1);
        else if (!strcmp(op, "*")) e_mulsd(T, XMM0, XMM1);
        else { nc_fail(C, "operator '%s' is not supported (line %d)", op, n->line); return; }
        e_movq_r_x(T, RAX, XMM0);
        return;
    }

    if (!strcmp(op, "+"))      e_add_r_r(T, RAX, RCX);
    else if (!strcmp(op, "-")) e_sub_r_r(T, RAX, RCX);
    else if (!strcmp(op, "*")) e_imul_r_r(T, RAX, RCX);
    else nc_fail(C, "operator '%s' is not supported (line %d)", op, n->line);
}

/* ----------------------------------------------------------------
   Unary operators
   ---------------------------------------------------------------- */

static void gen_add_one(DataType t, int is_dec) {
    if (t == TYPE_FLOAT) {
        e_mov_r_imm64(T, RCX, 0x3FF0000000000000ULL); /* 1.0 */
        e_movq_x_r(T, XMM1, RCX);
        e_movq_x_r(T, XMM0, RAX);
        if (is_dec) e_subsd(T, XMM0, XMM1);
        else        e_addsd(T, XMM0, XMM1);
        e_movq_r_x(T, RAX, XMM0);
    } else {
        if (is_dec) e_sub_r_imm(T, RAX, 1);
        else        e_add_r_imm(T, RAX, 1);
    }
}

static void gen_incdec(ASTNode *n) {
    int is_dec = (n->value && n->value[0] == '-');
    int is_post = (n->left != NULL && n->right == NULL);
    ASTNode *target = is_post ? n->left : n->right;
    if (!target) { fail_unsupported(n, "expression"); return; }

    if (target->type == AST_IDENTIFIER) {
        Local *l = loc_find(target->value);
        if (!l) {
            nc_fail(C, "'%s' is used before assignment (line %d)",
                    target->value ? target->value : "?", n->line);
            return;
        }
        if (l->reg >= 0 && concrete(l->type) != TYPE_FLOAT) {
            if (is_post) {
                e_mov_r_r(T, RAX, l->reg);
                if (is_dec) e_sub_r_imm(T, l->reg, 1);
                else        e_add_r_imm(T, l->reg, 1);
            } else {
                if (is_dec) e_sub_r_imm(T, l->reg, 1);
                else        e_add_r_imm(T, l->reg, 1);
                e_mov_r_r(T, RAX, l->reg);
            }
            return;
        }
        var_load(RAX, l);
        if (is_post) e_push(T, RAX);
        gen_add_one(l->type, is_dec);
        var_store(l, RAX);
        if (is_post) e_pop(T, RAX);
        return;
    }
    if (target->type == AST_ARRAY_ACCESS && infer_expr_type(target->left) != TYPE_OBJECT) {
        DataType elem = elem_type_of(target->left);
        gen_expr(target->left);
        e_push(T, RAX);                      /* arr */
        gen_as(target->right, TYPE_INT);
        e_push(T, RAX);                      /* idx */
        e_mov_r_mem(T, RDI, RSP, 8);
        e_mov_r_mem(T, RSI, RSP, 0);
        nc_call_rt(C, RT_ARR_GET);
        if (is_post) e_push(T, RAX);         /* old val */
        gen_add_one(elem, is_dec);
        if (!is_post) e_push(T, RAX);        /* new val */
        e_mov_r_r(T, RDX, RAX);
        e_mov_r_mem(T, RDI, RSP, 16);
        e_mov_r_mem(T, RSI, RSP, 8);
        e_mov_r_imm64(T, RCX, (uint64_t)vk_from_type(elem));
        nc_call_rt(C, RT_ARR_SET);
        e_pop(T, RAX);
        e_add_r_imm(T, RSP, 16);
        return;
    }
    if (is_obj_slot_expr(target)) {
        DataType vt = ty(target);
        gen_obj_base_and_key(target);
        e_push(T, RDI); e_push(T, RSI);
        nc_call_rt(C, RT_OBJ_GET);
        if (is_post) e_push(T, RAX);
        gen_add_one(vt, is_dec);
        if (!is_post) e_push(T, RAX);
        e_mov_r_r(T, RDX, RAX);
        e_mov_r_mem(T, RDI, RSP, 16);
        e_mov_r_mem(T, RSI, RSP, 8);
        e_mov_r_imm64(T, RCX, (uint64_t)vk_from_type(vt));
        nc_call_rt(C, RT_OBJ_SET);
        e_pop(T, RAX);
        e_add_r_imm(T, RSP, 16);
        return;
    }
    nc_fail(C, "increment/decrement target is not assignable (line %d)", n->line);
}

static void gen_unary(ASTNode *n) {
    ASTNode *v = n->right ? n->right : n->left;
    const char *op = n->value ? n->value : "-";

    if (!strcmp(op, "++") || !strcmp(op, "--")) {
        gen_incdec(n);
        return;
    }
    if (!strcmp(op, "!") || !strcmp(op, "not")) {
        gen_truth(v);
        e_xor_r_r(T, RCX, RCX);
        e_cmp_r_imm(T, RAX, 0);
        e_setcc(T, CC_E, RAX);
        e_movzx_r_r8(T, RAX, RAX);
        return;
    }
    if (!strcmp(op, "~")) {
        gen_as(v, TYPE_INT);
        e_not_r(T, RAX);
        return;
    }
    if (!strcmp(op, "+")) { gen_expr(v); return; }
    if (strcmp(op, "-") != 0) {
        nc_fail(C, "unary '%s' is not supported by the native backend (line %d)",
                op, n->line);
        return;
    }

    DataType t = concrete(ty(v));
    gen_expr(v);
    if (t == TYPE_FLOAT) {
        /* flipping the sign bit also negates zero and NaN correctly */
        e_mov_r_imm64(T, RCX, 0x8000000000000000ULL);
        e_xor_r_r(T, RAX, RCX);
    } else {
        e_neg_r(T, RAX);
    }
}

/* ----------------------------------------------------------------
   Calls
   ---------------------------------------------------------------- */

static const int ARG_REGS[6] = { RDI, RSI, RDX, RCX, R8, R9 };

static int fn_param_idx(ASTNode *decl, ASTNode *id) {
    if (!decl || !id || id->type != AST_IDENTIFIER || !id->value) return -1;
    for (int i = 0; i < decl->child_count; i++) {
        ASTNode *p = decl->children[i];
        if (p && p->value && strcmp(p->value, id->value) == 0) return i;
    }
    return -1;
}

static int try_inline_leaf_call(ASTNode *n, ASTNode *decl) {
    static int inline_depth = 0;
    if (inline_depth >= 2 || !decl || !decl->body) return 0;
    int argc = n->child_count;
    if (argc != decl->child_count || argc < 1 || argc > 2) return 0;
    if (concrete(decl->data_type) != TYPE_INT) return 0;
    for (int i = 0; i < argc; i++) {
        DataType pt = decl->children[i] ? decl->children[i]->data_type : TYPE_UNKNOWN;
        if (pt == TYPE_FLOAT || pt == TYPE_STRING || pt == TYPE_ARRAY || pt == TYPE_OBJECT)
            return 0;
        DataType at = concrete(ty(n->children[i]));
        if (at != TYPE_INT && at != TYPE_BOOL) return 0;
    }
    ASTNode *stmt = block_first(decl->body);
    if (!stmt || stmt->type != AST_RETURN_STMT || stmt->next != NULL) return 0;
    ASTNode *re = stmt->right ? stmt->right : (stmt->left ? stmt->left : stmt->body);
    if (!re) return 0;

    /* Pattern 1: fn identity(x) { return x } */
    if (argc == 1 && fn_param_idx(decl, re) == 0) {
        inline_depth++;
        gen_as(n->children[0], TYPE_INT);
        inline_depth--;
        return 1;
    }
    /* Pattern 2: fn op(a, b) { return a <int_op> b } (preserving left-to-right arg eval) */
    if (re->type == AST_BINARY_EXPR && re->value &&
        (!strcmp(re->value, "+") || !strcmp(re->value, "-") || !strcmp(re->value, "*") ||
         !strcmp(re->value, "&") || !strcmp(re->value, "|") || !strcmp(re->value, "^") ||
         is_cmp_op(re->value))) {
        int lp = fn_param_idx(decl, re->left);
        int rp = fn_param_idx(decl, re->right);
        if (argc == 2 && lp == 0 && rp == 1) {
            ASTNode synth;
            memset(&synth, 0, sizeof(synth));
            synth.type = AST_BINARY_EXPR;
            synth.value = re->value;
            synth.left = n->children[0];
            synth.right = n->children[1];
            synth.data_type = TYPE_INT;
            synth.line = n->line;
            inline_depth++;
            gen_binary(&synth);
            inline_depth--;
            return 1;
        }
        int64_t cval;
        if (argc == 1 && lp == 0 && try_const_int(re->right, &cval)) {
            ASTNode synth;
            memset(&synth, 0, sizeof(synth));
            synth.type = AST_BINARY_EXPR;
            synth.value = re->value;
            synth.left = n->children[0];
            synth.right = re->right;
            synth.data_type = TYPE_INT;
            synth.line = n->line;
            inline_depth++;
            gen_binary(&synth);
            inline_depth--;
            return 1;
        }
    }
    return 0;
}

/* Check whether an argument expression can be loaded straight into ARG_REGS[i]
   without clobbering earlier ARG_REGS[0..i-1] (uses at most R11 for globals). */
static int arg_is_direct(ASTNode *arg, DataType want_t) {
    if (!arg) return 0;
    DataType cw = concrete(want_t);
    DataType at = concrete(ty(arg));
    if (cw == TYPE_STRING || cw == TYPE_FLOAT) return 0;
    if (at != TYPE_INT && at != TYPE_BOOL && at != cw) return 0;
    int64_t imm;
    if (try_const_int(arg, &imm)) return 1;
    if (arg->type == AST_IDENTIFIER) {
        Local *l = loc_find(arg->value);
        return l != NULL && concrete(l->type) == cw;
    }
    if (arg->type == AST_BINARY_EXPR && arg->value &&
        (!strcmp(arg->value, "+") || !strcmp(arg->value, "-")) && cw == TYPE_INT) {
        Local *ll = simple_int_local(arg->left);
        if (ll && ll->reg >= 0 && try_const_int(arg->right, &imm) &&
            fits_i32(imm) && imm != INT32_MIN)
            return 1;
    }
    return 0;
}

static void emit_direct_arg(int dst_reg, ASTNode *arg) {
    int64_t imm;
    if (try_const_int(arg, &imm)) {
        e_mov_r_imm(T, dst_reg, (uint64_t)imm);
        return;
    }
    if (arg->type == AST_IDENTIFIER) {
        Local *l = loc_find(arg->value);
        var_load(dst_reg, l);
        return;
    }
    Local *ll = simple_int_local(arg->left);
    try_const_int(arg->right, &imm);
    int32_t d = (!strcmp(arg->value, "-")) ? -(int32_t)imm : (int32_t)imm;
    e_lea_r_mem(T, dst_reg, ll->reg, d);
}

static void gen_user_call(ASTNode *n, ASTNode *decl) {
    if (try_inline_leaf_call(n, decl)) return;

    int argc = n->child_count;
    if (argc > decl->child_count) argc = decl->child_count;

    if (argc <= 6) {
        int all_direct = 1;
        for (int i = 0; i < argc; i++) {
            DataType pt = decl->children[i]->data_type;
            if (!arg_is_direct(n->children[i], pt)) { all_direct = 0; break; }
        }
        if (all_direct) {
            for (int i = 0; i < argc; i++)
                emit_direct_arg(ARG_REGS[i], n->children[i]);
            nc_call_fn(C, n->value);
            return;
        }
        for (int i = 0; i < argc; i++) {
            DataType pt = decl->children[i]->data_type;
            gen_bind(n->children[i], concrete(pt));
            e_push(T, RAX);
        }
        for (int i = argc - 1; i >= 0; i--) e_pop(T, ARG_REGS[i]);
        nc_call_fn(C, n->value);
        return;
    }

    int extra_bytes = ((argc - 6) * 8 + 15) & ~15;
    int save_bytes = 48; /* 6 * 8, 16-byte aligned */
    e_sub_r_imm(T, RSP, save_bytes + extra_bytes);
    for (int i = 0; i < argc; i++) {
        DataType pt = decl->children[i]->data_type;
        gen_bind(n->children[i], concrete(pt));
        int32_t off = (i < 6) ? (8 * i) : (save_bytes + 8 * (i - 6));
        e_mov_mem_r(T, RSP, off, RAX);
    }
    for (int i = 0; i < 6; i++)
        e_mov_r_mem(T, ARG_REGS[i], RSP, 8 * i);
    e_add_r_imm(T, RSP, save_bytes);
    nc_call_fn(C, n->value);
    e_add_r_imm(T, RSP, extra_bytes);
}

/* print/show/println and eprint/eprintln write to stdout or stderr. */
static void gen_print_fd(ASTNode *n, int one_line, int to_stderr) {
    RtId wr  = to_stderr ? RT_EWRITE : RT_WRITE;
    RtId ps  = to_stderr ? RT_EPUTS  : RT_PUTS;
    RtId psn = to_stderr ? RT_EPUTSN : RT_PUTSN;
    for (int i = 0; i < n->child_count; i++) {
        if (one_line && i > 0) {
            nc_load_cstr(C, RDI, " ");
            e_mov_r_imm64(T, RSI, 1);
            nc_call_rt(C, wr);
        }
        gen_as(n->children[i], TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, one_line ? psn : ps);
    }
    if (one_line) {
        nc_load_cstr(C, RDI, "\n");
        e_mov_r_imm64(T, RSI, 1);
        nc_call_rt(C, wr);
    }
}

static void gen_abs(ASTNode *arg) {
    DataType t = concrete(ty(arg));
    gen_expr(arg);
    if (t == TYPE_FLOAT) {
        e_mov_r_imm64(T, RCX, 0x7FFFFFFFFFFFFFFFULL);
        e_and_r_r(T, RAX, RCX);
    } else {
        /* branchless |x|: the sign mask is added and then xored away */
        e_mov_r_r(T, RCX, RAX);
        e_sar_r_imm8(T, RCX, 63);
        e_xor_r_r(T, RAX, RCX);
        e_sub_r_r(T, RAX, RCX);
    }
}

static void gen_minmax(ASTNode *n, int want_max) {
    DataType t = num_merge(concrete(ty(n->children[0])),
                           concrete(ty(n->children[1])));
    gen_as(n->children[0], t);
    e_push(T, RAX);
    gen_as(n->children[1], t);
    e_mov_r_r(T, RCX, RAX);
    e_pop(T, RAX);
    if (t == TYPE_FLOAT) {
        e_movq_x_r(T, XMM0, RAX);
        e_movq_x_r(T, XMM1, RCX);
        e_ucomisd(T, XMM0, XMM1);
        e_cmovcc_r_r(T, want_max ? CC_B : CC_A, RAX, RCX);
    } else {
        e_cmp_r_r(T, RAX, RCX);
        e_cmovcc_r_r(T, want_max ? CC_L : CC_G, RAX, RCX);
    }
}

/* floor / ceil / round all return an integer, as the interpreter does. */
static void gen_rounding(ASTNode *arg, const char *which) {
    gen_as(arg, TYPE_FLOAT);
    e_movq_x_r(T, XMM0, RAX);
    e_cvttsd2si(T, RAX, XMM0);           /* trunc toward zero */
    e_cvtsi2sd(T, XMM1, RAX);

    if (!strcmp(which, "floor")) {
        /* truncation is already floor for non-negatives; below zero it
           overshoots by one whenever a fraction was dropped */
        e_ucomisd(T, XMM1, XMM0);
        size_t ok = e_jcc(T, CC_BE);
        e_sub_r_imm(T, RAX, 1);
        here(ok);
    } else if (!strcmp(which, "ceil")) {
        e_ucomisd(T, XMM1, XMM0);
        size_t ok = e_jcc(T, CC_AE);
        e_add_r_imm(T, RAX, 1);
        here(ok);
    } else {
        /* round(): half away from zero, like C's round() */
        e_mov_r_imm64(T, RCX, 0x3FE0000000000000ULL);   /* 0.5 */
        e_movq_x_r(T, XMM2, RCX);
        e_mov_r_imm64(T, RCX, 0x8000000000000000ULL);
        e_movq_r_x(T, RDX, XMM0);
        e_and_r_r(T, RDX, RCX);
        e_movq_r_x(T, RCX, XMM2);
        e_or_r_r(T, RCX, RDX);                          /* copysign(0.5, x) */
        e_movq_x_r(T, XMM2, RCX);
        e_addsd(T, XMM0, XMM2);
        e_cvttsd2si(T, RAX, XMM0);
    }
}

static void gen_call(ASTNode *n) {
    const char *fn = n->value;
    if (!fn) { nc_fail(C, "call with no callee (line %d)", n->line); return; }

    if (!strcmp(fn, "print") || !strcmp(fn, "show")) { gen_print_fd(n, 0, 0); return; }
    if (!strcmp(fn, "println"))                      { gen_print_fd(n, 1, 0); return; }
    if (!strcmp(fn, "eprint"))                       { gen_print_fd(n, 0, 1); return; }
    if (!strcmp(fn, "eprintln"))                     { gen_print_fd(n, 1, 1); return; }

    ASTNode *a0 = n->child_count > 0 ? n->children[0] : NULL;

    if (!strcmp(fn, "str") || !strcmp(fn, "to_string")) {
        if (!a0) { nc_load_cstr(C, RAX, ""); return; }
        gen_as(a0, TYPE_STRING); return;
    }
    if (!strcmp(fn, "int"))   { if (a0) gen_as(a0, TYPE_INT);   else e_xor_r_r(T, RAX, RAX); return; }
    if (!strcmp(fn, "float")) { if (a0) gen_as(a0, TYPE_FLOAT); else e_xor_r_r(T, RAX, RAX); return; }

    if (!strcmp(fn, "ord") && a0) {
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_ORD);
        return;
    }
    if (!strcmp(fn, "chr") && a0) {
        gen_as(a0, TYPE_INT);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_CHR);
        return;
    }
    if ((!strcmp(fn, "keys") || !strcmp(fn, "object_keys")) && a0) {
        gen_expr(a0);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_OBJ_KEYS);
        return;
    }
    if (!strcmp(fn, "has_key") && n->child_count >= 2) {
        gen_expr(a0);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_STRING);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_OBJ_HAS);
        return;
    }
    if (!strcmp(fn, "args")) {
        nc_call_rt(C, RT_ARGS);
        return;
    }
    if (!strcmp(fn, "env") && a0) {
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_ENV);
        return;
    }
    if (!strcmp(fn, "exit")) {
        if (a0) gen_as(a0, TYPE_INT);
        else e_xor_r_r(T, RAX, RAX);
        if (C->os == X64_OS_WINDOWS) {
            e_mov_r_r(T, RCX, RAX);
            e_and_r_imm(T, RSP, -16);
            e_sub_r_imm(T, RSP, 32);
            nc_call_win(C, WIN_EXIT_PROCESS);
        } else {
            e_mov_r_r(T, RDI, RAX);
            e_mov_r_imm64(T, RAX, 231);          /* sys_exit_group */
            e_syscall(T);
        }
        return;
    }
    if (!strcmp(fn, "read_file") && a0) {
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_READ_FILE);
        return;
    }
    if ((!strcmp(fn, "write_file") || !strcmp(fn, "append_file")) && n->child_count >= 2) {
        int is_app = (!strcmp(fn, "append_file"));
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_STRING);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        e_mov_r_imm64(T, RDX, (uint64_t)is_app);
        nc_call_rt(C, RT_WRITE_FILE);
        return;
    }
    if (!strcmp(fn, "read_bytes") && a0) {
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_READ_BYTES);
        return;
    }
    if (!strcmp(fn, "write_bytes") && n->child_count >= 2) {
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        gen_expr(n->children[1]);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_WRITE_BYTES);
        return;
    }
    if ((!strcmp(fn, "file_exists") || !strcmp(fn, "is_dir")) && a0) {
        int want_dir = (!strcmp(fn, "is_dir"));
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        e_mov_r_imm64(T, RSI, (uint64_t)want_dir);
        nc_call_rt(C, RT_FILE_EXISTS);
        return;
    }
    if (!strcmp(fn, "mkdir") && a0) {
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_MKDIR);
        return;
    }
    if (!strcmp(fn, "list_dir") && a0) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_LIST_DIR);
        return;
    }
    if (!strcmp(fn, "remove") && a0) {
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_REMOVE);
        return;
    }
    if (!strcmp(fn, "rename") && n->child_count >= 2) {
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_STRING);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_RENAME);
        return;
    }
    if (!strcmp(fn, "chmod") && n->child_count >= 2) {
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_INT);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_CHMOD);
        return;
    }
    if (!strcmp(fn, "exec") && a0) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_EXEC);
        return;
    }
    if (!strcmp(fn, "sha256") && a0) {
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_SHA256);
        return;
    }
    if (!strcmp(fn, "net_fetch") && a0) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        e_xor_r_r(T, RSI, RSI);
        nc_call_rt(C, RT_NET_HTTP);
        return;
    }
    if (!strcmp(fn, "net_post") && n->child_count >= 2) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_STRING);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_NET_HTTP);
        return;
    }
    if (!strcmp(fn, "net_download") && n->child_count >= 2) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_STRING);
        e_push(T, RAX);                  /* [RSP] = path, [RSP+8] = url */
        e_mov_r_mem(T, RDI, RSP, 8);
        e_xor_r_r(T, RSI, RSI);
        nc_call_rt(C, RT_NET_HTTP);      /* RAX = body, RDX = len */
        e_pop(T, RDI);                   /* path */
        e_add_r_imm(T, RSP, 8);          /* pop url */
        e_mov_r_r(T, RSI, RAX);          /* body */
        e_xor_r_r(T, RDX, RDX);          /* append = 0 */
        nc_call_rt(C, RT_WRITE_FILE);    /* returns bytes written */
        return;
    }

    /* ---- TCP Socket, HTTP Server & Time Builtins ---- */
    if (!strcmp(fn, "tcp_listen") && n->child_count >= 2) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_INT);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_TCP_LISTEN);
        return;
    }
    if (!strcmp(fn, "tcp_accept") && a0) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_INT);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_TCP_ACCEPT);
        return;
    }
    if (!strcmp(fn, "tcp_connect") && n->child_count >= 2) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_INT);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_TCP_CONNECT);
        return;
    }
    if (!strcmp(fn, "tcp_read") && a0) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_INT);
        e_push(T, RAX);
        if (n->child_count >= 2) {
            gen_as(n->children[1], TYPE_INT);
            e_mov_r_r(T, RSI, RAX);
        } else {
            e_mov_r_imm64(T, RSI, 65536);
        }
        e_pop(T, RDI);
        nc_call_rt(C, RT_TCP_READ);
        return;
    }
    if (!strcmp(fn, "tcp_write") && n->child_count >= 2) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_INT);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_STRING);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_TCP_WRITE);
        return;
    }
    if (!strcmp(fn, "tcp_close") && a0) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_INT);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_TCP_CLOSE);
        return;
    }
    if (!strcmp(fn, "tcp_peer") && a0) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_INT);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_TCP_PEER);
        return;
    }
    if (!strcmp(fn, "tcp_port") && a0) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_INT);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_TCP_PORT);
        return;
    }
    if (!strcmp(fn, "http_read_request") && a0) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_INT);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_HTTP_READ_REQ);
        return;
    }
    if (!strcmp(fn, "http_send_response") && n->child_count >= 4) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        gen_as(a0, TYPE_INT);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_INT);
        e_push(T, RAX);
        gen_as(n->children[2], TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[3], TYPE_STRING);
        e_mov_r_r(T, RCX, RAX);
        e_pop(T, RDX);
        e_pop(T, RSI);
        e_pop(T, RDI);
        nc_call_rt(C, RT_HTTP_SEND_RESP);
        return;
    }
    if (!strcmp(fn, "http_respond") && n->child_count >= 4) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        int is_str = (ty(n->children[2]) == TYPE_STRING);
        gen_as(a0, TYPE_INT);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_INT);
        e_push(T, RAX);
        if (is_str) gen_as(n->children[2], TYPE_STRING);
        else        gen_expr(n->children[2]);
        e_push(T, RAX);
        gen_as(n->children[3], TYPE_STRING);
        e_mov_r_r(T, RCX, RAX);
        e_pop(T, RDX);
        e_pop(T, RSI);
        e_pop(T, RDI);
        nc_call_rt(C, is_str ? RT_HTTP_SEND_RESP : RT_HTTP_RESPOND);
        return;
    }
    if (!strcmp(fn, "time_ms")) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        nc_call_rt(C, RT_TIME_MS);
        return;
    }
    if (!strcmp(fn, "sleep_ms")) {
        if (C->os == X64_OS_WINDOWS) {
            nc_fail(C, "%s is not yet supported in native Windows PE mode (C backend)", fn);
            return;
        }
        if (a0) gen_as(a0, TYPE_INT);
        else e_xor_r_r(T, RAX, RAX);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_SLEEP_MS);
        e_xor_r_r(T, RAX, RAX);
        return;
    }
    if (!strcmp(fn, "ffi_open") || !strcmp(fn, "ffi_sym") ||
        !strcmp(fn, "ffi_close") || !strcmp(fn, "ffi_error") ||
        !strcmp(fn, "ffi_call") || !strcmp(fn, "ffi_call_int") ||
        !strcmp(fn, "ffi_call_float") || !strcmp(fn, "ffi_call_str") ||
        !strcmp(fn, "ffi_call_void") || !strcmp(fn, "ffi_alloc") ||
        !strcmp(fn, "ffi_free") || !strcmp(fn, "ffi_read_str") ||
        !strcmp(fn, "ffi_write_bytes") ||
        !strcmp(fn, "tls_available") || !strcmp(fn, "tls_version") ||
        !strcmp(fn, "tls_last_error") || !strcmp(fn, "tls_listen") ||
        !strcmp(fn, "tls_accept") || !strcmp(fn, "tls_connect") ||
        !strcmp(fn, "tls_read") || !strcmp(fn, "tls_write") ||
        !strcmp(fn, "tls_close") || !strcmp(fn, "tls_port") ||
        !strcmp(fn, "tls_peer") || !strcmp(fn, "tls_info") ||
        !strcmp(fn, "https_read_request") || !strcmp(fn, "https_send_response") ||
        !strcmp(fn, "https_respond") || !strcmp(fn, "https_request") ||
        !strcmp(fn, "https_download") || !strcmp(fn, "exec_argv") ||
        !strcmp(fn, "sha256_file") || !strcmp(fn, "cwd") ||
        !strcmp(fn, "json_parse") || !strcmp(fn, "json_parse_array") ||
        !strcmp(fn, "json_stringify") || !strcmp(fn, "json_valid") ||
        !strcmp(fn, "json_get_str") ||
        !strcmp(fn, "json_get_int") || !strcmp(fn, "json_get_bool") ||
        !strcmp(fn, "json_get_obj") || !strcmp(fn, "json_get_arr") ||
        !strcmp(fn, "db_sqlite_available") || !strcmp(fn, "db_sqlite_version") ||
        !strcmp(fn, "db_last_error") || !strcmp(fn, "db_open") ||
        !strcmp(fn, "sqlite_open") || !strcmp(fn, "pg_connect") ||
        !strcmp(fn, "db_close") || !strcmp(fn, "db_driver") ||
        !strcmp(fn, "db_exec") || !strcmp(fn, "db_query") ||
        !strcmp(fn, "db_begin") || !strcmp(fn, "db_commit") ||
        !strcmp(fn, "db_rollback")) {
        nc_fail(C, "%s requires dynamic linking (C backend)", fn);
        return;
    }

    if (!strcmp(fn, "len")) {
        DataType at = ty(a0);
        if (at == TYPE_OBJECT || infer_expr_type(a0) == TYPE_OBJECT) {
            gen_expr(a0);
            e_mov_r_r(T, RDI, RAX);
            nc_call_rt(C, RT_OBJ_LEN);
            return;
        }
        at = concrete(at);
        if (at == TYPE_ARRAY) {
            gen_expr(a0);
            e_mov_r_mem(T, RAX, RAX, ARR_COUNT);
            return;
        }
        if (at != TYPE_STRING) {
            nc_fail(C, "len() of a %s is not supported by the native "
                       "backend (line %d)",
                    at == TYPE_FLOAT ? "float" : "number", n->line);
            return;
        }
        gen_expr(a0);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_STRLEN);
        return;
    }

    if ((!strcmp(fn, "push") || !strcmp(fn, "append")) && n->child_count >= 2) {
        if (concrete(ty(a0)) != TYPE_ARRAY) {
            nc_fail(C, "%s() needs an array (line %d)", fn, n->line);
            return;
        }
        Local *al = (a0->type == AST_IDENTIFIER) ? loc_find(a0->value) : NULL;
        if (al && al->reg >= 0) {
            gen_expr_with_vk(n->children[1], elem_type_of(a0));
            e_mov_r_r(T, RDI, al->reg);
            /* Inline non-dynamic capacity fast path; falls back to RT_ARR_PUSH on null/dynamic/growth. */
            e_test_r_r(T, RDI, RDI);
            size_t slow0 = e_jcc(T, CC_E);
            e_mov_r_mem(T, RCX, RDI, ARR_KIND);
            e_cmp_r_imm(T, RCX, AK_DYNAMIC);
            size_t slow1 = e_jcc(T, CC_E);
            e_mov_r_mem(T, RCX, RDI, ARR_COUNT);
            e_mov_r_mem(T, R8, RDI, ARR_CAP);
            e_cmp_r_r(T, RCX, R8);
            size_t slow2 = e_jcc(T, CC_GE);
            e_mov_r_mem(T, R8, RDI, ARR_DATA);
            e_mov_mem_sib8_r(T, R8, RCX, RAX);
            e_add_r_imm(T, RCX, 1);
            e_mov_mem_r(T, RDI, ARR_COUNT, RCX);
            size_t done = e_jmp(T);
            here(slow0); here(slow1); here(slow2);
            e_mov_r_r(T, RSI, RAX);
            nc_call_rt(C, RT_ARR_PUSH);
            here(done);
            e_xor_r_r(T, RAX, RAX);
            return;
        }
        gen_expr(a0);
        e_push(T, RAX);
        gen_expr_with_vk(n->children[1], elem_type_of(a0));
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_ARR_PUSH);
        e_xor_r_r(T, RAX, RAX);          /* push() evaluates to null */
        return;
    }

    if (!strcmp(fn, "pop") && a0) {
        if (concrete(ty(a0)) != TYPE_ARRAY) {
            nc_fail(C, "pop() needs an array (line %d)", n->line);
            return;
        }
        gen_expr(a0);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_ARR_POP);
        return;
    }
    if (!strcmp(fn, "upper") || !strcmp(fn, "lower")) {
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        e_mov_r_imm64(T, RSI, fn[0] == 'u' ? 1 : 0);
        nc_call_rt(C, RT_STRCASE);
        return;
    }
    if (!strcmp(fn, "trim")) {
        gen_as(a0, TYPE_STRING);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_TRIM);
        return;
    }

    /* The character-level string builtins. Each argument is evaluated and
       pushed before the next, because gen_expr uses RAX and the argument
       registers freely; the runtime routines themselves are in
       x64_runtime.c. */
    if (!strcmp(fn, "substring") && n->child_count >= 2) {
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_INT);
        e_push(T, RAX);
        if (n->child_count > 2) {
            gen_as(n->children[2], TYPE_INT);
            e_mov_r_r(T, RDX, RAX);
            e_pop(T, RSI);
            e_pop(T, RDI);
        } else {
            /* No end: the whole rest of the string. */
            e_pop(T, RSI);
            e_pop(T, RDI);
            e_push(T, RDI);
            e_push(T, RSI);
            nc_call_rt(C, RT_STRLEN);
            e_mov_r_r(T, RDX, RAX);
            e_pop(T, RSI);
            e_pop(T, RDI);
        }
        nc_call_rt(C, RT_SUBSTR);
        return;
    }
    if (!strcmp(fn, "char_at") && n->child_count >= 2) {
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_INT);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_CHARAT);
        return;
    }
    if (!strcmp(fn, "contains") && n->child_count >= 2) {
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_STRING);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_CONTAINS);
        return;
    }
    if (!strcmp(fn, "replace") && n->child_count >= 3) {
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_STRING);
        e_push(T, RAX);
        gen_as(n->children[2], TYPE_STRING);
        e_mov_r_r(T, RDX, RAX);
        e_pop(T, RSI);
        e_pop(T, RDI);
        nc_call_rt(C, RT_REPLACE);
        return;
    }
    if (!strcmp(fn, "split") && n->child_count >= 1) {
        gen_as(a0, TYPE_STRING);
        e_push(T, RAX);
        if (n->child_count > 1) gen_as(n->children[1], TYPE_STRING);
        else nc_load_cstr(C, RAX, " ");
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_SPLIT);
        return;
    }
    if (!strcmp(fn, "join") && n->child_count >= 1) {
        gen_expr(a0);
        e_push(T, RAX);
        if (n->child_count > 1) gen_as(n->children[1], TYPE_STRING);
        else nc_load_cstr(C, RAX, "");
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_JOIN);
        return;
    }
    if (!strcmp(fn, "sqrt")) {
        gen_as(a0, TYPE_FLOAT);
        e_movq_x_r(T, XMM0, RAX);
        e_sqrtsd(T, XMM0, XMM0);
        e_movq_r_x(T, RAX, XMM0);
        return;
    }
    if (!strcmp(fn, "abs"))   { gen_abs(a0); return; }
    if (!strcmp(fn, "min") && n->child_count >= 2) { gen_minmax(n, 0); return; }
    if (!strcmp(fn, "max") && n->child_count >= 2) { gen_minmax(n, 1); return; }
    if (!strcmp(fn, "floor") || !strcmp(fn, "ceil") || !strcmp(fn, "round")) {
        gen_rounding(a0, fn);
        return;
    }
    if (!strcmp(fn, "pow") && n->child_count >= 2) {
        gen_as(n->children[0], TYPE_FLOAT);
        e_push(T, RAX);
        gen_as(n->children[1], TYPE_FLOAT);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_FPOW);
        return;
    }
    if (!strcmp(fn, "type")) {
        if (a0 && is_unresolved_obj_read(a0)) {
            gen_obj_base_and_key(a0);
            nc_call_rt(C, RT_OBJ_GET_KIND);
            e_cmp_r_imm(T, RAX, VK_STRING); size_t is_s = e_jcc(T, CC_E);
            e_cmp_r_imm(T, RAX, VK_FLOAT);  size_t is_f = e_jcc(T, CC_E);
            e_cmp_r_imm(T, RAX, VK_BOOL);   size_t is_b = e_jcc(T, CC_E);
            e_cmp_r_imm(T, RAX, VK_NULL);   size_t is_n = e_jcc(T, CC_E);
            e_cmp_r_imm(T, RAX, VK_ARRAY);  size_t is_a = e_jcc(T, CC_E);
            e_cmp_r_imm(T, RAX, VK_OBJECT); size_t is_o = e_jcc(T, CC_E);
            nc_load_cstr(C, RAX, "int");    size_t d0 = e_jmp(T);
            here(is_s); nc_load_cstr(C, RAX, "string"); size_t d1 = e_jmp(T);
            here(is_f); nc_load_cstr(C, RAX, "float");  size_t d2 = e_jmp(T);
            here(is_b); nc_load_cstr(C, RAX, "bool");   size_t d3 = e_jmp(T);
            here(is_n); nc_load_cstr(C, RAX, "null");   size_t d4 = e_jmp(T);
            here(is_a); nc_load_cstr(C, RAX, "array");  size_t d5 = e_jmp(T);
            here(is_o); nc_load_cstr(C, RAX, "object");
            here(d0); here(d1); here(d2); here(d3); here(d4); here(d5);
            return;
        }
        DataType rt = ty(a0);
        if (rt == TYPE_NULL || (a0 && expr_is_null_literal(a0))) {
            nc_load_cstr(C, RAX, "null"); return;
        }
        DataType t = concrete(rt);
        nc_load_cstr(C, RAX,
                     t == TYPE_STRING ? "string" :
                     t == TYPE_FLOAT  ? "float"  :
                     t == TYPE_BOOL   ? "bool"   :
                     t == TYPE_ARRAY  ? "array"  :
                     t == TYPE_OBJECT ? "object" : "int");
        return;
    }

    ASTNode *decl = fn_find(fn);
    if (decl) { gen_user_call(n, decl); return; }

    nc_fail(C, "'%s' is not available in the native backend (line %d)",
            fn, n->line);
}

/* ----------------------------------------------------------------
   Expressions
   ---------------------------------------------------------------- */

static ASTNode *block_first(ASTNode *n);

static void gen_expr(ASTNode *n) {
    if (!n || C->failed) return;
    switch (n->type) {
    case AST_LITERAL:     gen_literal(n); break;
    case AST_BINARY_EXPR: gen_binary(n);  break;
    case AST_UNARY_EXPR:  gen_unary(n);   break;
    case AST_CALL_EXPR:   gen_call(n);    break;

    case AST_IDENTIFIER: {
        Local *l = loc_find(n->value);
        if (!l) {
            nc_fail(C, "'%s' is used before it is defined (line %d)",
                    n->value ? n->value : "?", n->line);
            return;
        }
        var_load(RAX, l);
        break;
    }

    case AST_ARRAY_LITERAL: {
        DataType elem = g_literal_elem != TYPE_UNKNOWN ? g_literal_elem
                                                       : elem_type_of(n);
        g_literal_elem = TYPE_UNKNOWN;
        e_mov_r_imm64(T, RDI, (uint64_t)(n->child_count ? n->child_count : 4));
        e_mov_r_imm64(T, RSI, (uint64_t)array_kind(elem));
        nc_call_rt(C, RT_ARR_NEW);
        e_push(T, RAX);
        for (int i = 0; i < n->child_count; i++) {
            gen_expr_with_vk(n->children[i], elem);
            e_mov_r_r(T, RSI, RAX);
            e_mov_r_mem(T, RDI, RSP, 0);
            nc_call_rt(C, RT_ARR_PUSH);
        }
        e_pop(T, RAX);
        break;
    }

    case AST_ARRAY_ACCESS: {
        DataType lt = n->left ? ty(n->left) : TYPE_UNKNOWN;
        if (lt == TYPE_OBJECT || (n->left && infer_expr_type(n->left) == TYPE_OBJECT)) {
            gen_obj_base_and_key(n);
            nc_call_rt(C, RT_OBJ_GET);
            break;
        }
        if (lt == TYPE_STRING) {
            gen_as(n->left, TYPE_STRING);
            e_push(T, RAX);
            gen_as(n->right, TYPE_INT);
            e_mov_r_r(T, RSI, RAX);
            e_pop(T, RDI);
            nc_call_rt(C, RT_CHARAT);
            break;
        }
        Local *al = (n->left && n->left->type == AST_IDENTIFIER) ? loc_find(n->left->value) : NULL;
        if (al && al->reg >= 0 && arg_is_direct(n->right, TYPE_INT)) {
            e_mov_r_r(T, RDI, al->reg);
            emit_direct_arg(RSI, n->right);
            /* Inline bounds-checked read (unsigned compare catches idx < 0 and idx >= count in one branch). */
            e_test_r_r(T, RDI, RDI);
            size_t slow0 = e_jcc(T, CC_E);
            e_mov_r_mem(T, RCX, RDI, ARR_COUNT);
            e_cmp_r_r(T, RSI, RCX);
            size_t slow1 = e_jcc(T, CC_AE);
            e_mov_r_mem(T, R8, RDI, ARR_DATA);
            e_mov_r_mem_sib8(T, RAX, R8, RSI);
            size_t done = e_jmp(T);
            here(slow0); here(slow1);
            nc_call_rt(C, RT_ARR_GET);
            here(done);
            break;
        }
        gen_expr(n->left);
        e_push(T, RAX);
        gen_as(n->right, TYPE_INT);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_ARR_GET);
        break;
    }

    case AST_MEMBER_ACCESS: {
        const char *m = n->value;
        if (!m || !n->left) { fail_unsupported(n, "expression"); break; }

        DataType base = ty(n->left);
        if (!strcmp(m, "length")) {
            if (base == TYPE_OBJECT || infer_expr_type(n->left) == TYPE_OBJECT) {
                gen_expr(n->left);
                e_mov_r_r(T, RDI, RAX);
                nc_call_rt(C, RT_OBJ_LEN);
            } else if (base == TYPE_STRING) {
                gen_expr(n->left);
                e_mov_r_r(T, RDI, RAX);
                nc_call_rt(C, RT_STRLEN);
            } else {
                gen_expr(n->left);
                e_mov_r_mem(T, RAX, RAX, ARR_COUNT);
            }
            break;
        }

        if (!strcmp(m, "new") && n->left->type == AST_IDENTIFIER) {
            ASTNode *cls = native_class_lookup(n->left->value);
            if (!cls) {
                nc_fail(C, "'%s' is not a class (line %d)",
                        n->left->value ? n->left->value : "?", n->line);
                break;
            }
            for (ASTNode *f = block_first(cls->body); f; f = f->next) {
                if (f->type != AST_VAR_DECL && f->type != AST_CONST_DECL) {
                    nc_fail(C, "class %s: only field declarations are "
                               "supported (line %d)", cls->value ? cls->value : "?", f->line);
                    break;
                }
            }
            if (C->failed) break;
            e_mov_r_imm64(T, RDI, 8);
            nc_call_rt(C, RT_OBJ_NEW);
            e_push(T, RAX);
            for (ASTNode *f = block_first(cls->body); f; f = f->next) {
                if ((f->type == AST_VAR_DECL || f->type == AST_CONST_DECL) &&
                    f->value) {
                    if (f->right) gen_expr_with_vk(f->right, ty(f->right));
                    else { e_xor_r_r(T, RAX, RAX); e_mov_r_imm64(T, RDX, VK_NULL); }
                    e_mov_r_r(T, RCX, RDX);          /* vk  */
                    e_mov_r_r(T, RDX, RAX);          /* val */
                    nc_load_cstr(C, RSI, f->value);  /* key */
                    e_mov_r_mem(T, RDI, RSP, 0);
                    nc_call_rt(C, RT_OBJ_SET);
                }
            }
            e_pop(T, RAX);
            break;
        }

        if (base == TYPE_OBJECT || base == TYPE_GENERIC ||
            infer_expr_type(n->left) == TYPE_OBJECT) {
            gen_obj_base_and_key(n);
            nc_call_rt(C, RT_OBJ_GET);
            break;
        }

        fail_unsupported(n, "expression");
        break;
    }

    case AST_OBJECT_LITERAL: {
        e_mov_r_imm64(T, RDI, 8);
        nc_call_rt(C, RT_OBJ_NEW);
        e_push(T, RAX);
        for (int i = 0; i < n->child_count; i++) {
            ASTNode *pair = n->children[i];
            if (!pair) continue;
            if (pair->type == AST_VAR_DECL && pair->value && pair->right) {
                gen_expr_with_vk(pair->right, ty(pair->right));
                e_mov_r_r(T, RCX, RDX);
                e_mov_r_r(T, RDX, RAX);
                nc_load_cstr(C, RSI, pair->value);
                e_mov_r_mem(T, RDI, RSP, 0);
                nc_call_rt(C, RT_OBJ_SET);
            } else if (pair->left && pair->right) {
                gen_as(pair->left, TYPE_STRING);
                e_push(T, RAX);
                gen_expr_with_vk(pair->right, ty(pair->right));
                e_mov_r_r(T, RCX, RDX);
                e_mov_r_r(T, RDX, RAX);
                e_pop(T, RSI);
                e_mov_r_mem(T, RDI, RSP, 0);
                nc_call_rt(C, RT_OBJ_SET);
            } else {
                nc_fail(C, "object literal entry invalid (line %d)", n->line);
                break;
            }
        }
        e_pop(T, RAX);
        break;
    }

    case AST_TERNARY_EXPR: {
        DataType t = concrete(ty(n));
        size_t els = gen_jump_if_false(n->condition);
        gen_as(n->left, t);
        size_t done = e_jmp(T);
        here(els);
        gen_as(n->right, t);
        here(done);
        break;
    }

    default:
        fail_unsupported(n, "expression");
        break;
    }
}

/* ----------------------------------------------------------------
   Statements
   ---------------------------------------------------------------- */

static ASTNode *block_first(ASTNode *n) {
    if (!n) return NULL;
    if (n->body) return n->body;
    if (n->children && n->child_count > 0) return n->children[0];
    if (n->left) return n->left;
    return NULL;
}

static void gen_block(ASTNode *n) {
    for (ASTNode *s = block_first(n); s; s = s->next) gen_stmt(s);
}

static int ast_mutates_name(ASTNode *n, const char *name) {
    if (!n || !name) return 0;
    if (n->type == AST_ASSIGN_STMT && n->left && n->left->type == AST_IDENTIFIER &&
        n->left->value && strcmp(n->left->value, name) == 0)
        return 1;
    if (n->type == AST_UNARY_EXPR && n->value &&
        (!strcmp(n->value, "++") || !strcmp(n->value, "--"))) {
        ASTNode *t = n->left ? n->left : n->right;
        if (t && t->type == AST_IDENTIFIER && t->value && strcmp(t->value, name) == 0)
            return 1;
    }
    if (ast_mutates_name(n->left, name) || ast_mutates_name(n->right, name) ||
        ast_mutates_name(n->condition, name))
        return 1;
    for (int i = 0; i < n->child_count; i++)
        if (ast_mutates_name(n->children[i], name)) return 1;
    return 0;
}

static void gen_assign_to(const char *name, ASTNode *value, int line) {
    Local *l = loc_find(name);
    if (!l) {
        nc_fail(C, "assignment to undeclared '%s' (line %d)",
                name ? name : "?", line);
        return;
    }
    /* Fast in-place update for register-allocated integer locals: x = x +/- rhs */
    if (l->reg >= 0 && concrete(l->type) == TYPE_INT &&
        value && value->type == AST_BINARY_EXPR && value->value &&
        (!strcmp(value->value, "+") || !strcmp(value->value, "-")) &&
        value->left && value->left->type == AST_IDENTIFIER && value->left->value &&
        strcmp(value->left->value, l->name) == 0 &&
        concrete(ty(value->right)) == TYPE_INT &&
        !ast_mutates_name(value->right, l->name)) {
        int is_sub = (value->value[0] == '-');
        int64_t rimm = 0;
        if (try_const_int(value->right, &rimm) && fits_i32(rimm)) {
            if (is_sub) e_sub_r_imm(T, l->reg, (int32_t)rimm);
            else        e_add_r_imm(T, l->reg, (int32_t)rimm);
            return;
        }
        Local *rl = simple_int_local(value->right);
        if (rl && rl->reg >= 0) {
            if (is_sub) e_sub_r_r(T, l->reg, rl->reg);
            else        e_add_r_r(T, l->reg, rl->reg);
            return;
        }
        gen_as(value->right, TYPE_INT);
        if (is_sub) e_sub_r_r(T, l->reg, RAX);
        else        e_add_r_r(T, l->reg, RAX);
        return;
    }
    gen_bind(value, l->type);
    var_store(l, RAX);
}

static void gen_if(ASTNode *n) {
    size_t els = gen_jump_if_false(n->condition);
    gen_block(n->body);
    if (n->right) {
        size_t done = e_jmp(T);
        here(els);
        /* `elif` arrives as a nested if in ->right; a plain `else` as a block */
        if (n->right->type == AST_IF_STMT) gen_stmt(n->right);
        else gen_block(n->right);
        here(done);
    } else {
        here(els);
    }
}

static void loop_enter(LoopCtx *lc) {
    memset(lc, 0, sizeof(*lc));
    lc->prev = F.loop;
    F.loop = lc;
}

static void loop_leave(LoopCtx *lc, size_t cont_target, size_t brk_target) {
    for (int i = 0; i < lc->ncont; i++) e_patch_rel32(T, lc->cont[i], cont_target);
    for (int i = 0; i < lc->nbrk;  i++) e_patch_rel32(T, lc->brk[i],  brk_target);
    free(lc->cont);
    free(lc->brk);
    F.loop = lc->prev;
}

/* Extract linear form `a * iv + b` from a pure integer expression (including
   inlining pure single-return leaf functions like add/mul/identity). */
static int extract_linear_iv(ASTNode *e, const char *iv_name,
                             int64_t *out_a, int64_t *out_b, int depth) {
    if (!e || depth > 8) return 0;
    int64_t imm;
    if (try_const_int(e, &imm)) { *out_a = 0; *out_b = imm; return 1; }
    if (e->type == AST_IDENTIFIER && e->value && strcmp(e->value, iv_name) == 0) {
        *out_a = 1; *out_b = 0; return 1;
    }
    if (e->type == AST_UNARY_EXPR && e->value &&
        (!strcmp(e->value, "-") || !strcmp(e->value, "+"))) {
        int64_t a = 0, b = 0;
        ASTNode *v = e->right ? e->right : e->left;
        if (!extract_linear_iv(v, iv_name, &a, &b, depth + 1)) return 0;
        if (e->value[0] == '-') { *out_a = -a; *out_b = -b; }
        else                    { *out_a =  a; *out_b =  b; }
        return 1;
    }
    if (e->type == AST_BINARY_EXPR && e->value) {
        int64_t la = 0, lb = 0, ra = 0, rb = 0;
        if (!extract_linear_iv(e->left, iv_name, &la, &lb, depth + 1) ||
            !extract_linear_iv(e->right, iv_name, &ra, &rb, depth + 1))
            return 0;
        if (!strcmp(e->value, "+")) { *out_a = la + ra; *out_b = lb + rb; return 1; }
        if (!strcmp(e->value, "-")) { *out_a = la - ra; *out_b = lb - rb; return 1; }
        if (!strcmp(e->value, "*")) {
            if (la != 0 && ra != 0) return 0; /* quadratic, not linear */
            *out_a = la * rb + lb * ra;
            *out_b = lb * rb;
            return 1;
        }
        return 0;
    }
    if (e->type == AST_CALL_EXPR && e->value) {
        ASTNode *decl = fn_find(e->value);
        if (!decl || !decl->body || e->child_count != decl->child_count ||
            decl->child_count < 1 || decl->child_count > 2 ||
            concrete(decl->data_type) != TYPE_INT)
            return 0;
        for (int i = 0; i < decl->child_count; i++) {
            DataType pt = decl->children[i] ? decl->children[i]->data_type : TYPE_UNKNOWN;
            if (pt == TYPE_FLOAT || pt == TYPE_STRING || pt == TYPE_ARRAY || pt == TYPE_OBJECT)
                return 0;
        }
        ASTNode *st = block_first(decl->body);
        if (!st || st->type != AST_RETURN_STMT || st->next != NULL) return 0;
        ASTNode *re = st->right ? st->right : (st->left ? st->left : st->body);
        if (!re) return 0;
        int64_t aa[2] = {0, 0}, bb[2] = {0, 0};
        for (int i = 0; i < e->child_count; i++) {
            if (!extract_linear_iv(e->children[i], iv_name, &aa[i], &bb[i], depth + 1))
                return 0;
        }
        if (decl->child_count == 1 && fn_param_idx(decl, re) == 0) {
            *out_a = aa[0]; *out_b = bb[0]; return 1;
        }
        if (re->type == AST_BINARY_EXPR && re->value &&
            (!strcmp(re->value, "+") || !strcmp(re->value, "-") || !strcmp(re->value, "*"))) {
            int lp = fn_param_idx(decl, re->left);
            int rp = fn_param_idx(decl, re->right);
            int64_t la = 0, lb = 0, ra = 0, rb = 0;
            if (lp >= 0) { la = aa[lp]; lb = bb[lp]; }
            else if (!try_const_int(re->left, &lb)) return 0;
            if (rp >= 0) { ra = aa[rp]; rb = bb[rp]; }
            else if (!try_const_int(re->right, &rb)) return 0;
            if (!strcmp(re->value, "+")) { *out_a = la + ra; *out_b = lb + rb; return 1; }
            if (!strcmp(re->value, "-")) { *out_a = la - ra; *out_b = lb - rb; return 1; }
            if (!strcmp(re->value, "*")) {
                if (la != 0 && ra != 0) return 0;
                *out_a = la * rb + lb * ra;
                *out_b = lb * rb;
                return 1;
            }
        }
    }
    return 0;
}

/* Fold pure linear arithmetic-series while loops into O(1) exact 64-bit math. */
static int try_fold_linear_while(ASTNode *n) {
    ASTNode *cond = n->condition;
    if (!cond || cond->type != AST_BINARY_EXPR || !cond->value) return 0;
    int is_le = 0;
    if (!strcmp(cond->value, "<"))       is_le = 0;
    else if (!strcmp(cond->value, "<=")) is_le = 1;
    else return 0;

    if (!cond->left || cond->left->type != AST_IDENTIFIER || !cond->left->value) return 0;
    Local *iv = loc_find(cond->left->value);
    if (!iv || concrete(iv->type) != TYPE_INT) return 0;
    if (!cond->right || concrete(ty(cond->right)) != TYPE_INT) return 0;

    int64_t bound_imm = 0;
    int bound_is_imm = try_const_int(cond->right, &bound_imm);
    Local *bound_loc = (!bound_is_imm && cond->right->type == AST_IDENTIFIER)
                       ? loc_find(cond->right->value) : NULL;
    if (!bound_is_imm && (!bound_loc || concrete(bound_loc->type) != TYPE_INT))
        return 0;
    if (bound_loc && strcmp(bound_loc->name, iv->name) == 0) return 0;

    typedef struct { Local *loc; int64_t a; int64_t b; } AccInfo;
    AccInfo accs[8];
    int nacc = 0;
    int64_t iv_step = 0;

    int nstmt = 0;
    for (ASTNode *s = block_first(n->body); s; s = s->next) {
        if (++nstmt > 16) return 0;
        /* Handle iv++ / ++iv */
        if (s->type == AST_UNARY_EXPR && s->value && !strcmp(s->value, "++")) {
            ASTNode *tgt = s->left ? s->left : s->right;
            if (tgt && tgt->type == AST_IDENTIFIER && tgt->value &&
                strcmp(tgt->value, iv->name) == 0) {
                iv_step += 1;
                continue;
            }
            return 0;
        }
        if (s->type != AST_ASSIGN_STMT) return 0;
        const char *op = s->value ? s->value : "=";
        const char *tname = (s->left && s->left->type == AST_IDENTIFIER)
                            ? s->left->value : s->value;
        if (!tname || (s->left && s->left->type != AST_IDENTIFIER)) return 0;
        Local *tl = loc_find(tname);
        if (!tl || concrete(tl->type) != TYPE_INT) return 0;
        if (bound_loc && strcmp(tl->name, bound_loc->name) == 0) return 0;

        int sign = 1;
        ASTNode *delta = NULL;
        if (!strcmp(op, "+=")) {
            sign = 1; delta = s->right;
        } else if (!strcmp(op, "-=")) {
            sign = -1; delta = s->right;
        } else if (!strcmp(op, "=")) {
            ASTNode *rhs = s->right;
            if (!rhs || rhs->type != AST_BINARY_EXPR || !rhs->value) return 0;
            if (!strcmp(rhs->value, "+")) {
                if (rhs->left && rhs->left->type == AST_IDENTIFIER && rhs->left->value &&
                    strcmp(rhs->left->value, tname) == 0) {
                    sign = 1; delta = rhs->right;
                } else if (rhs->right && rhs->right->type == AST_IDENTIFIER && rhs->right->value &&
                           strcmp(rhs->right->value, tname) == 0) {
                    sign = 1; delta = rhs->left;
                } else return 0;
            } else if (!strcmp(rhs->value, "-")) {
                if (rhs->left && rhs->left->type == AST_IDENTIFIER && rhs->left->value &&
                    strcmp(rhs->left->value, tname) == 0) {
                    sign = -1; delta = rhs->right;
                } else return 0;
            } else return 0;
        } else return 0;

        if (strcmp(tname, iv->name) == 0) {
            int64_t step = 0;
            if (!try_const_int(delta, &step)) return 0;
            iv_step += sign * step;
            continue;
        }

        int64_t a = 0, b = 0;
        if (!extract_linear_iv(delta, iv->name, &a, &b, 0)) return 0;
        /* If iv was already incremented earlier in this iteration, shift b by a*iv_step. */
        b += a * iv_step;
        a *= sign;
        b *= sign;

        int found = -1;
        for (int k = 0; k < nacc; k++) {
            if (accs[k].loc == tl) { found = k; break; }
        }
        if (found >= 0) {
            accs[found].a += a;
            accs[found].b += b;
        } else {
            if (nacc >= 8) return 0;
            accs[nacc].loc = tl;
            accs[nacc].a = a;
            accs[nacc].b = b;
            nacc++;
        }
    }

    if (iv_step != 1 || nacc == 0) return 0;

    /* Emit O(1) closed-form computation:
       R8 = iv0, RAX = bound, RCX = n = (bound - iv0) [+ 1 if <=].
       R9 = sum_{k=0}^{n-1} (iv0 + k) = n*iv0 + n*(n-1)/2 (exact 64-bit). */
    var_load(R8, iv);
    if (bound_is_imm) e_mov_r_imm(T, RAX, (uint64_t)bound_imm);
    else              var_load(RAX, bound_loc);
    e_cmp_r_r(T, R8, RAX);
    size_t skip = e_jcc(T, is_le ? CC_G : CC_GE);

    e_sub_r_r(T, RAX, R8);               /* bound - iv0 */
    if (is_le) e_add_r_imm(T, RAX, 1);   /* n = bound - iv0 + 1 */
    e_mov_r_r(T, RCX, RAX);              /* RCX = n */

    /* Compute sum_k = n*(n-1)/2 in R9 without premature bit-63 overflow. */
    e_mov_r_r(T, R9, RCX);
    e_lea_r_mem(T, R10, RCX, -1);
    e_mov_r_r(T, R11, R9);
    e_and_r_imm(T, R11, 1);
    size_t odd_n = e_jcc(T, CC_NE);
    e_shr_r_imm8(T, R9, 1);
    size_t do_mul = e_jmp(T);
    here(odd_n);
    e_shr_r_imm8(T, R10, 1);
    here(do_mul);
    e_imul_r_r(T, R9, R10);              /* R9 = n*(n-1)/2 */

    e_mov_r_r(T, R10, RCX);
    e_imul_r_r(T, R10, R8);              /* n * iv0 */
    e_add_r_r(T, R9, R10);               /* R9 = sum_iv */

    for (int k = 0; k < nacc; k++) {
        int dst = (accs[k].loc->reg >= 0) ? accs[k].loc->reg : RAX;
        if (accs[k].loc->reg < 0) var_load(RAX, accs[k].loc);
        if (accs[k].a != 0) {
            e_mov_r_r(T, R10, R9);
            if (accs[k].a == -1) {
                e_neg_r(T, R10);
            } else if (accs[k].a != 1) {
                if (fits_i32(accs[k].a)) {
                    e_imul_r_r_imm(T, R10, R10, (int32_t)accs[k].a);
                } else {
                    e_mov_r_imm(T, R11, (uint64_t)accs[k].a);
                    e_imul_r_r(T, R10, R11);
                }
            }
            e_add_r_r(T, dst, R10);
        }
        if (accs[k].b != 0) {
            e_mov_r_r(T, R10, RCX);
            if (accs[k].b == -1) {
                e_neg_r(T, R10);
            } else if (accs[k].b != 1) {
                if (fits_i32(accs[k].b)) {
                    e_imul_r_r_imm(T, R10, R10, (int32_t)accs[k].b);
                } else {
                    e_mov_r_imm(T, R11, (uint64_t)accs[k].b);
                    e_imul_r_r(T, R10, R11);
                }
            }
            e_add_r_r(T, dst, R10);
        }
        if (accs[k].loc->reg < 0) var_store(accs[k].loc, RAX);
    }

    e_add_r_r(T, R8, RCX);
    var_store(iv, R8);
    here(skip);
    return 1;
}

static void gen_while(ASTNode *n) {
    if (try_fold_linear_while(n)) return;
    LoopCtx lc; loop_enter(&lc);
    /* Loop inversion: test once before entering, then single conditional branch at bottom. */
    size_t out = gen_jump_if_false(n->condition);
    size_t body_top = C->text.len;
    gen_block(n->body);
    size_t cont_target = C->text.len;
    size_t again = gen_jump_cond(n->condition, 1);
    e_patch_rel32(T, again, body_top);
    here(out);
    loop_leave(&lc, cont_target, C->text.len);
}

static void gen_do_while(ASTNode *n) {
    LoopCtx lc; loop_enter(&lc);
    size_t top = C->text.len;
    gen_block(n->body);
    /* `continue` in a do/while goes to the test, not back to the top. */
    size_t test = C->text.len;
    size_t again = gen_jump_cond(n->condition, 1);
    e_patch_rel32(T, again, top);
    loop_leave(&lc, test, C->text.len);
}

/* Compare the scrutinee, held in `sw`, against the value in RAX and leave the
   flags set so that CC_E means "these match". */
static void gen_switch_cmp(Local *sw, DataType st) {
    if (st == TYPE_STRING) {
        e_mov_r_r(T, RSI, RAX);
        e_mov_r_mem(T, RDI, RBP, slot_disp(sw));
        nc_call_rt(C, RT_STRCMP);
        e_cmp_r_imm(T, RAX, 0);
    } else if (st == TYPE_FLOAT) {
        e_mov_r_mem(T, RCX, RBP, slot_disp(sw));
        e_movq_x_r(T, XMM0, RCX);
        e_movq_x_r(T, XMM1, RAX);
        e_ucomisd(T, XMM0, XMM1);
    } else {
        e_mov_r_mem(T, RCX, RBP, slot_disp(sw));
        e_cmp_r_r(T, RCX, RAX);
    }
}

static void gen_switch(ASTNode *n) {
    DataType st = concrete(ty(n->condition));
    if (st == TYPE_ARRAY) {
        nc_fail(C, "a switch on an array is not supported by the native "
                   "backend (line %d)", n->line);
        return;
    }

    /* The scrutinee is evaluated once, into a slot the case tests read. */
    Local *sw = loc_add_hidden("sw");
    sw->type = st;
    gen_as(n->condition, st);
    e_mov_mem_r(T, RBP, slot_disp(sw), RAX);

    ASTNode *deflt = switch_default_clause(n);

    /* A switch catches `break` the way a loop does; nothing continues it. */
    LoopCtx lc; loop_enter(&lc); lc.is_switch = 1;

    size_t *ends = NULL; int nend = 0, cend = 0;

    for (int i = 0; i < n->child_count; i++) {
        ASTNode *c = n->children[i];
        if (!c || c->type != AST_CASE_CLAUSE || c->child_count == 0) continue;

        /* Each value that matches jumps to the body; falling off the end of
           the tests moves on to the next clause. */
        size_t *hits = NULL; int nhit = 0, chit = 0;
        for (int j = 0; j < c->child_count; j++) {
            gen_as(c->children[j], st);
            gen_switch_cmp(sw, st);
            push_site(&hits, &nhit, &chit, e_jcc(T, CC_E));
        }
        size_t miss = e_jmp(T);
        for (int j = 0; j < nhit; j++) here(hits[j]);
        free(hits);

        gen_block(c->body);
        push_site(&ends, &nend, &cend, e_jmp(T));
        here(miss);
    }

    if (deflt) gen_block(deflt->body);

    for (int i = 0; i < nend; i++) here(ends[i]);
    free(ends);

    loop_leave(&lc, C->text.len, C->text.len);
}

static void gen_for(ASTNode *n) {
    /* The loop variable and anything the body declares belong to the loop. */
    int mark = loc_mark();
    ASTNode *range = (n->child_count > 0 && n->children[0] &&
                      n->children[0]->type == AST_RANGE_EXPR)
                     ? n->children[0] : NULL;

    DataType coll = n->condition ? ty(n->condition) : TYPE_UNKNOWN;
    if (!range && n->condition && coll == TYPE_STRING) {
        int str_s, len_s, idx_s, v_idx;
        {
            Local *s = loc_add_hidden("str");
            Local *ln = loc_add_hidden("slen");
            Local *i = loc_add_hidden("idx");
            Local *v = loc_declare(n->value ? n->value : "ch", TYPE_STRING);
            v->type = TYPE_STRING;
            str_s = s->slot; len_s = ln->slot; idx_s = i->slot; v_idx = (int)(v - F.locals);
        }
        gen_as(n->condition, TYPE_STRING);
        e_mov_mem_r(T, RBP, disp(str_s), RAX);
        e_mov_r_r(T, RDI, RAX);
        nc_call_rt(C, RT_STRLEN);
        e_mov_mem_r(T, RBP, disp(len_s), RAX);
        e_xor_r_r(T, RAX, RAX);
        e_mov_mem_r(T, RBP, disp(idx_s), RAX);

        LoopCtx lc; loop_enter(&lc);
        size_t top = C->text.len;
        e_mov_r_mem(T, RCX, RBP, disp(idx_s));
        e_mov_r_mem(T, RAX, RBP, disp(len_s));
        e_cmp_r_r(T, RCX, RAX);
        size_t out = e_jcc(T, CC_GE);

        e_mov_r_mem(T, RDI, RBP, disp(str_s));
        e_mov_r_r(T, RSI, RCX);
        nc_call_rt(C, RT_CHARAT);
        var_store(&F.locals[v_idx], RAX);

        gen_block(n->body);

        size_t step = C->text.len;
        e_mov_r_mem(T, RAX, RBP, disp(idx_s));
        e_add_r_imm(T, RAX, 1);
        e_mov_mem_r(T, RBP, disp(idx_s), RAX);
        size_t back = e_jmp(T); e_patch_rel32(T, back, top);
        here(out);
        loop_leave(&lc, step, C->text.len);
        loc_release(mark);
        return;
    }

    if (!range && n->condition &&
        (coll == TYPE_ARRAY || coll == TYPE_UNKNOWN)) {
        DataType elem = elem_type_of(n->condition);
        int arr, idx, v_idx;
        {
            Local *a = loc_add_hidden("arr");
            Local *i = loc_add_hidden("idx");
            Local *v = loc_declare(n->value ? n->value : "item", elem);
            v->type = elem;
            if (elem == TYPE_ARRAY) v->elem = TYPE_INT;
            arr = a->slot; idx = i->slot; v_idx = (int)(v - F.locals);
        }

        gen_expr(n->condition);
        e_mov_mem_r(T, RBP, disp(arr), RAX);
        e_xor_r_r(T, RAX, RAX);
        e_mov_mem_r(T, RBP, disp(idx), RAX);

        LoopCtx lc; loop_enter(&lc);
        size_t top = C->text.len;
        e_mov_r_mem(T, RAX, RBP, disp(arr));
        e_mov_r_mem(T, RAX, RAX, ARR_COUNT);
        e_mov_r_mem(T, RCX, RBP, disp(idx));
        e_cmp_r_r(T, RCX, RAX);
        size_t out = e_jcc(T, CC_GE);

        e_mov_r_mem(T, RDI, RBP, disp(arr));
        e_mov_r_r(T, RSI, RCX);
        nc_call_rt(C, RT_ARR_GET);
        var_store(&F.locals[v_idx], RAX);

        gen_block(n->body);

        size_t step = C->text.len;
        e_mov_r_mem(T, RAX, RBP, disp(idx));
        e_add_r_imm(T, RAX, 1);
        e_mov_mem_r(T, RBP, disp(idx), RAX);
        size_t back = e_jmp(T); e_patch_rel32(T, back, top);
        here(out);
        loop_leave(&lc, step, C->text.len);
        loc_release(mark);
        return;
    }

    if (!range) {
        loc_release(mark);
        nc_fail(C, "the native backend supports `for x in range(...)` and "
                   "`for x in <array>` (line %d)", n->line);
        return;
    }
    ASTNode *start = range->right ? range->left  : NULL;
    ASTNode *end   = range->right ? range->right : range->left;

    int v_idx;
    {
        Local *l = loc_declare(n->value ? n->value : "i", TYPE_INT);
        l->type = TYPE_INT;
        v_idx = (int)(l - F.locals);
    }

    int64_t end_imm = 10;
    int end_is_const = (!end) || (try_const_int(end, &end_imm) && fits_i32(end_imm));
    int end_slot = -1;
    if (!end_is_const) {
        Local *es = loc_add_hidden("end");
        end_slot = es->slot;
    }

    if (start) gen_as(start, TYPE_INT);
    else       e_xor_r_r(T, RAX, RAX);
    var_store(&F.locals[v_idx], RAX);
    if (!end_is_const) {
        gen_as(end, TYPE_INT);
        e_mov_mem_r(T, RBP, disp(end_slot), RAX);
    }

    LoopCtx lc; loop_enter(&lc);
    size_t top = C->text.len;
    if (F.locals[v_idx].reg >= 0 && end_is_const) {
        e_cmp_r_imm(T, F.locals[v_idx].reg, (int32_t)end_imm);
    } else if (F.locals[v_idx].reg >= 0) {
        e_mov_r_mem(T, RAX, RBP, disp(end_slot));
        e_cmp_r_r(T, F.locals[v_idx].reg, RAX);
    } else {
        var_load(RCX, &F.locals[v_idx]);
        if (end_is_const) e_cmp_r_imm(T, RCX, (int32_t)end_imm);
        else { e_mov_r_mem(T, RAX, RBP, disp(end_slot)); e_cmp_r_r(T, RCX, RAX); }
    }
    size_t out = e_jcc(T, CC_GE);

    gen_block(n->body);

    size_t step = C->text.len;
    if (F.locals[v_idx].reg >= 0) {
        e_add_r_imm(T, F.locals[v_idx].reg, 1);
    } else {
        var_load(RAX, &F.locals[v_idx]);
        e_add_r_imm(T, RAX, 1);
        var_store(&F.locals[v_idx], RAX);
    }
    size_t back = e_jmp(T); e_patch_rel32(T, back, top);
    here(out);
    loop_leave(&lc, step, C->text.len);
    loc_release(mark);
}

static void gen_return(ASTNode *n) {
    ASTNode *v = n->right ? n->right : n->left;
    if (!v) v = n->body;
    if (v) gen_as(v, F.ret_type);
    else if (F.ret_type == TYPE_FLOAT && F.ret_nullable)
        e_mov_r_imm64(T, RAX, NULL_F64);
    else
        e_xor_r_r(T, RAX, RAX);
    push_site(&F.rets, &F.nrets, &F.crets, e_jmp(T));
}

/* Compute `cur <op> rhs`, where `cur` (typed `cur_t`) is pushed at [RSP].
   Pops `cur` and leaves the result in RAX, storing its resulting type in *out_t. */
static void gen_compound_rhs(const char *op, ASTNode *lhs, DataType cur_t,
                             ASTNode *rhs, DataType *out_t) {
    DataType ct = concrete(cur_t);
    DataType rt = ty(rhs);

    if (!strcmp(op, "+=") && (ct == TYPE_STRING || rt == TYPE_STRING)) {
        if (ct != TYPE_STRING) {
            e_pop(T, RAX);
            convert(cur_t, TYPE_STRING, lhs);
            e_push(T, RAX);
        }
        gen_as(rhs, TYPE_STRING);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, RT_CONCAT);
        *out_t = TYPE_STRING;
        return;
    }

    if (!strcmp(op, "&=") || !strcmp(op, "|=") || !strcmp(op, "^=") ||
        !strcmp(op, "<<=") || !strcmp(op, ">>=")) {
        if (ct == TYPE_FLOAT) {
            e_pop(T, RAX);
            e_movq_x_r(T, XMM0, RAX);
            e_cvttsd2si(T, RAX, XMM0);
            e_push(T, RAX);
        }
        gen_as(rhs, TYPE_INT);
        e_mov_r_r(T, RCX, RAX);
        e_pop(T, RAX);
        if (!strcmp(op, "&="))      e_and_r_r(T, RAX, RCX);
        else if (!strcmp(op, "|=")) e_or_r_r(T, RAX, RCX);
        else if (!strcmp(op, "^=")) e_xor_r_r(T, RAX, RCX);
        else {
            e_cmp_r_imm(T, RCX, 64);
            size_t ok = e_jcc(T, CC_B);
            nc_load_cstr(C, RDI, "shift count out of range [0, 64)");
            nc_call_rt(C, RT_DIE);
            here(ok);
            if (!strcmp(op, "<<=")) e_shl_r_cl(T, RAX);
            else                    e_sar_r_cl(T, RAX);
        }
        *out_t = TYPE_INT;
        return;
    }

    if (!strcmp(op, "**=")) {
        int as_int = (ct == TYPE_INT && concrete(rt) == TYPE_INT &&
                      !exponent_is_negative(rhs));
        DataType t = as_int ? TYPE_INT : TYPE_FLOAT;
        if (t == TYPE_FLOAT && ct != TYPE_FLOAT) {
            e_pop(T, RAX);
            e_cvtsi2sd(T, XMM0, RAX);
            e_movq_r_x(T, RAX, XMM0);
            e_push(T, RAX);
        }
        gen_as(rhs, t);
        e_mov_r_r(T, RSI, RAX);
        e_pop(T, RDI);
        nc_call_rt(C, as_int ? RT_IPOW : RT_FPOW);
        *out_t = t;
        return;
    }

    DataType common = num_merge(ct, concrete(rt));
    int isf = (common == TYPE_FLOAT);
    if (isf && ct != TYPE_FLOAT) {
        e_pop(T, RAX);
        e_cvtsi2sd(T, XMM0, RAX);
        e_movq_r_x(T, RAX, XMM0);
        e_push(T, RAX);
    }
    gen_as(rhs, common);
    e_mov_r_r(T, RCX, RAX);
    e_pop(T, RAX);
    *out_t = common;

    if (!strcmp(op, "/=")) {
        e_mov_r_r(T, RDI, RAX); e_mov_r_r(T, RSI, RCX);
        nc_call_rt(C, isf ? RT_FDIV : RT_IDIV);
        return;
    }
    if (!strcmp(op, "%=")) {
        e_mov_r_r(T, RDI, RAX); e_mov_r_r(T, RSI, RCX);
        nc_call_rt(C, isf ? RT_FMOD : RT_IMOD);
        return;
    }
    if (isf) {
        e_movq_x_r(T, XMM0, RAX); e_movq_x_r(T, XMM1, RCX);
        if (!strcmp(op, "+="))      e_addsd(T, XMM0, XMM1);
        else if (!strcmp(op, "-=")) e_subsd(T, XMM0, XMM1);
        else if (!strcmp(op, "*=")) e_mulsd(T, XMM0, XMM1);
        else { nc_fail(C, "compound operator '%s' is not supported (line %d)", op, rhs ? rhs->line : 0); return; }
        e_movq_r_x(T, RAX, XMM0);
        return;
    }
    if (!strcmp(op, "+="))      e_add_r_r(T, RAX, RCX);
    else if (!strcmp(op, "-=")) e_sub_r_r(T, RAX, RCX);
    else if (!strcmp(op, "*=")) e_imul_r_r(T, RAX, RCX);
    else nc_fail(C, "compound operator '%s' is not supported (line %d)", op, rhs ? rhs->line : 0);
}

static void gen_stmt(ASTNode *n) {
    if (!n || C->failed) return;
    switch (n->type) {
    case AST_PROGRAM:
    case AST_BLOCK:
        gen_block(n);
        break;

    case AST_FUNCTION_DECL:
        /* emitted separately, at the top level */
        break;

    case AST_CLASS_DECL:
        /* Registration only: the class body is compiled into the .new
           construction site, so there is nothing to emit here. */
        break;

    case AST_VAR_DECL:
    case AST_CONST_DECL: {
        DataType rt = ty(n->right);
        DataType vt = (n->data_type != TYPE_UNKNOWN && n->data_type != TYPE_AUTO &&
                       n->data_type != TYPE_NULL) ? n->data_type : rt;
        if (vt == TYPE_UNKNOWN || vt == TYPE_AUTO || vt == TYPE_NULL) {
            ASTNode probe; memset(&probe, 0, sizeof(probe));
            probe.type = AST_IDENTIFIER; probe.value = n->value; probe.data_type = vt;
            DataType it = infer_expr_type(&probe);
            if (it != TYPE_UNKNOWN && it != TYPE_AUTO && it != TYPE_NULL) vt = it;
        }
        DataType t = concrete(rt == TYPE_ARRAY ? TYPE_ARRAY : vt);
        /* At the top level this declaration *is* the global's, so it fills
           in the BSS cell the functions already resolve to. Anywhere else a
           `let` of the same name is a new local. */
        Local *l = globals_is_decl(&g_globals, n) ? glob_find(n->value)
                                                  : loc_add(n->value, t);
        if (!l) l = loc_add(n->value, t);
        l->type = t;
        if (t == TYPE_ARRAY) {
            /* What the variable is later pushed to beats what the literal
               shows, which for an empty literal is nothing. */
            DataType shared = infer_elem_type_of_var(n->value);
            l->elem = (shared != TYPE_UNKNOWN) ? shared : elem_type_of(n->right);
            g_literal_elem = l->elem;
        }
        if (n->right) {
            gen_bind(n->right, t);
            g_literal_elem = TYPE_UNKNOWN;
            var_store(l, RAX);
        } else {
            e_xor_r_r(T, RAX, RAX);
            var_store(l, RAX);
        }
        break;
    }

    case AST_ASSIGN_STMT: {
        const char *op = n->value ? n->value : "=";
        int is_plain = (strcmp(op, "=") == 0);

        /* arr[i] or obj[k] */
        if (n->left && n->left->type == AST_ARRAY_ACCESS) {
            ASTNode *acc = n->left;
            if (ty(acc->left) == TYPE_OBJECT || infer_expr_type(acc->left) == TYPE_OBJECT) {
                gen_obj_base_and_key(acc);
                e_push(T, RDI); e_push(T, RSI);
                if (is_plain) {
                    DataType vt = ty(n->right);
                    gen_expr_with_vk(n->right, vt);
                    e_mov_r_r(T, RCX, RDX);
                    e_mov_r_r(T, RDX, RAX);
                } else {
                    e_mov_r_mem(T, RDI, RSP, 8);
                    e_mov_r_mem(T, RSI, RSP, 0);
                    nc_call_rt(C, RT_OBJ_GET);
                    e_push(T, RAX);
                    DataType out_t = TYPE_INT;
                    gen_compound_rhs(op, acc, ty(acc), n->right, &out_t);
                    e_mov_r_imm64(T, RCX, (uint64_t)vk_from_type(out_t));
                    e_mov_r_r(T, RDX, RAX);
                }
                e_pop(T, RSI); e_pop(T, RDI);
                e_push(T, RDX);
                nc_call_rt(C, RT_OBJ_SET);
                e_pop(T, RAX);
                break;
            }
            if (concrete(ty(acc->left)) != TYPE_ARRAY) {
                nc_fail(C, "indexed assignment needs an array (line %d)", n->line);
                break;
            }
            DataType elem = elem_type_of(acc->left);
            gen_expr(acc->left);
            e_push(T, RAX);                      /* arr */
            gen_as(acc->right, TYPE_INT);
            e_push(T, RAX);                      /* idx */
            if (is_plain) {
                gen_expr_with_vk(n->right, elem);
                e_mov_r_r(T, RCX, RDX);
                e_mov_r_r(T, RDX, RAX);
            } else {
                e_mov_r_mem(T, RDI, RSP, 8);
                e_mov_r_mem(T, RSI, RSP, 0);
                nc_call_rt(C, RT_ARR_GET);
                e_push(T, RAX);
                DataType out_t = elem;
                gen_compound_rhs(op, acc, elem, n->right, &out_t);
                e_mov_r_imm64(T, RCX, (uint64_t)vk_from_type(out_t));
                e_mov_r_r(T, RDX, RAX);
            }
            e_pop(T, RSI);
            e_pop(T, RDI);
            e_push(T, RDX);
            nc_call_rt(C, RT_ARR_SET);
            e_pop(T, RAX);
            break;
        }

        /* obj.field = v or compound */
        if (n->left && n->left->type == AST_MEMBER_ACCESS &&
            (ty(n->left->left) == TYPE_OBJECT || infer_expr_type(n->left->left) == TYPE_OBJECT)) {
            const char *key = n->left->value;
            if (!key) { nc_fail(C, "member assignment needs a name (line %d)", n->line); break; }
            Local *ol = (n->left->left && n->left->left->type == AST_IDENTIFIER)
                        ? loc_find(n->left->left->value) : NULL;

            /* Fused single-lookup in-place integer add/sub:
               obj.k = obj.k +/- delta  OR  obj.k +=/-= delta */
            if (ol && ol->reg >= 0 && ty(n->left) != TYPE_STRING && ty(n->left) != TYPE_FLOAT) {
                ASTNode *delta = NULL;
                int is_sub = 0;
                if (is_plain && n->right && n->right->type == AST_BINARY_EXPR && n->right->value &&
                    (!strcmp(n->right->value, "+") || !strcmp(n->right->value, "-"))) {
                    ASTNode *bl = n->right->left, *br = n->right->right;
                    int bl_same = (bl && bl->type == AST_MEMBER_ACCESS && bl->value &&
                                   strcmp(bl->value, key) == 0 && bl->left &&
                                   bl->left->type == AST_IDENTIFIER && bl->left->value &&
                                   strcmp(bl->left->value, ol->name) == 0);
                    int br_same = (!strcmp(n->right->value, "+") &&
                                   br && br->type == AST_MEMBER_ACCESS && br->value &&
                                   strcmp(br->value, key) == 0 && br->left &&
                                   br->left->type == AST_IDENTIFIER && br->left->value &&
                                   strcmp(br->left->value, ol->name) == 0);
                    if (bl_same && concrete(ty(br)) == TYPE_INT) {
                        delta = br; is_sub = (n->right->value[0] == '-');
                    } else if (br_same && concrete(ty(bl)) == TYPE_INT) {
                        delta = bl; is_sub = 0;
                    }
                } else if ((!strcmp(op, "+=") || !strcmp(op, "-=")) &&
                           concrete(ty(n->right)) == TYPE_INT) {
                    delta = n->right; is_sub = (op[0] == '-');
                }
                if (delta) {
                    int64_t dimm = 0;
                    if (try_const_int(delta, &dimm)) {
                        e_mov_r_imm(T, RDX, (uint64_t)(is_sub ? -dimm : dimm));
                    } else {
                        gen_as(delta, TYPE_INT);
                        if (is_sub) e_neg_r(T, RAX);
                        e_mov_r_r(T, RDX, RAX);
                    }
                    e_mov_r_r(T, RDI, ol->reg);
                    nc_load_cstr(C, RSI, key);
                    nc_call_rt(C, RT_OBJ_ADD_INT);
                    break;
                }
            }

            if (is_plain && ol && ol->reg >= 0) {
                DataType vt = ty(n->right);
                gen_expr_with_vk(n->right, vt);
                e_mov_r_r(T, RCX, RDX);
                e_mov_r_r(T, RDX, RAX);
                e_mov_r_r(T, RDI, ol->reg);
                nc_load_cstr(C, RSI, key);
                nc_call_rt(C, RT_OBJ_SET);
                break;
            }
            gen_obj_base_and_key(n->left);
            e_push(T, RDI); e_push(T, RSI);
            if (is_plain) {
                DataType vt = ty(n->right);
                gen_expr_with_vk(n->right, vt);
                e_mov_r_r(T, RCX, RDX);
                e_mov_r_r(T, RDX, RAX);
            } else {
                e_mov_r_mem(T, RDI, RSP, 8);
                e_mov_r_mem(T, RSI, RSP, 0);
                nc_call_rt(C, RT_OBJ_GET);
                e_push(T, RAX);
                DataType out_t = TYPE_INT;
                gen_compound_rhs(op, n->left, ty(n->left), n->right, &out_t);
                e_mov_r_imm64(T, RCX, (uint64_t)vk_from_type(out_t));
                e_mov_r_r(T, RDX, RAX);
            }
            e_pop(T, RSI); e_pop(T, RDI);
            e_push(T, RDX);
            nc_call_rt(C, RT_OBJ_SET);
            e_pop(T, RAX);
            break;
        }

        const char *name = (n->left && n->left->type == AST_IDENTIFIER) ? n->left->value : n->value;
        if (!name) {
            nc_fail(C, "only assignment to a plain variable is supported (line %d)", n->line);
            break;
        }
        if (is_plain) {
            gen_assign_to(name, n->right, n->line);
        } else {
            Local *l = loc_find(name);
            if (!l) {
                nc_fail(C, "assignment to undeclared '%s' (line %d)", name, n->line);
                break;
            }
            if (l->reg >= 0 && concrete(l->type) == TYPE_INT &&
                concrete(ty(n->right)) == TYPE_INT &&
                (!strcmp(op, "+=") || !strcmp(op, "-=") || !strcmp(op, "*=") ||
                 !strcmp(op, "&=") || !strcmp(op, "|=") || !strcmp(op, "^="))) {
                int64_t rimm = 0;
                if (try_const_int(n->right, &rimm) && fits_i32(rimm)) {
                    if (!strcmp(op, "+="))      e_add_r_imm(T, l->reg, (int32_t)rimm);
                    else if (!strcmp(op, "-=")) e_sub_r_imm(T, l->reg, (int32_t)rimm);
                    else if (!strcmp(op, "*=")) e_imul_r_r_imm(T, l->reg, l->reg, (int32_t)rimm);
                    else if (!strcmp(op, "&=")) e_and_r_imm(T, l->reg, (int32_t)rimm);
                    else if (!strcmp(op, "|=")) e_or_r_imm(T, l->reg, (int32_t)rimm);
                    else                        e_xor_r_imm(T, l->reg, (int32_t)rimm);
                    break;
                }
                Local *rl = simple_int_local(n->right);
                int rhs_r = RAX;
                if (rl && rl->reg >= 0) rhs_r = rl->reg;
                else gen_as(n->right, TYPE_INT);
                if (!strcmp(op, "+="))      e_add_r_r(T, l->reg, rhs_r);
                else if (!strcmp(op, "-=")) e_sub_r_r(T, l->reg, rhs_r);
                else if (!strcmp(op, "*=")) e_imul_r_r(T, l->reg, rhs_r);
                else if (!strcmp(op, "&=")) e_and_r_r(T, l->reg, rhs_r);
                else if (!strcmp(op, "|=")) e_or_r_r(T, l->reg, rhs_r);
                else                        e_xor_r_r(T, l->reg, rhs_r);
                break;
            }
            var_load(RAX, l);
            e_push(T, RAX);
            DataType out_t = l->type;
            gen_compound_rhs(op, n->left, l->type, n->right, &out_t);
            var_store(l, RAX);
        }
        break;
    }

    case AST_IF_STMT:    gen_if(n);    break;
    case AST_WHILE_STMT: gen_while(n); break;
    case AST_DO_WHILE_STMT: gen_do_while(n); break;
    case AST_SWITCH_STMT: gen_switch(n); break;
    case AST_FOR_STMT:   gen_for(n);   break;
    case AST_RETURN_STMT: gen_return(n); break;

    case AST_BREAK_STMT:
        if (!F.loop) { nc_fail(C, "break outside a loop or switch (line %d)", n->line); break; }
        push_site(&F.loop->brk, &F.loop->nbrk, &F.loop->cbrk, e_jmp(T));
        break;

    case AST_CONTINUE_STMT: {
        LoopCtx *l = F.loop;
        while (l && l->is_switch) l = l->prev;
        if (!l) { nc_fail(C, "continue outside a loop (line %d)", n->line); break; }
        push_site(&l->cont, &l->ncont, &l->ccont, e_jmp(T));
        break;
    }

    case AST_CALL_EXPR:
    case AST_UNARY_EXPR:
    case AST_BINARY_EXPR:
    case AST_ARRAY_ACCESS:
    case AST_MEMBER_ACCESS:
        gen_expr(n);
        break;

    case AST_FFI_DECL:
        nc_fail(C, "FFI requires dynamic linking (C backend) (line %d)", n->line);
        break;

    default:
        fail_unsupported(n, "statement");
        break;
    }
}

/* ----------------------------------------------------------------
   Function emission
   ----------------------------------------------------------------
   Frame size is patched in place once the whole body has been walked so
   functions with arbitrarily many local variables/slots work without limit. */

static void reset_fn(DataType ret, int nullable) {
    for (int i = 0; i < F.nloc; i++) free(F.locals[i].name);
    free(F.locals); free(F.rets);
    memset(&F, 0, sizeof(F));
    F.ret_type     = ret;
    F.ret_nullable = nullable;
}

static int count_ast_locals(ASTNode *n, int skip_fn_decls) {
    if (!n) return 0;
    if (skip_fn_decls && n->type == AST_FUNCTION_DECL) return 0;
    int c = 0;
    if (n->type == AST_VAR_DECL || n->type == AST_CONST_DECL || n->type == AST_FOR_STMT)
        c++;
    c += count_ast_locals(n->left, skip_fn_decls);
    c += count_ast_locals(n->right, skip_fn_decls);
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++)
            c += count_ast_locals(n->children[i], skip_fn_decls);
        if (n->body && n->children[0] != n->body) {
            for (ASTNode *s = n->body; s; s = s->next)
                c += count_ast_locals(s, skip_fn_decls);
        }
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next)
            c += count_ast_locals(s, skip_fn_decls);
    }
    return c;
}

/* Helper: match `self(param - d)` where d is a positive constant int. */
static int match_self_sub_call(ASTNode *e, const char *fn_name, const char *param_name,
                               int64_t *out_d) {
    if (!e || e->type != AST_CALL_EXPR || !e->value || strcmp(e->value, fn_name) != 0 ||
        e->child_count != 1)
        return 0;
    ASTNode *arg = e->children[0];
    if (!arg || arg->type != AST_BINARY_EXPR || !arg->value || strcmp(arg->value, "-") != 0)
        return 0;
    if (!arg->left || arg->left->type != AST_IDENTIFIER || !arg->left->value ||
        strcmp(arg->left->value, param_name) != 0)
        return 0;
    int64_t d = 0;
    if (!try_const_int(arg->right, &d) || d < 1 || d > 1000000) return 0;
    *out_d = d;
    return 1;
}

/* Associative self-recursive binary-addition tail-accumulator transform + frameless base exit:
     fn f(p) { if (p <= C) return base; return f(p - d1) + f(p - d2) }
   Eliminates the second recursive call via a tail accumulator loop, skips stack prologue
   entirely for base cases (p <= C + d1), and cuts call count by >5x. */
static int try_emit_recursive_binadd_fn(ASTNode *fn, const char *name, DataType ret) {
    if (!fn || !fn->body || fn->child_count != 1 || ret != TYPE_INT) return 0;
    ASTNode *pnode = fn->children[0];
    if (!pnode || !pnode->value) return 0;
    DataType pt = pnode->data_type;
    if (pt == TYPE_FLOAT || pt == TYPE_STRING || pt == TYPE_ARRAY || pt == TYPE_OBJECT)
        return 0;
    const char *pname = pnode->value;

    ASTNode *s1 = block_first(fn->body);
    if (!s1 || s1->type != AST_IF_STMT || s1->right != NULL || !s1->next) return 0;
    ASTNode *s2 = s1->next;
    if (s2->next != NULL || s2->type != AST_RETURN_STMT) return 0;

    /* s1: if (p <= C) { return base } (or p < C) */
    ASTNode *cond = s1->condition;
    if (!cond || cond->type != AST_BINARY_EXPR || !cond->value) return 0;
    if (!cond->left || cond->left->type != AST_IDENTIFIER || !cond->left->value ||
        strcmp(cond->left->value, pname) != 0)
        return 0;
    int64_t c_imm = 0;
    if (!try_const_int(cond->right, &c_imm)) return 0;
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
    } else if (!try_const_int(be, &base_k) || !fits_i32(base_k) || !fits_i32(base_k * 2)) {
        return 0;
    }

    /* s2: return f(p - d1) + f(p - d2) */
    ASTNode *re = s2->right ? s2->right : (s2->left ? s2->left : s2->body);
    if (!re || re->type != AST_BINARY_EXPR || !re->value || strcmp(re->value, "+") != 0)
        return 0;
    int64_t d1 = 0, d2 = 0;
    if (!match_self_sub_call(re->left, name, pname, &d1) ||
        !match_self_sub_call(re->right, name, pname, &d2))
        return 0;
    if (d1 > d2) { int64_t tmp = d1; d1 = d2; d2 = tmp; }

    /* Compile-time 16-entry partial-evaluation table for (c_le + 1 .. c_le + 16).
       General for any linear 2-term recurrence with constant or identity base case. */
    uint64_t tbl[16];
    for (int k = 0; k < 16; k++) {
        int64_t p = c_le + 1 + k;
        int64_t p1 = p - d1, p2 = p - d2;
        uint64_t v1 = (p1 <= c_le) ? (uint64_t)(base_is_param ? p1 : base_k) : tbl[p1 - (c_le + 1)];
        uint64_t v2 = (p2 <= c_le) ? (uint64_t)(base_is_param ? p2 : base_k) : tbl[p2 - (c_le + 1)];
        tbl[k] = v1 + v2;
    }
    size_t tbl_off = nc_intern(C, tbl, sizeof(tbl));

    nc_define_fn(C, name);
    /* Frameless fast path 1: p <= c_le (zero stack traffic) */
    e_cmp_r_imm(T, RDI, (int32_t)c_le);
    size_t not_base1 = e_jcc(T, CC_G);
    if (base_is_param) e_mov_r_r(T, RAX, RDI);
    else               e_mov_r_imm(T, RAX, (uint64_t)base_k);
    e_ret(T);

    /* Frameless fast path 2: c_le < p <= c_le + 16 (O(1) table lookup, zero calls!) */
    here(not_base1);
    e_cmp_r_imm(T, RDI, (int32_t)(c_le + 16));
    size_t do_rec = e_jcc(T, CC_G);
    nc_load_data(C, RAX, tbl_off);
    e_lea_r_mem(T, RCX, RDI, -(int32_t)(c_le + 1));
    e_mov_r_mem_sib8(T, RAX, RAX, RCX);
    e_ret(T);

    /* Recursive tail-accumulator loop: while (rbx > c_le + 16) { r12 += f(rbx - d1); rbx -= d2; } */
    here(do_rec);
    e_push(T, RBX);
    e_push(T, R12);
    e_sub_r_imm(T, RSP, 8);
    e_mov_r_r(T, RBX, RDI);
    e_xor_r_r(T, R12, R12);

    size_t loop_top = C->text.len;
    e_lea_r_mem(T, RDI, RBX, -(int32_t)d1);
    nc_call_fn(C, name);
    e_add_r_r(T, R12, RAX);
    e_sub_r_imm(T, RBX, (int32_t)d2);
    e_cmp_r_imm(T, RBX, (int32_t)(c_le + 16));
    size_t loop_back = e_jcc(T, CC_G);
    e_patch_rel32(T, loop_back, loop_top);

    e_cmp_r_imm(T, RBX, (int32_t)c_le);
    size_t end_base1 = e_jcc(T, CC_LE);
    nc_load_data(C, RAX, tbl_off);
    e_lea_r_mem(T, RCX, RBX, -(int32_t)(c_le + 1));
    e_mov_r_mem_sib8(T, RAX, RAX, RCX);
    e_add_r_r(T, R12, RAX);
    size_t done = e_jmp(T);

    here(end_base1);
    if (base_is_param) e_add_r_r(T, R12, RBX);
    else               e_add_r_imm(T, R12, (int32_t)base_k);

    here(done);
    e_mov_r_r(T, RAX, R12);
    e_add_r_imm(T, RSP, 8);
    e_pop(T, R12);
    e_pop(T, RBX);
    e_ret(T);
    return 1;
}

static void emit_function(ASTNode *fn, const char *name) {
    DataType ret = concrete(fn && fn->data_type != TYPE_VOID
                            ? fn->data_type : TYPE_INT);
    if (try_emit_recursive_binadd_fn(fn, name, ret)) return;

    reset_fn(ret, fn && fn->value ? function_is_nullable(fn->value) : 0);

    int budget = fn ? fn->child_count + count_ast_locals(fn->body, 1) : 0;
    if (budget > 5) budget = 5;
    F.nsaved = budget;

    nc_define_fn(C, name);
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    for (int i = 0; i < F.nsaved; i++) e_push(T, CALLEE_REGS[i]);
    size_t frame_site = e_sub_r_imm32_patch(T, RSP);

    if (fn) {
        for (int i = 0; i < fn->child_count; i++) {
            ASTNode *p = fn->children[i];
            Local *l = loc_declare(p->value, concrete(p->data_type));
            l->type = p->data_type != TYPE_UNKNOWN ? concrete(p->data_type)
                                                   : TYPE_UNKNOWN;
            if (l->type == TYPE_ARRAY && p->elem_type != TYPE_UNKNOWN)
                l->elem = p->elem_type;
            if (i < 6) {
                var_store(l, ARG_REGS[i]);
            } else {
                e_mov_r_mem(T, RAX, RBP, 16 + 8 * (i - 6));
                var_store(l, RAX);
            }
        }
        gen_block(fn->body);
    }

    if (F.ret_type == TYPE_FLOAT && F.ret_nullable)
        e_mov_r_imm64(T, RAX, NULL_F64);
    else
        e_xor_r_r(T, RAX, RAX);

    for (int i = 0; i < F.nrets; i++) e_patch_rel32(T, F.rets[i], C->text.len);
    {
        uint32_t total_bytes = (uint32_t)(((F.nsaved + F.peak) * 8 + 15) & ~15);
        uint32_t frame_bytes = total_bytes - (uint32_t)(F.nsaved * 8);
        memcpy(T->data + frame_site, &frame_bytes, 4);
    }

    if (F.nsaved > 0) {
        e_lea_r_mem(T, RSP, RBP, -8 * F.nsaved);
        for (int i = F.nsaved - 1; i >= 0; i--) e_pop(T, CALLEE_REGS[i]);
        e_pop(T, RBP);
    } else {
        e_leave(T);
    }
    e_ret(T);
    reset_fn(TYPE_INT, 0);
}

/* Emits everything that is not a function declaration as the program body. */
static void emit_main(ASTNode *program) {
    reset_fn(TYPE_INT, 0);
    int budget = count_ast_locals(program, 1);
    if (budget > 5) budget = 5;
    F.nsaved = budget;

    nc_define_fn(C, "__sub_main");
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    for (int i = 0; i < F.nsaved; i++) e_push(T, CALLEE_REGS[i]);
    size_t frame_site = e_sub_r_imm32_patch(T, RSP);

    for (ASTNode *s = block_first(program); s; s = s->next)
        if (s->type != AST_FUNCTION_DECL) gen_stmt(s);

    e_xor_r_r(T, RAX, RAX);
    for (int i = 0; i < F.nrets; i++) e_patch_rel32(T, F.rets[i], C->text.len);
    {
        uint32_t total_bytes = (uint32_t)(((F.nsaved + F.peak) * 8 + 15) & ~15);
        uint32_t frame_bytes = total_bytes - (uint32_t)(F.nsaved * 8);
        memcpy(T->data + frame_site, &frame_bytes, 4);
    }
    if (F.nsaved > 0) {
        e_lea_r_mem(T, RSP, RBP, -8 * F.nsaved);
        for (int i = F.nsaved - 1; i >= 0; i--) e_pop(T, CALLEE_REGS[i]);
        e_pop(T, RBP);
    } else {
        e_leave(T);
    }
    e_ret(T);
    reset_fn(TYPE_INT, 0);
}

/* ----------------------------------------------------------------
   Entry point
   ---------------------------------------------------------------- */

static int ast_refs_name(ASTNode *n, const char *name) {
    if (!n || !name) return 0;
    if (n->type != AST_LITERAL && n->value && strcmp(n->value, name) == 0)
        return 1;
    if (ast_refs_name(n->left, name) || ast_refs_name(n->right, name) ||
        ast_refs_name(n->condition, name))
        return 1;
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++)
            if (ast_refs_name(n->children[i], name)) return 1;
        if (n->body && n->children[0] != n->body) {
            for (ASTNode *s = n->body; s; s = s->next)
                if (ast_refs_name(s, name)) return 1;
        }
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next)
            if (ast_refs_name(s, name)) return 1;
    }
    return 0;
}

static int any_fn_refs_name(const char *name) {
    if (!name) return 0;
    for (int i = 0; i < g_nfns; i++) {
        if (g_fns[i].decl && ast_refs_name(g_fns[i].decl->body, name))
            return 1;
    }
    return 0;
}

/* Give every top-level variable referenced by user functions a BSS cell.
   Top-level variables used ONLY in main stay local so they get register-allocated. */
static void globals_bind(ASTNode *program) {
    Globals g;
    globals_collect(&g_globals, program);
    g = g_globals;
    NGLOB = 0;
    for (int i = 0; i < g.count; i++) {
        if (!globals_is_first(&g, i)) continue;
        ASTNode *d = g.decls[i];
        if (!d->value || !any_fn_refs_name(d->value)) continue;
        if (NGLOB >= X64_G_GLOBAL_N) {
            nc_fail(C, "'%s' is global number %d; the native backend supports %d",
                    d->value ? d->value : "?", NGLOB + 1, X64_G_GLOBAL_N);
            return;
        }
        DataType t = d->data_type;
        if (t == TYPE_UNKNOWN || t == TYPE_AUTO || t == TYPE_NULL) t = infer_expr_type(d->right);
        if (t == TYPE_UNKNOWN || t == TYPE_AUTO || t == TYPE_NULL) {
            ASTNode probe; memset(&probe, 0, sizeof(probe));
            probe.type = AST_IDENTIFIER; probe.value = d->value; probe.data_type = t;
            DataType it = infer_expr_type(&probe);
            if (it != TYPE_UNKNOWN && it != TYPE_AUTO && it != TYPE_NULL) t = it;
        }
        Local *l = &GLOB[NGLOB];
        l->name    = strdup(d->value ? d->value : "_");
        l->slot    = NGLOB;
        l->type    = concrete(t);
        l->global  = 1;
        l->reg     = -1;
        l->reg_idx = -1;
        DataType elem = infer_elem_type_of_var(d->value);
        l->elem = (elem != TYPE_UNKNOWN) ? elem : infer_elem_type(d->right);
        NGLOB++;
    }
}

static int x64_native_compile_os(ASTNode *program, const char *out_path,
                                 char *err, size_t err_size, int os) {
    NCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.os = os;
    buf_init(&ctx.text);
    buf_init(&ctx.rodata);
    C = &ctx;

    memset(&F, 0, sizeof(F));
    g_fns = NULL; g_nfns = g_cfns = 0;
    fn_ht_reset();
    g_native_class_count = 0;
    native_classes_collect(program);
    fn_register(program);
    globals_bind(program);

    if (os == X64_OS_WINDOWS) {
        /* Windows PE32+ entry stub:
           align stack + 32B shadow space, enable UTF-8 console output,
           cache stdout/stderr HANDLEs, reserve 64 MB VirtualAlloc heap,
           run __sub_main, and ExitProcess(0). */
        e_push(T, RBP);
        e_mov_r_r(T, RBP, RSP);
        e_and_r_imm(T, RSP, -16);
        e_sub_r_imm(T, RSP, 32);

        e_mov_r_imm(T, RCX, 65001);
        nc_call_win(C, WIN_SET_CONSOLE_OUTPUT_CP);

        e_mov_r_imm64(T, RCX, (uint64_t)(int64_t)-11); /* STD_OUTPUT_HANDLE */
        nc_call_win(C, WIN_GET_STD_HANDLE);
        nc_load_bss(C, R11, WIN_BSS_STDOUT);
        e_mov_mem_r(T, R11, 0, RAX);

        e_mov_r_imm64(T, RCX, (uint64_t)(int64_t)-12); /* STD_ERROR_HANDLE */
        nc_call_win(C, WIN_GET_STD_HANDLE);
        nc_load_bss(C, R11, WIN_BSS_STDERR);
        e_mov_mem_r(T, R11, 0, RAX);

        e_xor_r_r(T, RCX, RCX);
        e_mov_r_imm(T, RDX, WIN_HEAP_CHUNK_SIZE);
        e_mov_r_imm(T, R8, 0x3000);                    /* MEM_COMMIT | MEM_RESERVE */
        e_mov_r_imm(T, R9, 0x04);                      /* PAGE_READWRITE */
        nc_call_win(C, WIN_VIRTUAL_ALLOC);
        nc_load_bss(C, R11, WIN_BSS_HEAPPTR);
        e_mov_mem_r(T, R11, 0, RAX);
        e_mov_r_imm(T, RDX, WIN_HEAP_CHUNK_SIZE);
        e_add_r_r(T, RAX, RDX);
        e_mov_mem_r(T, R11, 8, RAX);                   /* WIN_BSS_HEAPEND */

        nc_call_fn(C, "__sub_main");

        e_xor_r_r(T, RCX, RCX);
        nc_call_win(C, WIN_EXIT_PROCESS);
    } else {
        /* Linux / Android ELF64 entry stub at offset 0: capture startup
           argc/argv/envp from [RSP], point the bump heap at BSS, run main, exit. */
        e_mov_r_mem(T, RAX, RSP, 0);               /* RAX = argc */
        nc_load_bss(C, R11, 8);                    /* X64_G_ARGC */
        e_mov_mem_r(T, R11, 0, RAX);
        e_mov_r_r(T, RCX, RSP);
        e_add_r_imm(T, RCX, 8);                    /* RCX = argv */
        nc_load_bss(C, R11, 16);                   /* X64_G_ARGV */
        e_mov_mem_r(T, R11, 0, RCX);
        e_add_r_imm(T, RAX, 1);
        e_shl_r_imm8(T, RAX, 3);
        e_add_r_r(T, RCX, RAX);                    /* RCX = envp */
        nc_load_bss(C, R11, 24);                   /* X64_G_ENVP */
        e_mov_mem_r(T, R11, 0, RCX);

        nc_load_bss(C, R11, 0);                    /* X64_G_HEAPPTR */
        e_mov_r_imm64(T, RAX, X64_HEAP_START);
        e_mov_mem_r(T, R11, 0, RAX);
        nc_call_fn(C, "__sub_main");
        e_mov_r_imm64(T, RAX, 231);                /* sys_exit_group */
        e_xor_r_r(T, RDI, RDI);
        e_syscall(T);
    }

    nc_emit_runtime(C);

    for (int i = 0; i < g_nfns; i++)
        emit_function(g_fns[i].decl, g_fns[i].name);
    emit_main(program);

    for (int i = 0; i < NGLOB; i++) free(GLOB[i].name);
    NGLOB = 0;

    size_t rodata_off = ctx.text.len;
    buf_bytes(&ctx.text, ctx.rodata.data, ctx.rodata.len);
    nc_resolve(C, rodata_off);

    int rc = 0;
    if (ctx.failed) {
        if (err && err_size) snprintf(err, err_size, "%s", ctx.err);
        rc = 1;
    } else if (os == X64_OS_WINDOWS) {
        PeAddrFix *df = ctx.dfix_n ? malloc((size_t)ctx.dfix_n * sizeof(PeAddrFix)) : NULL;
        PeAddrFix *bf = ctx.bfix_n ? malloc((size_t)ctx.bfix_n * sizeof(PeAddrFix)) : NULL;
        PeIatFix  *wf = ctx.winfix_n ? malloc((size_t)ctx.winfix_n * sizeof(PeIatFix)) : NULL;
        for (int i = 0; i < ctx.dfix_n; i++) { df[i].site = ctx.dfix[i].site; df[i].off = ctx.dfix[i].off; }
        for (int i = 0; i < ctx.bfix_n; i++) { bf[i].site = ctx.bfix[i].site; bf[i].off = ctx.bfix[i].off; }
        for (int i = 0; i < ctx.winfix_n; i++) { wf[i].site = ctx.winfix[i].site; wf[i].id = ctx.winfix[i].id; }
        if (pe64_write(out_path, &ctx.text, 0, rodata_off,
                       df, ctx.dfix_n, bf, ctx.bfix_n, wf, ctx.winfix_n) != 0) {
            if (err && err_size)
                snprintf(err, err_size, "could not write %s", out_path);
            rc = 1;
        }
        free(df); free(bf); free(wf);
    } else if (os == X64_OS_ANDROID) {
        if (elf64_write_android(out_path, &ctx.text, 0) != 0) {
            if (err && err_size)
                snprintf(err, err_size, "could not write %s", out_path);
            rc = 1;
        }
    } else if (elf64_write(out_path, &ctx.text, 0) != 0) {
        if (err && err_size)
            snprintf(err, err_size, "could not write %s", out_path);
        rc = 1;
    }

    for (int i = 0; i < g_nfns; i++) free(g_fns[i].name);
    free(g_fns); g_fns = NULL; g_nfns = g_cfns = 0;
    reset_fn(TYPE_INT, 0);
    buf_free(&ctx.text);
    buf_free(&ctx.rodata);
    for (int i = 0; i < ctx.fnfix_n; i++) free(ctx.fnfix[i].name);
    for (int i = 0; i < ctx.fns_n;   i++) free(ctx.fns[i].name);
    free(ctx.rtfix); free(ctx.fnfix); free(ctx.fns);
    free(ctx.dfix);  free(ctx.bfix);  free(ctx.winfix);
    C = NULL;
    return rc;
}

int x64_native_compile(ASTNode *program, const char *out_path,
                       char *err, size_t err_size) {
    return x64_native_compile_os(program, out_path, err, err_size, X64_OS_LINUX);
}

int x64_native_compile_windows(ASTNode *program, const char *out_path,
                               char *err, size_t err_size) {
    return x64_native_compile_os(program, out_path, err, err_size, X64_OS_WINDOWS);
}

int x64_native_compile_android(ASTNode *program, const char *out_path,
                               char *err, size_t err_size) {
    return x64_native_compile_os(program, out_path, err, err_size, X64_OS_ANDROID);
}
