/* ============================================================
   SUB Language Bytecode Virtual Machine
   Computed-goto stack VM with superinstructions, inline object
   property caches, amortized O(1) string appends, and
   zero-allocation call frames.
   ============================================================ */

#define _GNU_SOURCE
#include "vm.h"
#include "windows_compat.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <limits.h>

static int g_vm_enabled = 1;

void vm_set_enabled(int enabled) {
    g_vm_enabled = enabled ? 1 : 0;
}

/* ================================================================
   Bytecode Representation
   ================================================================ */

typedef enum {
    OP_NOP = 0,
    OP_HALT,
    OP_POP,
    OP_DUP,
    OP_NULL,
    OP_TRUE,
    OP_FALSE,
    OP_INT_IMM,          /* push int64(imm) */
    OP_CONST,            /* push consts[a] (copied if heap) */
    OP_GET_LOCAL,        /* push bp[a] */
    OP_SET_LOCAL,        /* bp[a] = peek(0) */
    OP_SET_LOCAL_POP,    /* bp[a] = pop() */
    OP_GET_GLOBAL,       /* push globals[a] */
    OP_SET_GLOBAL,       /* globals[a] = peek(0) */
    OP_SET_GLOBAL_POP,   /* globals[a] = pop() */

    /* Arithmetic & bitwise */
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_DIV,
    OP_MOD,
    OP_POW,
    OP_BAND,
    OP_BOR,
    OP_BXOR,
    OP_SHL,
    OP_SHR,
    OP_NEG,
    OP_POS,
    OP_NOT,
    OP_BNOT,

    /* Comparisons */
    OP_EQ,
    OP_NE,
    OP_LT,
    OP_LE,
    OP_GT,
    OP_GE,

    /* Control flow */
    OP_JMP,              /* ip = imm */
    OP_JMP_FALSE,        /* if (!truthy(pop())) ip = imm */
    OP_JMP_TRUE,         /* if (truthy(pop())) ip = imm */
    OP_JMP_FALSE_KEEP,   /* if (!truthy(peek())) ip = imm */
    OP_JMP_TRUE_KEEP,    /* if (truthy(peek())) ip = imm */

    /* Superinstructions for hot loops & recursion */
    OP_LOCAL_ADD_IMM,    /* bp[a] += imm (fast int, fallback general) */
    OP_LOCAL_ADD_LOCAL,  /* bp[a] += bp[b] */
    OP_GLOBAL_ADD_IMM,   /* globals[a] += imm */
    OP_GLOBAL_ADD_GLOBAL,/* globals[a] += globals[b] */
    OP_PUSH_LOCAL_SUB_IMM, /* push bp[a] - imm */
    OP_PUSH_LOCAL_ADD_IMM, /* push bp[a] + imm */
    OP_JMP_GE_LOCAL_IMM, /* if (bp[a] >= imm) ip = c (int fast path) */
    OP_JMP_GT_LOCAL_IMM, /* if (bp[a] > imm) ip = c */
    OP_JMP_GE_GLOBAL_IMM,/* if (globals[a] >= imm) ip = c */
    OP_JMP_GT_GLOBAL_IMM,/* if (globals[a] > imm) ip = c */
    OP_RET_LOCAL,        /* return bp[a] */
    OP_STR_APPEND_LOCAL, /* bp[a] = bp[a] + pop() (in-place growable fast path) */
    OP_STR_APPEND_GLOBAL,/* globals[a] = globals[a] + pop() */

    /* Calls & returns */
    OP_CALL_FN,          /* call funcs[a] with b args */
    OP_CALL_BUILTIN,     /* call builtin consts[a].sv with b args */
    OP_CALL_METHOD,      /* call method consts[a].sv on receiver with b args */
    OP_CALL_VAL,         /* call function value at sp[-b-1] with b args */
    OP_RET,              /* return pop() */
    OP_RET_NULL,         /* return null */

    /* Collections, indexing, properties, classes */
    OP_MAKE_ARRAY,       /* make array from top a values */
    OP_MAKE_OBJECT,      /* make object from top a (key,val) pairs */
    OP_INDEX_GET,        /* pop idx, pop container -> push elem */
    OP_INDEX_SET,        /* pop val, pop idx, pop container -> push val */
    OP_PROP_GET,         /* pop obj -> push obj.(consts[a].sv); b = IC slot */
    OP_PROP_SET,         /* pop val, pop obj -> set obj.(consts[a].sv) = val, push val; b = IC slot */
    OP_PROP_ADD_IMM,     /* obj.(consts[a].sv) += imm (for obj.x = obj.x + 1!); b = IC slot, c = is_global|slot? No: pop obj! */
    OP_ARRAY_PUSH,       /* pop val, pop arr -> array_push(arr, val) */
    OP_LEN,              /* pop val -> push len(val) */
    OP_ITER_LEN,         /* peek container -> push length (array or string), error otherwise */
    OP_ITER_GET,         /* pop idx, peek container -> push elem/char */
    OP_PRINT_ONE,        /* pop val -> print_val + '\n' (a=0 stdout, a=1 stderr) */
    OP_PRINTLN,          /* pop a vals -> space-separated + '\n' (b=0 stdout, b=1 stderr) */
    OP_CLASS_NEW,        /* call class constructor funcs[a] */
    OP_CLEAR_LOCALS,     /* release & null bp[a..b) on block/loop scope exit */

    OP_COUNT
} VmOp;

typedef struct {
    uint8_t  op;
    uint8_t  flags;
    uint16_t a;
    uint16_t b;
    uint16_t c;
    int32_t  imm;
} VmInst;

typedef struct {
    char   *name;
    int     param_count;
    int     local_count;   /* total local slots (params + locals + temps) */
    VmInst *code;
    int     code_len;
    int     code_cap;
    ASTNode *ast;          /* original AST_FUNCTION_DECL or AST_CLASS_DECL */
} VmFunc;

typedef struct {
    VmFunc *funcs;
    int     func_count;
    int     func_cap;

    SubVal *consts;
    int     const_count;
    int     const_cap;

    char  **global_names;
    int     global_count;
    int     global_cap;

    /* Map class ASTNode* -> constructor VmFunc index */
    ASTNode **class_asts;
    int      *class_ctors;
    int       class_count;
    int       class_cap;

    /* Fast hash table for function name lookup during compilation */
    int    *fn_ht;
    int     fn_ht_cap;

    /* Fast hash table for global name lookup during compilation */
    int    *glob_ht;
    int     glob_ht_cap;

    /* String constant interning hash table */
    int    *str_ht;
    int     str_ht_cap;
} VmProg;

static inline int vm_is_heap(ValType t) {
    return t == VAL_STRING || t == VAL_ARRAY || t == VAL_OBJECT;
}

static inline SubVal vm_make_int(long long v) {
    SubVal r; r.type = VAL_INT; r.iv = v; r.provenance = NULL; return r;
}

static inline SubVal vm_make_float(double v) {
    SubVal r; r.type = VAL_FLOAT; r.fv = v; r.provenance = NULL; return r;
}

static inline SubVal vm_make_bool(int v) {
    SubVal r; r.type = VAL_BOOL; r.bv = v ? 1 : 0; r.provenance = NULL; return r;
}

static inline SubVal vm_make_null(void) {
    SubVal r; r.type = VAL_NULL; r.iv = 0; r.provenance = NULL; return r;
}

static inline SubVal vm_make_str_owned(char *s) {
    SubVal r; r.type = VAL_STRING; r.sv = s; r.provenance = NULL; return r;
}

static inline SubVal vm_copy_fast(SubVal v) {
    if (!vm_is_heap(v.type)) return v;
    return interp_val_copy(v);
}

/* ================================================================
   In-place Growable String Accumulator Cache (8 slots)
   Makes `s = s + chunk` amortized O(1) without changing SubVal layout.
   ================================================================ */

#define STR_ACC_SLOTS 8
typedef struct {
    char  *ptr;
    size_t len;
    size_t cap;
} StrAccEntry;

static StrAccEntry g_str_acc[STR_ACC_SLOTS];

static inline void str_acc_invalidate(const char *ptr) {
    if (!ptr) return;
    for (int i = 0; i < STR_ACC_SLOTS; i++) {
        if (g_str_acc[i].ptr == ptr) {
            g_str_acc[i].ptr = NULL;
            return;
        }
    }
}

static inline void vm_free_fast(SubVal v) {
    if (!vm_is_heap(v.type)) return;
    if (v.type == VAL_STRING) str_acc_invalidate(v.sv);
    interp_val_free(v);
}

static void str_acc_clear(void) {
    memset(g_str_acc, 0, sizeof(g_str_acc));
}

static void str_acc_append_slot(SubVal *slot, SubVal rhs) {
    if (slot->type == VAL_STRING && rhs.type == VAL_STRING) {
        const char *rs = rhs.sv ? rhs.sv : "";
        size_t rlen = strlen(rs);
        if (rlen == 0) {
            vm_free_fast(rhs);
            return;
        }
        char *ls = slot->sv;
        int hit = -1;
        for (int i = 0; i < STR_ACC_SLOTS; i++) {
            if (g_str_acc[i].ptr == ls && ls != NULL) { hit = i; break; }
        }
        size_t llen, cap;
        if (hit >= 0) {
            llen = g_str_acc[hit].len;
            cap  = g_str_acc[hit].cap;
        } else {
            llen = ls ? strlen(ls) : 0;
            cap  = ls ? llen + 1 : 0;
        }
        size_t need = llen + rlen + 1;
        if (need > cap) {
            size_t ncap = cap < 64 ? 64 : cap * 2;
            while (ncap < need) ncap *= 2;
            char *ns = (char *)realloc(ls, ncap);
            if (!ns) {
                vm_free_fast(rhs);
                interp_runtime_error_msg("out of memory in string concatenation");
                return;
            }
            ls = ns;
            cap = ncap;
            slot->sv = ls;
        }
        memcpy(ls + llen, rs, rlen + 1);
        llen += rlen;
        if (hit < 0) {
            for (int i = 0; i < STR_ACC_SLOTS; i++) {
                if (!g_str_acc[i].ptr) { hit = i; break; }
            }
            if (hit < 0) hit = 0;
        }
        g_str_acc[hit].ptr = ls;
        g_str_acc[hit].len = llen;
        g_str_acc[hit].cap = cap;
        vm_free_fast(rhs);
        return;
    }

    /* General fallback: numeric or mixed string concat */
    if (slot->type == VAL_INT && rhs.type == VAL_INT) {
        slot->iv += rhs.iv;
        return;
    }
    if ((slot->type == VAL_INT || slot->type == VAL_FLOAT) &&
        (rhs.type == VAL_INT || rhs.type == VAL_FLOAT)) {
        double a = slot->type == VAL_FLOAT ? slot->fv : (double)slot->iv;
        double b = rhs.type == VAL_FLOAT ? rhs.fv : (double)rhs.iv;
        *slot = vm_make_float(a + b);
        return;
    }
    if (slot->type == VAL_STRING || rhs.type == VAL_STRING) {
        SubVal rs = (rhs.type == VAL_STRING) ? rhs : interp_val_to_str(rhs);
        if (rhs.type != VAL_STRING) vm_free_fast(rhs);
        if (slot->type != VAL_STRING) {
            SubVal ls = interp_val_to_str(*slot);
            vm_free_fast(*slot);
            *slot = ls;
        }
        str_acc_append_slot(slot, rs);
        return;
    }
    vm_free_fast(rhs);
    interp_runtime_error_msg("invalid operands for '+'");
}

/* ================================================================
   Hash Helper for Compiler Tables
   ================================================================ */

static uint32_t vm_hash_str(const char *s) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

static void prog_init(VmProg *p) {
    memset(p, 0, sizeof(*p));
    p->fn_ht_cap = 256;
    p->fn_ht = malloc((size_t)p->fn_ht_cap * sizeof(int));
    memset(p->fn_ht, -1, (size_t)p->fn_ht_cap * sizeof(int));

    p->glob_ht_cap = 256;
    p->glob_ht = malloc((size_t)p->glob_ht_cap * sizeof(int));
    memset(p->glob_ht, -1, (size_t)p->glob_ht_cap * sizeof(int));

    p->str_ht_cap = 256;
    p->str_ht = malloc((size_t)p->str_ht_cap * sizeof(int));
    memset(p->str_ht, -1, (size_t)p->str_ht_cap * sizeof(int));
}

static void prog_free(VmProg *p) {
    for (int i = 0; i < p->func_count; i++) {
        free(p->funcs[i].name);
        free(p->funcs[i].code);
    }
    free(p->funcs);
    for (int i = 0; i < p->const_count; i++)
        vm_free_fast(p->consts[i]);
    free(p->consts);
    for (int i = 0; i < p->global_count; i++)
        free(p->global_names[i]);
    free(p->global_names);
    free(p->class_asts);
    free(p->class_ctors);
    free(p->fn_ht);
    free(p->glob_ht);
    free(p->str_ht);
}

static int prog_add_const(VmProg *p, SubVal v) {
    if (v.type == VAL_STRING && v.sv) {
        if ((p->const_count + 1) * 2 >= p->str_ht_cap) {
            int ncap = p->str_ht_cap * 2;
            int *nht = malloc((size_t)ncap * sizeof(int));
            memset(nht, -1, (size_t)ncap * sizeof(int));
            for (int i = 0; i < p->const_count; i++) {
                if (p->consts[i].type == VAL_STRING && p->consts[i].sv) {
                    uint32_t sl = vm_hash_str(p->consts[i].sv) & (uint32_t)(ncap - 1);
                    while (nht[sl] >= 0) sl = (sl + 1) & (uint32_t)(ncap - 1);
                    nht[sl] = i;
                }
            }
            free(p->str_ht);
            p->str_ht = nht;
            p->str_ht_cap = ncap;
        }
        uint32_t mask = (uint32_t)(p->str_ht_cap - 1);
        uint32_t sl = vm_hash_str(v.sv) & mask;
        while (p->str_ht[sl] >= 0) {
            int idx = p->str_ht[sl];
            if (strcmp(p->consts[idx].sv, v.sv) == 0) {
                vm_free_fast(v);
                return idx;
            }
            sl = (sl + 1) & mask;
        }
        if (p->const_count >= p->const_cap) {
            int ncap = p->const_cap ? p->const_cap * 2 : 64;
            p->consts = realloc(p->consts, (size_t)ncap * sizeof(SubVal));
            p->const_cap = ncap;
        }
        int idx = p->const_count++;
        p->consts[idx] = v;
        p->str_ht[sl] = idx;
        return idx;
    }
    if (p->const_count >= p->const_cap) {
        int ncap = p->const_cap ? p->const_cap * 2 : 64;
        p->consts = realloc(p->consts, (size_t)ncap * sizeof(SubVal));
        p->const_cap = ncap;
    }
    int idx = p->const_count++;
    p->consts[idx] = v;
    return idx;
}

static int prog_intern_str(VmProg *p, const char *s) {
    return prog_add_const(p, vm_make_str_owned(strdup(s ? s : "")));
}

static int prog_find_global(VmProg *p, const char *name) {
    if (!name) return -1;
    uint32_t mask = (uint32_t)(p->glob_ht_cap - 1);
    uint32_t sl = vm_hash_str(name) & mask;
    while (p->glob_ht[sl] >= 0) {
        int idx = p->glob_ht[sl];
        if (strcmp(p->global_names[idx], name) == 0) return idx;
        sl = (sl + 1) & mask;
    }
    return -1;
}

static int prog_get_or_add_global(VmProg *p, const char *name) {
    int existing = prog_find_global(p, name);
    if (existing >= 0) return existing;
    if ((p->global_count + 1) * 2 >= p->glob_ht_cap) {
        int ncap = p->glob_ht_cap * 2;
        int *nht = malloc((size_t)ncap * sizeof(int));
        memset(nht, -1, (size_t)ncap * sizeof(int));
        for (int i = 0; i < p->global_count; i++) {
            uint32_t sl = vm_hash_str(p->global_names[i]) & (uint32_t)(ncap - 1);
            while (nht[sl] >= 0) sl = (sl + 1) & (uint32_t)(ncap - 1);
            nht[sl] = i;
        }
        free(p->glob_ht);
        p->glob_ht = nht;
        p->glob_ht_cap = ncap;
    }
    if (p->global_count >= p->global_cap) {
        int ncap = p->global_cap ? p->global_cap * 2 : 64;
        p->global_names = realloc(p->global_names, (size_t)ncap * sizeof(char *));
        p->global_cap = ncap;
    }
    int idx = p->global_count++;
    p->global_names[idx] = strdup(name);
    uint32_t mask = (uint32_t)(p->glob_ht_cap - 1);
    uint32_t sl = vm_hash_str(name) & mask;
    while (p->glob_ht[sl] >= 0) sl = (sl + 1) & mask;
    p->glob_ht[sl] = idx;
    return idx;
}

static int prog_find_func(VmProg *p, const char *name) {
    if (!name) return -1;
    uint32_t mask = (uint32_t)(p->fn_ht_cap - 1);
    uint32_t sl = vm_hash_str(name) & mask;
    while (p->fn_ht[sl] >= 0) {
        int idx = p->fn_ht[sl];
        if (strcmp(p->funcs[idx].name, name) == 0) return idx;
        sl = (sl + 1) & mask;
    }
    return -1;
}

static int prog_add_func(VmProg *p, const char *name, int param_count, ASTNode *ast, int register_name) {
    if (p->func_count >= p->func_cap) {
        int ncap = p->func_cap ? p->func_cap * 2 : 32;
        p->funcs = realloc(p->funcs, (size_t)ncap * sizeof(VmFunc));
        p->func_cap = ncap;
    }
    int idx = p->func_count++;
    memset(&p->funcs[idx], 0, sizeof(VmFunc));
    p->funcs[idx].name = strdup(name ? name : "");
    p->funcs[idx].param_count = param_count;
    p->funcs[idx].ast = ast;
    if (register_name && name) {
        if ((p->func_count + 1) * 2 >= p->fn_ht_cap) {
            int ncap = p->fn_ht_cap * 2;
            int *nht = malloc((size_t)ncap * sizeof(int));
            memset(nht, -1, (size_t)ncap * sizeof(int));
            for (int i = 0; i < p->func_count; i++) {
                if (!p->funcs[i].name || p->funcs[i].name[0] == ' ') continue;
                uint32_t sl = vm_hash_str(p->funcs[i].name) & (uint32_t)(ncap - 1);
                while (nht[sl] >= 0) sl = (sl + 1) & (uint32_t)(ncap - 1);
                nht[sl] = i;
            }
            free(p->fn_ht);
            p->fn_ht = nht;
            p->fn_ht_cap = ncap;
        } else {
            uint32_t mask = (uint32_t)(p->fn_ht_cap - 1);
            uint32_t sl = vm_hash_str(name) & mask;
            while (p->fn_ht[sl] >= 0) {
                if (strcmp(p->funcs[p->fn_ht[sl]].name, name) == 0) {
                    p->fn_ht[sl] = idx;
                    return idx;
                }
                sl = (sl + 1) & mask;
            }
            p->fn_ht[sl] = idx;
        }
    }
    return idx;
}

static void prog_add_class(VmProg *p, ASTNode *cls, int ctor_fn) {
    if (p->class_count >= p->class_cap) {
        int ncap = p->class_cap ? p->class_cap * 2 : 16;
        p->class_asts = realloc(p->class_asts, (size_t)ncap * sizeof(ASTNode *));
        p->class_ctors = realloc(p->class_ctors, (size_t)ncap * sizeof(int));
        p->class_cap = ncap;
    }
    p->class_asts[p->class_count] = cls;
    p->class_ctors[p->class_count] = ctor_fn;
    p->class_count++;
}

/* ================================================================
   AST Eligibility Check (bail cleanly to tree-walker if unsupported)
   ================================================================ */

static int vm_ast_supported(ASTNode *node, int depth) {
    if (!node) return 1;
    switch (node->type) {
    case AST_WHY_EXPR:
    case AST_TRY_STMT:
    case AST_THROW_STMT:
    case AST_CATCH_CLAUSE:
    case AST_FINALLY_CLAUSE:
    case AST_TX_STMT:
    case AST_EMBED_CODE:
    case AST_ARROW_FUNCTION:
    case AST_FFI_DECL:
        return 0;
    case AST_CALL_EXPR:
        /* guard() can attach SUB predicate closures that run inside the tree-walker env.
           Polyglot bridge builtins produce VAL_FOREIGN handles handled by the tree-walker. */
        if (node->value && (strcmp(node->value, "guard") == 0 ||
                            strcmp(node->value, "kw") == 0 ||
                            strncmp(node->value, "foreign_", 8) == 0)) return 0;
        break;
    case AST_FUNCTION_DECL:
        /* Nested functions capturing enclosing locals use tree-walker */
        if (depth > 0) return 0;
        break;
    case AST_CLASS_DECL:
        if (depth > 0) return 0;
        break;
    default:
        break;
    }
    int next_depth = (node->type == AST_FUNCTION_DECL || node->type == AST_CLASS_DECL)
                   ? depth + 1 : depth;
    if (!vm_ast_supported(node->left, next_depth)) return 0;
    if (!vm_ast_supported(node->right, next_depth)) return 0;
    if (!vm_ast_supported(node->condition, next_depth)) return 0;
    if (node->child_count > 0) {
        for (int i = 0; i < node->child_count; i++)
            if (!vm_ast_supported(node->children[i], next_depth)) return 0;
        if (node->body && node->children[0] != node->body) {
            for (ASTNode *s = node->body; s; s = s->next)
                if (!vm_ast_supported(s, next_depth)) return 0;
        }
    } else if (node->body) {
        for (ASTNode *s = node->body; s; s = s->next)
            if (!vm_ast_supported(s, next_depth)) return 0;
    }
    return 1;
}

/* ================================================================
   AST -> Bytecode Compiler
   ================================================================ */

typedef struct {
    char *name;
    int   slot;
} CompileLocal;

typedef struct {
    int *breaks;
    int  break_count;
    int  break_cap;
    int *continues;
    int  cont_count;
    int  cont_cap;
    int  is_switch;   /* switch intercepts break, passes continue outward */
} LoopCtx;

typedef struct {
    VmProg       *prog;
    VmFunc       *fn;
    int           is_main;
    int           failed;

    CompileLocal *locals;
    int           local_n;
    int           local_cap;
    int           next_slot;
    int           max_slot;

    LoopCtx      *loops;
    int           loop_depth;
    int           loop_cap;
} Compiler;

static int emit(Compiler *c, uint8_t op, uint16_t a, uint16_t b, uint16_t cc, int32_t imm) {
    VmFunc *f = c->fn;
    if (f->code_len >= f->code_cap) {
        int ncap = f->code_cap ? f->code_cap * 2 : 64;
        f->code = realloc(f->code, (size_t)ncap * sizeof(VmInst));
        f->code_cap = ncap;
    }
    int pc = f->code_len++;
    f->code[pc].op = op;
    f->code[pc].flags = 0;
    f->code[pc].a = a;
    f->code[pc].b = b;
    f->code[pc].c = cc;
    f->code[pc].imm = imm;
    return pc;
}

static void patch_jmp(Compiler *c, int pc, int target) {
    c->fn->code[pc].imm = (int32_t)target;
}

static void patch_c(Compiler *c, int pc, int target) {
    if (target > 65535) { c->failed = 1; return; }
    c->fn->code[pc].c = (uint16_t)target;
}

static int local_find(Compiler *c, const char *name) {
    if (!name) return -1;
    for (int i = c->local_n - 1; i >= 0; i--) {
        if (c->locals[i].name && strcmp(c->locals[i].name, name) == 0)
            return c->locals[i].slot;
    }
    return -1;
}

static int local_mark(Compiler *c) {
    return c->local_n;
}

static void local_restore(Compiler *c, int mark) {
    for (int i = mark; i < c->local_n; i++)
        free(c->locals[i].name);
    c->local_n = mark;
}

static void emit_clear_locals(Compiler *c, int slot_start) {
    if (c->next_slot > slot_start) {
        emit(c, OP_CLEAR_LOCALS, (uint16_t)slot_start, (uint16_t)c->next_slot, 0, 0);
    }
}

static int local_alloc_temp(Compiler *c) {
    int slot = c->next_slot++;
    if (c->next_slot > c->max_slot) c->max_slot = c->next_slot;
    if (slot > 65530) c->failed = 1;
    return slot;
}

static int local_declare(Compiler *c, const char *name) {
    int slot = local_alloc_temp(c);
    if (c->local_n >= c->local_cap) {
        int ncap = c->local_cap ? c->local_cap * 2 : 32;
        c->locals = realloc(c->locals, (size_t)ncap * sizeof(CompileLocal));
        c->local_cap = ncap;
    }
    c->locals[c->local_n].name = strdup(name ? name : "");
    c->locals[c->local_n].slot = slot;
    c->local_n++;
    return slot;
}

static void loop_push(Compiler *c, int is_switch) {
    if (c->loop_depth >= c->loop_cap) {
        int ncap = c->loop_cap ? c->loop_cap * 2 : 16;
        c->loops = realloc(c->loops, (size_t)ncap * sizeof(LoopCtx));
        c->loop_cap = ncap;
    }
    LoopCtx *l = &c->loops[c->loop_depth++];
    memset(l, 0, sizeof(*l));
    l->is_switch = is_switch;
}

static void loop_add_break(Compiler *c, int pc) {
    if (c->loop_depth <= 0) { c->failed = 1; return; }
    LoopCtx *l = &c->loops[c->loop_depth - 1];
    if (l->break_count >= l->break_cap) {
        int ncap = l->break_cap ? l->break_cap * 2 : 8;
        l->breaks = realloc(l->breaks, (size_t)ncap * sizeof(int));
        l->break_cap = ncap;
    }
    l->breaks[l->break_count++] = pc;
}

static void loop_add_continue(Compiler *c, int pc) {
    for (int d = c->loop_depth - 1; d >= 0; d--) {
        LoopCtx *l = &c->loops[d];
        if (l->is_switch) continue;
        if (l->cont_count >= l->cont_cap) {
            int ncap = l->cont_cap ? l->cont_cap * 2 : 8;
            l->continues = realloc(l->continues, (size_t)ncap * sizeof(int));
            l->cont_cap = ncap;
        }
        l->continues[l->cont_count++] = pc;
        return;
    }
    c->failed = 1;
}

static void loop_pop(Compiler *c, int break_target, int cont_target) {
    LoopCtx *l = &c->loops[--c->loop_depth];
    for (int i = 0; i < l->break_count; i++)
        patch_jmp(c, l->breaks[i], break_target);
    for (int i = 0; i < l->cont_count; i++)
        patch_jmp(c, l->continues[i], cont_target);
    free(l->breaks);
    free(l->continues);
}

static int is_int32_lit(ASTNode *n, int32_t *out) {
    if (!n || n->type != AST_LITERAL || n->data_type != TYPE_INT || !n->value) return 0;
    long long v = sub_parse_int_literal(n->value);
    if (v >= INT32_MIN && v <= INT32_MAX) {
        *out = (int32_t)v;
        return 1;
    }
    return 0;
}

static int is_known_builtin(const char *name) {
    if (!name) return 0;
    static const char *const builtins[] = {
        "print", "show", "eprint", "println", "eprintln",
        "str", "to_string", "int", "float", "len", "type",
        "abs", "min", "max", "sqrt", "floor", "ceil", "round",
        "upper", "lower", "split", "join", "substring", "contains",
        "replace", "trim", "char_at", "push", "append", "pop",
        "input", "read_file", "sha256", "write_file", "append_file",
        "file_exists", "is_dir", "mkdir", "list_dir", "remove", "rename",
        "env", "args", "ord", "chr", "object_keys", "keys", "has_key",
        "read_bytes", "write_bytes", "chmod", "exit", "exec", "exec_argv",
        "net_fetch", "net_post", "net_download",
        "tcp_listen", "tcp_accept", "tcp_connect", "tcp_read", "tcp_write",
        "tcp_close", "tcp_peer", "tcp_port",
        "http_read_request", "http_send_response", "http_respond",
        "tls_available", "tls_version", "tls_last_error",
        "tls_listen", "tls_accept", "tls_connect", "tls_read", "tls_write",
        "tls_close", "tls_port", "tls_peer", "tls_info",
        "https_read_request", "https_send_response", "https_respond",
        "https_request", "https_download",
        "db_sqlite_available", "db_sqlite_version", "db_last_error",
        "db_open", "sqlite_open", "pg_connect", "db_close", "db_driver",
        "db_exec", "db_query", "db_begin", "db_commit", "db_rollback",
        "time_ms", "sleep_ms",
        "ffi_open", "ffi_sym", "ffi_close", "ffi_error",
        "ffi_call", "ffi_call_int", "ffi_call_float", "ffi_call_str", "ffi_call_void",
        "ffi_alloc", "ffi_free", "ffi_read_str", "ffi_write_bytes",
        "gc_collect", "gc_stats", "gc_threshold",
        "fast_sort", "fast_backend",
        "snapshot", "restore", "diff", "fingerprint",
        "guard", "guards", "freeze", "is_frozen",
        "timeline", "undo", "redo", "history",
        "foreign_import", "foreign_install", "foreign_eval",
        "foreign_call", "foreign_new", "foreign_bind",
        "foreign_call_c", "foreign_rust_crate", "foreign_type", "kw",
        NULL
    };
    for (int i = 0; builtins[i]; i++)
        if (strcmp(name, builtins[i]) == 0) return 1;
    return 0;
}

static void compile_expr(Compiler *c, ASTNode *n);
static void compile_stmt(Compiler *c, ASTNode *n, int block_depth);

static void compile_block_stmts(Compiler *c, ASTNode *block, int block_depth) {
    if (!block) return;
    if (block->type == AST_BLOCK || block->type == AST_PROGRAM) {
        if (block->child_count > 0) {
            for (int i = 0; i < block->child_count; i++)
                compile_stmt(c, block->children[i], block_depth);
        } else if (block->body) {
            for (ASTNode *s = block->body; s; s = s->next)
                compile_stmt(c, s, block_depth);
        }
    } else {
        compile_stmt(c, block, block_depth);
    }
}

/* Helper to resolve variable for read/write: returns 1 if local, 0 if global, -1 if not found */
static int resolve_var(Compiler *c, const char *name, int *slot_out) {
    int l = local_find(c, name);
    if (l >= 0) { *slot_out = l; return 1; }
    int g = prog_find_global(c->prog, name);
    if (g >= 0) { *slot_out = g; return 0; }
    return -1;
}

static void compile_expr(Compiler *c, ASTNode *n) {
    if (!n || c->failed) { emit(c, OP_NULL, 0, 0, 0, 0); return; }

    switch (n->type) {
    case AST_LITERAL: {
        if (n->data_type == TYPE_NULL) {
            emit(c, OP_NULL, 0, 0, 0, 0);
        } else if (n->data_type == TYPE_BOOL) {
            int bv = n->value && strcmp(n->value, "true") == 0;
            emit(c, bv ? OP_TRUE : OP_FALSE, 0, 0, 0, 0);
        } else if (n->data_type == TYPE_FLOAT) {
            double fv = atof(n->value ? n->value : "0");
            int ci = prog_add_const(c->prog, vm_make_float(fv));
            if (ci > 65535) { c->failed = 1; return; }
            emit(c, OP_CONST, (uint16_t)ci, 0, 0, 0);
        } else if (n->data_type == TYPE_STRING) {
            int ci = prog_intern_str(c->prog, n->value ? n->value : "");
            if (ci > 65535) { c->failed = 1; return; }
            emit(c, OP_CONST, (uint16_t)ci, 0, 0, 0);
        } else {
            long long iv = sub_parse_int_literal(n->value);
            if (iv >= INT32_MIN && iv <= INT32_MAX) {
                emit(c, OP_INT_IMM, 0, 0, 0, (int32_t)iv);
            } else {
                int ci = prog_add_const(c->prog, vm_make_int(iv));
                if (ci > 65535) { c->failed = 1; return; }
                emit(c, OP_CONST, (uint16_t)ci, 0, 0, 0);
            }
        }
        return;
    }

    case AST_IDENTIFIER: {
        if (!n->value) { emit(c, OP_NULL, 0, 0, 0, 0); return; }
        int slot = -1;
        int kind = resolve_var(c, n->value, &slot);
        if (kind == 1) {
            emit(c, OP_GET_LOCAL, (uint16_t)slot, 0, 0, 0);
        } else if (kind == 0) {
            emit(c, OP_GET_GLOBAL, (uint16_t)slot, 0, 0, 0);
        } else {
            /* Check if it's a function name used as a value */
            int fi = prog_find_func(c->prog, n->value);
            if (fi >= 0) {
                SubVal fv; fv.type = VAL_FUNC; fv.fn = c->prog->funcs[fi].ast; fv.provenance = NULL;
                int ci = prog_add_const(c->prog, fv);
                if (ci > 65535) { c->failed = 1; return; }
                emit(c, OP_CONST, (uint16_t)ci, 0, 0, 0);
            } else {
                /* Undefined variable -> let global slot hold null (matches interpreter env_get) */
                int g = prog_get_or_add_global(c->prog, n->value);
                if (g > 65535) { c->failed = 1; return; }
                emit(c, OP_GET_GLOBAL, (uint16_t)g, 0, 0, 0);
            }
        }
        return;
    }

    case AST_BINARY_EXPR: {
        const char *op = n->value;
        if (!op) { emit(c, OP_NULL, 0, 0, 0, 0); return; }

        /* Short-circuit logical ops */
        if (strcmp(op, "&&") == 0) {
            compile_expr(c, n->left);
            int jfalse = emit(c, OP_JMP_FALSE, 0, 0, 0, 0);
            compile_expr(c, n->right);
            /* Normalize right operand to bool */
            int jrfalse = emit(c, OP_JMP_FALSE, 0, 0, 0, 0);
            emit(c, OP_TRUE, 0, 0, 0, 0);
            int jend = emit(c, OP_JMP, 0, 0, 0, 0);
            int lfalse = c->fn->code_len;
            patch_jmp(c, jfalse, lfalse);
            patch_jmp(c, jrfalse, lfalse);
            emit(c, OP_FALSE, 0, 0, 0, 0);
            patch_jmp(c, jend, c->fn->code_len);
            return;
        }
        if (strcmp(op, "||") == 0) {
            compile_expr(c, n->left);
            int jtrue = emit(c, OP_JMP_TRUE, 0, 0, 0, 0);
            compile_expr(c, n->right);
            int jrtrue = emit(c, OP_JMP_TRUE, 0, 0, 0, 0);
            emit(c, OP_FALSE, 0, 0, 0, 0);
            int jend = emit(c, OP_JMP, 0, 0, 0, 0);
            int ltrue = c->fn->code_len;
            patch_jmp(c, jtrue, ltrue);
            patch_jmp(c, jrtrue, ltrue);
            emit(c, OP_TRUE, 0, 0, 0, 0);
            patch_jmp(c, jend, c->fn->code_len);
            return;
        }

        /* Fast superinstructions: local - imm, local + imm */
        int32_t imm = 0;
        if ((strcmp(op, "-") == 0 || strcmp(op, "+") == 0) &&
            n->left && n->left->type == AST_IDENTIFIER && n->left->value &&
            is_int32_lit(n->right, &imm)) {
            int lslot = local_find(c, n->left->value);
            if (lslot >= 0) {
                emit(c, op[0] == '-' ? OP_PUSH_LOCAL_SUB_IMM : OP_PUSH_LOCAL_ADD_IMM,
                     (uint16_t)lslot, 0, 0, imm);
                return;
            }
        }

        compile_expr(c, n->left);
        compile_expr(c, n->right);
        if      (strcmp(op, "+")  == 0) emit(c, OP_ADD,  0, 0, 0, 0);
        else if (strcmp(op, "-")  == 0) emit(c, OP_SUB,  0, 0, 0, 0);
        else if (strcmp(op, "*")  == 0) emit(c, OP_MUL,  0, 0, 0, 0);
        else if (strcmp(op, "/")  == 0) emit(c, OP_DIV,  0, 0, 0, 0);
        else if (strcmp(op, "%")  == 0) emit(c, OP_MOD,  0, 0, 0, 0);
        else if (strcmp(op, "**") == 0) emit(c, OP_POW,  0, 0, 0, 0);
        else if (strcmp(op, "==") == 0) emit(c, OP_EQ,   0, 0, 0, 0);
        else if (strcmp(op, "!=") == 0) emit(c, OP_NE,   0, 0, 0, 0);
        else if (strcmp(op, "<")  == 0) emit(c, OP_LT,   0, 0, 0, 0);
        else if (strcmp(op, "<=") == 0) emit(c, OP_LE,   0, 0, 0, 0);
        else if (strcmp(op, ">")  == 0) emit(c, OP_GT,   0, 0, 0, 0);
        else if (strcmp(op, ">=") == 0) emit(c, OP_GE,   0, 0, 0, 0);
        else if (strcmp(op, "&")  == 0) emit(c, OP_BAND, 0, 0, 0, 0);
        else if (strcmp(op, "|")  == 0) emit(c, OP_BOR,  0, 0, 0, 0);
        else if (strcmp(op, "^")  == 0) emit(c, OP_BXOR, 0, 0, 0, 0);
        else if (strcmp(op, "<<") == 0) emit(c, OP_SHL,  0, 0, 0, 0);
        else if (strcmp(op, ">>") == 0) emit(c, OP_SHR,  0, 0, 0, 0);
        else c->failed = 1;
        return;
    }

    case AST_UNARY_EXPR: {
        const char *op = n->value;
        if (!op) { emit(c, OP_NULL, 0, 0, 0, 0); return; }
        if (strcmp(op, "++") == 0 || strcmp(op, "--") == 0) {
            int is_post = (n->left != NULL && n->right == NULL);
            ASTNode *target = is_post ? n->left : n->right;
            int32_t delta = (op[0] == '+') ? 1 : -1;
            if (target && target->type == AST_IDENTIFIER && target->value) {
                int slot = -1;
                int kind = resolve_var(c, target->value, &slot);
                if (kind < 0) { c->failed = 1; return; }
                if (is_post) {
                    emit(c, kind ? OP_GET_LOCAL : OP_GET_GLOBAL, (uint16_t)slot, 0, 0, 0);
                    emit(c, kind ? OP_LOCAL_ADD_IMM : OP_GLOBAL_ADD_IMM, (uint16_t)slot, 0, 0, delta);
                } else {
                    emit(c, kind ? OP_LOCAL_ADD_IMM : OP_GLOBAL_ADD_IMM, (uint16_t)slot, 0, 0, delta);
                    emit(c, kind ? OP_GET_LOCAL : OP_GET_GLOBAL, (uint16_t)slot, 0, 0, 0);
                }
                return;
            }
            /* Non-identifier ++/-- falls back cleanly */
            c->failed = 1;
            return;
        }
        compile_expr(c, n->right);
        if      (strcmp(op, "-") == 0) emit(c, OP_NEG,  0, 0, 0, 0);
        else if (strcmp(op, "+") == 0) emit(c, OP_POS,  0, 0, 0, 0);
        else if (strcmp(op, "!") == 0) emit(c, OP_NOT,  0, 0, 0, 0);
        else if (strcmp(op, "~") == 0) emit(c, OP_BNOT, 0, 0, 0, 0);
        else c->failed = 1;
        return;
    }

    case AST_TERNARY_EXPR: {
        compile_expr(c, n->condition);
        int jf = emit(c, OP_JMP_FALSE, 0, 0, 0, 0);
        compile_expr(c, n->left);
        int je = emit(c, OP_JMP, 0, 0, 0, 0);
        patch_jmp(c, jf, c->fn->code_len);
        compile_expr(c, n->right);
        patch_jmp(c, je, c->fn->code_len);
        return;
    }

    case AST_ARRAY_LITERAL: {
        for (int i = 0; i < n->child_count; i++)
            compile_expr(c, n->children[i]);
        emit(c, OP_MAKE_ARRAY, (uint16_t)n->child_count, 0, 0, 0);
        return;
    }

    case AST_OBJECT_LITERAL: {
        int pairs = 0;
        for (int i = 0; i < n->child_count; i++) {
            ASTNode *ch = n->children[i];
            if (!ch) continue;
            if (ch->type == AST_VAR_DECL && ch->value) {
                int ki = prog_intern_str(c->prog, ch->value);
                emit(c, OP_CONST, (uint16_t)ki, 0, 0, 0);
                if (ch->right) compile_expr(c, ch->right);
                else emit(c, OP_NULL, 0, 0, 0, 0);
                pairs++;
            } else if (ch->type == AST_BINARY_EXPR && ch->value &&
                       strcmp(ch->value, ":") == 0 && ch->left &&
                       ch->left->type == AST_IDENTIFIER && ch->left->value) {
                int ki = prog_intern_str(c->prog, ch->left->value);
                emit(c, OP_CONST, (uint16_t)ki, 0, 0, 0);
                compile_expr(c, ch->right);
                pairs++;
            } else if (ch->left) {
                compile_expr(c, ch->left);
                compile_expr(c, ch->right);
                pairs++;
            }
        }
        emit(c, OP_MAKE_OBJECT, (uint16_t)pairs, 0, 0, 0);
        return;
    }

    case AST_ARRAY_ACCESS: {
        compile_expr(c, n->left);
        compile_expr(c, n->right);
        emit(c, OP_INDEX_GET, 0, 0, 0, 0);
        return;
    }

    case AST_MEMBER_ACCESS: {
        if (!n->value) { emit(c, OP_NULL, 0, 0, 0, 0); return; }
        /* Fast class instantiation: Point.new */
        if (strcmp(n->value, "new") == 0 && n->left &&
            n->left->type == AST_IDENTIFIER && n->left->value) {
            for (int i = 0; i < c->prog->class_count; i++) {
                if (c->prog->class_asts[i]->value &&
                    strcmp(c->prog->class_asts[i]->value, n->left->value) == 0) {
                    emit(c, OP_CLASS_NEW, (uint16_t)c->prog->class_ctors[i], 0, 0, 0);
                    return;
                }
            }
        }
        compile_expr(c, n->left);
        int ki = prog_intern_str(c->prog, n->value);
        emit(c, OP_PROP_GET, (uint16_t)ki, 0xFFFF, 0, 0);
        return;
    }

    case AST_CALL_EXPR: {
        /* Method call: receiver.method(args) */
        if (n->left && n->left->type == AST_MEMBER_ACCESS && n->left->value) {
            compile_expr(c, n->left->left);
            for (int i = 0; i < n->child_count; i++)
                compile_expr(c, n->children[i]);
            int mi = prog_intern_str(c->prog, n->left->value);
            emit(c, OP_CALL_METHOD, (uint16_t)mi, (uint16_t)n->child_count, 0, 0);
            return;
        }

        const char *fn = n->value;
        if (!fn) { emit(c, OP_NULL, 0, 0, 0, 0); return; }

        /* Fast inlined builtins */
        if ((strcmp(fn, "push") == 0 || strcmp(fn, "append") == 0) && n->child_count == 2) {
            compile_expr(c, n->children[0]);
            compile_expr(c, n->children[1]);
            emit(c, OP_ARRAY_PUSH, 0, 0, 0, 0);
            return;
        }
        if ((strcmp(fn, "len") == 0 || strcmp(fn, "length") == 0) && n->child_count == 1) {
            compile_expr(c, n->children[0]);
            emit(c, OP_LEN, 0, 0, 0, 0);
            return;
        }
        if ((strcmp(fn, "print") == 0 || strcmp(fn, "show") == 0 || strcmp(fn, "eprint") == 0)) {
            uint16_t is_err = (strcmp(fn, "eprint") == 0) ? 1 : 0;
            for (int i = 0; i < n->child_count; i++) {
                compile_expr(c, n->children[i]);
                emit(c, OP_PRINT_ONE, is_err, 0, 0, 0);
            }
            emit(c, OP_NULL, 0, 0, 0, 0);
            return;
        }
        if (strcmp(fn, "println") == 0 || strcmp(fn, "eprintln") == 0) {
            uint16_t is_err = (strcmp(fn, "eprintln") == 0) ? 1 : 0;
            for (int i = 0; i < n->child_count; i++)
                compile_expr(c, n->children[i]);
            emit(c, OP_PRINTLN, (uint16_t)n->child_count, is_err, 0, 0);
            return;
        }

        /* Builtins take precedence over user functions in interpreter.c */
        if (is_known_builtin(fn)) {
            for (int i = 0; i < n->child_count; i++)
                compile_expr(c, n->children[i]);
            int ni = prog_intern_str(c->prog, fn);
            emit(c, OP_CALL_BUILTIN, (uint16_t)ni, (uint16_t)n->child_count, 0, 0);
            return;
        }

        /* User function call */
        int fi = prog_find_func(c->prog, fn);
        if (fi >= 0) {
            for (int i = 0; i < n->child_count; i++)
                compile_expr(c, n->children[i]);
            emit(c, OP_CALL_FN, (uint16_t)fi, (uint16_t)n->child_count, 0, 0);
            return;
        }

        /* Indirect call via variable or unknown builtin */
        int slot = -1;
        int kind = resolve_var(c, fn, &slot);
        if (kind >= 0) {
            emit(c, kind ? OP_GET_LOCAL : OP_GET_GLOBAL, (uint16_t)slot, 0, 0, 0);
            for (int i = 0; i < n->child_count; i++)
                compile_expr(c, n->children[i]);
            emit(c, OP_CALL_VAL, 0, (uint16_t)n->child_count, 0, 0);
            return;
        }

        /* Fall through to builtin error handler */
        for (int i = 0; i < n->child_count; i++)
            compile_expr(c, n->children[i]);
        int ni = prog_intern_str(c->prog, fn);
        emit(c, OP_CALL_BUILTIN, (uint16_t)ni, (uint16_t)n->child_count, 0, 0);
        return;
    }

    case AST_ASSIGN_STMT: {
        /* Expression-position assignment */
        const char *op = n->value ? n->value : "=";
        if (n->left && n->left->type == AST_IDENTIFIER && n->left->value &&
            strcmp(op, "=") == 0) {
            int slot = -1;
            int kind = resolve_var(c, n->left->value, &slot);
            if (kind < 0) {
                if (c->is_main) { slot = prog_get_or_add_global(c->prog, n->left->value); kind = 0; }
                else            { slot = local_declare(c, n->left->value); kind = 1; }
            }
            compile_expr(c, n->right);
            emit(c, kind ? OP_SET_LOCAL : OP_SET_GLOBAL, (uint16_t)slot, 0, 0, 0);
            return;
        }
        c->failed = 1;
        return;
    }

    default:
        c->failed = 1;
        return;
    }
}

/* Try emitting fused condition-and-jump for `while (x < imm)` / `if (x <= imm)` */
static int try_emit_cond_jmp_false(Compiler *c, ASTNode *cond, int *patch_is_c) {
    *patch_is_c = 0;
    if (!cond || cond->type != AST_BINARY_EXPR || !cond->value) return -1;
    int32_t imm = 0;
    if (!cond->left || cond->left->type != AST_IDENTIFIER || !cond->left->value) return -1;
    if (!is_int32_lit(cond->right, &imm)) return -1;
    int slot = -1;
    int kind = resolve_var(c, cond->left->value, &slot);
    if (kind < 0) return -1;

    if (strcmp(cond->value, "<") == 0) {
        *patch_is_c = 1;
        return emit(c, kind ? OP_JMP_GE_LOCAL_IMM : OP_JMP_GE_GLOBAL_IMM,
                    (uint16_t)slot, 0, 0, imm);
    }
    if (strcmp(cond->value, "<=") == 0) {
        *patch_is_c = 1;
        return emit(c, kind ? OP_JMP_GT_LOCAL_IMM : OP_JMP_GT_GLOBAL_IMM,
                    (uint16_t)slot, 0, 0, imm);
    }
    return -1;
}

static void compile_compound_op(Compiler *c, const char *op) {
    if      (strcmp(op, "+=")  == 0) emit(c, OP_ADD,  0, 0, 0, 0);
    else if (strcmp(op, "-=")  == 0) emit(c, OP_SUB,  0, 0, 0, 0);
    else if (strcmp(op, "*=")  == 0) emit(c, OP_MUL,  0, 0, 0, 0);
    else if (strcmp(op, "/=")  == 0) emit(c, OP_DIV,  0, 0, 0, 0);
    else if (strcmp(op, "%=")  == 0) emit(c, OP_MOD,  0, 0, 0, 0);
    else if (strcmp(op, "**=") == 0) emit(c, OP_POW,  0, 0, 0, 0);
    else if (strcmp(op, "&=")  == 0) emit(c, OP_BAND, 0, 0, 0, 0);
    else if (strcmp(op, "|=")  == 0) emit(c, OP_BOR,  0, 0, 0, 0);
    else if (strcmp(op, "^=")  == 0) emit(c, OP_BXOR, 0, 0, 0, 0);
    else if (strcmp(op, "<<=") == 0) emit(c, OP_SHL,  0, 0, 0, 0);
    else if (strcmp(op, ">>=") == 0) emit(c, OP_SHR,  0, 0, 0, 0);
    else c->failed = 1;
}

static void compile_stmt(Compiler *c, ASTNode *n, int block_depth) {
    if (!n || c->failed) return;

    switch (n->type) {
    case AST_FUNCTION_DECL:
        /* Functions are pre-compiled into prog->funcs */
        return;

    case AST_CLASS_DECL: {
        /* Bind class name to global slot as VAL_FUNC pointing to AST_CLASS_DECL */
        if (!n->value) return;
        int g = prog_get_or_add_global(c->prog, n->value);
        SubVal cv; cv.type = VAL_FUNC; cv.fn = n; cv.provenance = NULL;
        int ci = prog_add_const(c->prog, cv);
        emit(c, OP_CONST, (uint16_t)ci, 0, 0, 0);
        emit(c, OP_SET_GLOBAL_POP, (uint16_t)g, 0, 0, 0);
        return;
    }

    case AST_BLOCK: {
        int mark = local_mark(c);
        int sm = c->next_slot;
        compile_block_stmts(c, n, block_depth + 1);
        local_restore(c, mark);
        emit_clear_locals(c, sm);
        return;
    }

    case AST_VAR_DECL:
    case AST_CONST_DECL: {
        if (!n->value) return;
        if (n->right) compile_expr(c, n->right);
        else emit(c, OP_NULL, 0, 0, 0, 0);

        if (c->is_main && block_depth == 0) {
            int g = prog_get_or_add_global(c->prog, n->value);
            emit(c, OP_SET_GLOBAL_POP, (uint16_t)g, 0, 0, 0);
        } else {
            int l = local_declare(c, n->value);
            emit(c, OP_SET_LOCAL_POP, (uint16_t)l, 0, 0, 0);
        }
        return;
    }

    case AST_ASSIGN_STMT: {
        const char *op = n->value ? n->value : "=";
        if (n->left && n->left->type == AST_IDENTIFIER && n->left->value) {
            int slot = -1;
            int kind = resolve_var(c, n->left->value, &slot);
            if (kind < 0) {
                if (c->is_main && block_depth == 0) {
                    slot = prog_get_or_add_global(c->prog, n->left->value);
                    kind = 0;
                } else {
                    slot = local_declare(c, n->left->value);
                    kind = 1;
                }
            }

            if (strcmp(op, "=") == 0) {
                /* Superinstruction detection: x = x + imm, x = x + y, x = x + expr */
                if (n->right && n->right->type == AST_BINARY_EXPR &&
                    n->right->value && strcmp(n->right->value, "+") == 0 &&
                    n->right->left && n->right->left->type == AST_IDENTIFIER &&
                    n->right->left->value &&
                    strcmp(n->right->left->value, n->left->value) == 0) {
                    int32_t imm = 0;
                    if (is_int32_lit(n->right->right, &imm)) {
                        emit(c, kind ? OP_LOCAL_ADD_IMM : OP_GLOBAL_ADD_IMM,
                             (uint16_t)slot, 0, 0, imm);
                        return;
                    }
                    if (n->right->right && n->right->right->type == AST_IDENTIFIER &&
                        n->right->right->value) {
                        int rslot = -1;
                        int rkind = resolve_var(c, n->right->right->value, &rslot);
                        if (rkind == kind && rslot >= 0) {
                            emit(c, kind ? OP_LOCAL_ADD_LOCAL : OP_GLOBAL_ADD_GLOBAL,
                                 (uint16_t)slot, (uint16_t)rslot, 0, 0);
                            return;
                        }
                    }
                    /* General x = x + expr: uses in-place growable string append if string! */
                    compile_expr(c, n->right->right);
                    emit(c, kind ? OP_STR_APPEND_LOCAL : OP_STR_APPEND_GLOBAL,
                         (uint16_t)slot, 0, 0, 0);
                    return;
                }
                compile_expr(c, n->right);
                emit(c, kind ? OP_SET_LOCAL_POP : OP_SET_GLOBAL_POP, (uint16_t)slot, 0, 0, 0);
                return;
            }

            /* Compound assignment on identifier */
            if (strcmp(op, "+=") == 0) {
                int32_t imm = 0;
                if (is_int32_lit(n->right, &imm)) {
                    emit(c, kind ? OP_LOCAL_ADD_IMM : OP_GLOBAL_ADD_IMM,
                         (uint16_t)slot, 0, 0, imm);
                    return;
                }
                compile_expr(c, n->right);
                emit(c, kind ? OP_STR_APPEND_LOCAL : OP_STR_APPEND_GLOBAL,
                     (uint16_t)slot, 0, 0, 0);
                return;
            }
            emit(c, kind ? OP_GET_LOCAL : OP_GET_GLOBAL, (uint16_t)slot, 0, 0, 0);
            compile_expr(c, n->right);
            compile_compound_op(c, op);
            emit(c, kind ? OP_SET_LOCAL_POP : OP_SET_GLOBAL_POP, (uint16_t)slot, 0, 0, 0);
            return;
        }

        if (n->left && n->left->type == AST_ARRAY_ACCESS) {
            if (strcmp(op, "=") == 0) {
                compile_expr(c, n->left->left);
                compile_expr(c, n->left->right);
                compile_expr(c, n->right);
                emit(c, OP_INDEX_SET, 0, 0, 0, 0);
                emit(c, OP_POP, 0, 0, 0, 0);
                return;
            }
            /* Compound index assign: evaluate container & idx once into temp locals */
            int t_cont = local_alloc_temp(c);
            int t_idx  = local_alloc_temp(c);
            compile_expr(c, n->left->left);
            emit(c, OP_SET_LOCAL_POP, (uint16_t)t_cont, 0, 0, 0);
            compile_expr(c, n->left->right);
            emit(c, OP_SET_LOCAL_POP, (uint16_t)t_idx, 0, 0, 0);
            emit(c, OP_GET_LOCAL, (uint16_t)t_cont, 0, 0, 0);
            emit(c, OP_GET_LOCAL, (uint16_t)t_idx, 0, 0, 0);
            emit(c, OP_GET_LOCAL, (uint16_t)t_cont, 0, 0, 0);
            emit(c, OP_GET_LOCAL, (uint16_t)t_idx, 0, 0, 0);
            emit(c, OP_INDEX_GET, 0, 0, 0, 0);
            compile_expr(c, n->right);
            compile_compound_op(c, op);
            emit(c, OP_INDEX_SET, 0, 0, 0, 0);
            emit(c, OP_POP, 0, 0, 0, 0);
            return;
        }

        if (n->left && n->left->type == AST_MEMBER_ACCESS && n->left->value) {
            int ki = prog_intern_str(c->prog, n->left->value);
            /* Superinstruction: obj.x = obj.x + imm */
            int32_t imm = 0;
            if (strcmp(op, "=") == 0 &&
                n->left->left && n->left->left->type == AST_IDENTIFIER && n->left->left->value &&
                n->right && n->right->type == AST_BINARY_EXPR && n->right->value &&
                strcmp(n->right->value, "+") == 0 &&
                n->right->left && n->right->left->type == AST_MEMBER_ACCESS &&
                n->right->left->value && strcmp(n->right->left->value, n->left->value) == 0 &&
                n->right->left->left && n->right->left->left->type == AST_IDENTIFIER &&
                n->right->left->left->value &&
                strcmp(n->right->left->left->value, n->left->left->value) == 0 &&
                is_int32_lit(n->right->right, &imm)) {
                compile_expr(c, n->left->left);
                emit(c, OP_PROP_ADD_IMM, (uint16_t)ki, 0xFFFF, 0, imm);
                return;
            }
            if (strcmp(op, "+=") == 0 && is_int32_lit(n->right, &imm)) {
                compile_expr(c, n->left->left);
                emit(c, OP_PROP_ADD_IMM, (uint16_t)ki, 0xFFFF, 0, imm);
                return;
            }
            if (strcmp(op, "=") == 0) {
                compile_expr(c, n->left->left);
                compile_expr(c, n->right);
                emit(c, OP_PROP_SET, (uint16_t)ki, 0xFFFF, 0, 0);
                emit(c, OP_POP, 0, 0, 0, 0);
                return;
            }
            int t_obj = local_alloc_temp(c);
            compile_expr(c, n->left->left);
            emit(c, OP_SET_LOCAL_POP, (uint16_t)t_obj, 0, 0, 0);
            emit(c, OP_GET_LOCAL, (uint16_t)t_obj, 0, 0, 0);
            emit(c, OP_GET_LOCAL, (uint16_t)t_obj, 0, 0, 0);
            emit(c, OP_PROP_GET, (uint16_t)ki, 0xFFFF, 0, 0);
            compile_expr(c, n->right);
            compile_compound_op(c, op);
            emit(c, OP_PROP_SET, (uint16_t)ki, 0xFFFF, 0, 0);
            emit(c, OP_POP, 0, 0, 0, 0);
            return;
        }
        c->failed = 1;
        return;
    }

    case AST_IF_STMT: {
        int is_c = 0;
        int jf = try_emit_cond_jmp_false(c, n->condition, &is_c);
        if (jf < 0) {
            compile_expr(c, n->condition);
            jf = emit(c, OP_JMP_FALSE, 0, 0, 0, 0);
        }
        int mark = local_mark(c);
        int sm = c->next_slot;
        compile_block_stmts(c, n->body, block_depth + 1);
        local_restore(c, mark);
        emit_clear_locals(c, sm);

        if (n->right) {
            int jend = emit(c, OP_JMP, 0, 0, 0, 0);
            int else_pc = c->fn->code_len;
            if (is_c) patch_c(c, jf, else_pc);
            else      patch_jmp(c, jf, else_pc);
            int mark2 = local_mark(c);
            int sm2 = c->next_slot;
            compile_block_stmts(c, n->right, block_depth + 1);
            local_restore(c, mark2);
            emit_clear_locals(c, sm2);
            patch_jmp(c, jend, c->fn->code_len);
        } else {
            int end_pc = c->fn->code_len;
            if (is_c) patch_c(c, jf, end_pc);
            else      patch_jmp(c, jf, end_pc);
        }
        return;
    }

    case AST_WHILE_STMT: {
        int loop_start = c->fn->code_len;
        loop_push(c, 0);
        int is_c = 0;
        int jexit = try_emit_cond_jmp_false(c, n->condition, &is_c);
        if (jexit < 0) {
            compile_expr(c, n->condition);
            jexit = emit(c, OP_JMP_FALSE, 0, 0, 0, 0);
        }
        int mark = local_mark(c);
        int sm = c->next_slot;
        compile_block_stmts(c, n->body, block_depth + 1);
        local_restore(c, mark);
        emit(c, OP_JMP, 0, 0, 0, (int32_t)loop_start);
        int loop_end = c->fn->code_len;
        if (is_c) patch_c(c, jexit, loop_end);
        else      patch_jmp(c, jexit, loop_end);
        loop_pop(c, loop_end, loop_start);
        emit_clear_locals(c, sm);
        return;
    }

    case AST_DO_WHILE_STMT: {
        int loop_start = c->fn->code_len;
        loop_push(c, 0);
        int mark = local_mark(c);
        int sm = c->next_slot;
        compile_block_stmts(c, n->body, block_depth + 1);
        local_restore(c, mark);
        int cond_pc = c->fn->code_len;
        compile_expr(c, n->condition);
        emit(c, OP_JMP_TRUE, 0, 0, 0, (int32_t)loop_start);
        int loop_end = c->fn->code_len;
        loop_pop(c, loop_end, cond_pc);
        emit_clear_locals(c, sm);
        return;
    }

    case AST_FOR_STMT: {
        if (!n->value) return;
        ASTNode *range_node = (n->children && n->child_count > 0) ? n->children[0] : NULL;
        if (range_node && range_node->type == AST_RANGE_EXPR) {
            int mark = local_mark(c);
            int sm = c->next_slot;
            int end_slot = local_alloc_temp(c);
            /* Evaluate bounds in outer scope BEFORE declaring shadowing loop var */
            if (range_node->left && range_node->right) {
                compile_expr(c, range_node->left);
                compile_expr(c, range_node->right);
                emit(c, OP_SET_LOCAL_POP, (uint16_t)end_slot, 0, 0, 0);
            } else if (range_node->left) {
                emit(c, OP_INT_IMM, 0, 0, 0, 0);
                compile_expr(c, range_node->left);
                emit(c, OP_SET_LOCAL_POP, (uint16_t)end_slot, 0, 0, 0);
            } else {
                emit(c, OP_INT_IMM, 0, 0, 0, 0);
                emit(c, OP_INT_IMM, 0, 0, 0, 10);
                emit(c, OP_SET_LOCAL_POP, (uint16_t)end_slot, 0, 0, 0);
            }
            int var_slot = local_declare(c, n->value);
            emit(c, OP_SET_LOCAL_POP, (uint16_t)var_slot, 0, 0, 0);

            int loop_start = c->fn->code_len;
            loop_push(c, 0);
            emit(c, OP_GET_LOCAL, (uint16_t)var_slot, 0, 0, 0);
            emit(c, OP_GET_LOCAL, (uint16_t)end_slot, 0, 0, 0);
            emit(c, OP_LT, 0, 0, 0, 0);
            int jexit = emit(c, OP_JMP_FALSE, 0, 0, 0, 0);

            int bmark = local_mark(c);
            compile_block_stmts(c, n->body, block_depth + 1);
            local_restore(c, bmark);

            int step_pc = c->fn->code_len;
            emit(c, OP_LOCAL_ADD_IMM, (uint16_t)var_slot, 0, 0, 1);
            emit(c, OP_JMP, 0, 0, 0, (int32_t)loop_start);

            int loop_end = c->fn->code_len;
            patch_jmp(c, jexit, loop_end);
            loop_pop(c, loop_end, step_pc);
            local_restore(c, mark);
            emit_clear_locals(c, sm);
            return;
        }
        if (n->condition) {
            int mark = local_mark(c);
            int sm = c->next_slot;
            int coll_slot = local_alloc_temp(c);
            int len_slot  = local_alloc_temp(c);
            int idx_slot  = local_alloc_temp(c);
            compile_expr(c, n->condition);
            emit(c, OP_ITER_LEN, 0, 0, 0, 0);
            emit(c, OP_SET_LOCAL_POP, (uint16_t)len_slot, 0, 0, 0);
            emit(c, OP_SET_LOCAL_POP, (uint16_t)coll_slot, 0, 0, 0);
            emit(c, OP_INT_IMM, 0, 0, 0, 0);
            emit(c, OP_SET_LOCAL_POP, (uint16_t)idx_slot, 0, 0, 0);

            int var_slot = local_declare(c, n->value);

            int loop_start = c->fn->code_len;
            loop_push(c, 0);
            emit(c, OP_GET_LOCAL, (uint16_t)idx_slot, 0, 0, 0);
            emit(c, OP_GET_LOCAL, (uint16_t)len_slot, 0, 0, 0);
            emit(c, OP_LT, 0, 0, 0, 0);
            int jexit = emit(c, OP_JMP_FALSE, 0, 0, 0, 0);

            emit(c, OP_GET_LOCAL, (uint16_t)coll_slot, 0, 0, 0);
            emit(c, OP_GET_LOCAL, (uint16_t)idx_slot, 0, 0, 0);
            emit(c, OP_ITER_GET, 0, 0, 0, 0);
            emit(c, OP_SET_LOCAL_POP, (uint16_t)var_slot, 0, 0, 0);

            int bmark = local_mark(c);
            compile_block_stmts(c, n->body, block_depth + 1);
            local_restore(c, bmark);

            int step_pc = c->fn->code_len;
            emit(c, OP_LOCAL_ADD_IMM, (uint16_t)idx_slot, 0, 0, 1);
            emit(c, OP_JMP, 0, 0, 0, (int32_t)loop_start);

            int loop_end = c->fn->code_len;
            patch_jmp(c, jexit, loop_end);
            loop_pop(c, loop_end, step_pc);
            local_restore(c, mark);
            emit_clear_locals(c, sm);
            return;
        }
        return;
    }

    case AST_SWITCH_STMT: {
        if (!n->children) return;
        int mark = local_mark(c);
        int sm = c->next_slot;
        int scrut_slot = local_alloc_temp(c);
        if (n->condition) compile_expr(c, n->condition);
        else emit(c, OP_NULL, 0, 0, 0, 0);
        emit(c, OP_SET_LOCAL_POP, (uint16_t)scrut_slot, 0, 0, 0);

        int ncl = n->child_count;
        int *case_jmps = calloc((size_t)(ncl + 1), sizeof(int));
        int *case_jcnt = calloc((size_t)(ncl + 1), sizeof(int));
        int **case_jlists = calloc((size_t)(ncl + 1), sizeof(int *));
        int default_idx = -1;

        for (int i = 0; i < ncl; i++) {
            ASTNode *cl = n->children[i];
            if (!cl) continue;
            if (cl->type == AST_DEFAULT_CLAUSE) { default_idx = i; continue; }
            if (cl->type != AST_CASE_CLAUSE) continue;
            case_jlists[i] = malloc((size_t)(cl->child_count + 1) * sizeof(int));
            for (int j = 0; j < cl->child_count; j++) {
                emit(c, OP_GET_LOCAL, (uint16_t)scrut_slot, 0, 0, 0);
                compile_expr(c, cl->children[j]);
                emit(c, OP_EQ, 0, 0, 0, 0);
                case_jlists[i][case_jcnt[i]++] = emit(c, OP_JMP_TRUE, 0, 0, 0, 0);
            }
        }
        int def_jmp = emit(c, OP_JMP, 0, 0, 0, 0);

        loop_push(c, 1); /* switch intercepts break */
        int *end_jmps = malloc((size_t)(ncl + 1) * sizeof(int));
        int end_cnt = 0;

        for (int i = 0; i < ncl; i++) {
            ASTNode *cl = n->children[i];
            if (!cl) continue;
            int body_pc = c->fn->code_len;
            if (i == default_idx) {
                patch_jmp(c, def_jmp, body_pc);
            } else if (cl->type == AST_CASE_CLAUSE) {
                for (int j = 0; j < case_jcnt[i]; j++)
                    patch_jmp(c, case_jlists[i][j], body_pc);
            } else {
                continue;
            }
            if (cl->body) {
                int bmark = local_mark(c);
                compile_block_stmts(c, cl->body, block_depth + 1);
                local_restore(c, bmark);
            }
            end_jmps[end_cnt++] = emit(c, OP_JMP, 0, 0, 0, 0);
        }
        int sw_end = c->fn->code_len;
        if (default_idx < 0) patch_jmp(c, def_jmp, sw_end);
        for (int i = 0; i < end_cnt; i++) patch_jmp(c, end_jmps[i], sw_end);
        loop_pop(c, sw_end, sw_end);

        for (int i = 0; i < ncl; i++) free(case_jlists[i]);
        free(case_jlists);
        free(case_jcnt);
        free(case_jmps);
        free(end_jmps);
        local_restore(c, mark);
        emit_clear_locals(c, sm);
        return;
    }

    case AST_BREAK_STMT: {
        int pc = emit(c, OP_JMP, 0, 0, 0, 0);
        loop_add_break(c, pc);
        return;
    }

    case AST_CONTINUE_STMT: {
        int pc = emit(c, OP_JMP, 0, 0, 0, 0);
        loop_add_continue(c, pc);
        return;
    }

    case AST_RETURN_STMT: {
        ASTNode *rv = n->right ? n->right : n->left;
        if (!rv) {
            emit(c, OP_RET_NULL, 0, 0, 0, 0);
            return;
        }
        if (rv->type == AST_IDENTIFIER && rv->value) {
            int lslot = local_find(c, rv->value);
            if (lslot >= 0) {
                emit(c, OP_RET_LOCAL, (uint16_t)lslot, 0, 0, 0);
                return;
            }
        }
        compile_expr(c, rv);
        emit(c, OP_RET, 0, 0, 0, 0);
        return;
    }

    default:
        /* Expression statement */
        compile_expr(c, n);
        emit(c, OP_POP, 0, 0, 0, 0);
        return;
    }
}

static void pre_register_top_level(VmProg *p, ASTNode *ast) {
    if (!ast) return;
    int cnt = ast->child_count;
    ASTNode *s = (cnt > 0) ? NULL : ast->body;
    int idx = 0;
    for (;;) {
        ASTNode *stmt = (cnt > 0) ? (idx < cnt ? ast->children[idx++] : NULL) : s;
        if (!stmt) break;
        if (cnt == 0) s = stmt->next;

        if (stmt->type == AST_FUNCTION_DECL && stmt->value) {
            prog_add_func(p, stmt->value, stmt->child_count, stmt, 1);
        } else if (stmt->type == AST_CLASS_DECL && stmt->value) {
            char cname[256];
            snprintf(cname, sizeof(cname), " ctor_%s", stmt->value);
            int ctor = prog_add_func(p, cname, 0, stmt, 0);
            prog_add_class(p, stmt, ctor);
            prog_get_or_add_global(p, stmt->value);
        } else if ((stmt->type == AST_VAR_DECL || stmt->type == AST_CONST_DECL) && stmt->value) {
            prog_get_or_add_global(p, stmt->value);
        }
    }
}

static int compile_program(VmProg *p, ASTNode *ast) {
    /* Reserve func 0 for __main__ */
    prog_add_func(p, " __main__", 0, ast, 0);
    pre_register_top_level(p, ast);

    /* Compile all user functions and class constructors */
    for (int fi = 1; fi < p->func_count; fi++) {
        VmFunc *f = &p->funcs[fi];
        Compiler c;
        memset(&c, 0, sizeof(c));
        c.prog = p;
        c.fn = f;
        c.is_main = 0;

        if (f->ast && f->ast->type == AST_CLASS_DECL) {
            /* Class constructor: create fresh object, evaluate & set each field */
            int obj_slot = local_alloc_temp(&c);
            emit(&c, OP_MAKE_OBJECT, 0, 0, 0, 0);
            emit(&c, OP_SET_LOCAL_POP, (uint16_t)obj_slot, 0, 0, 0);
            ASTNode *body = f->ast->body ? f->ast->body : f->ast;
            int nch = body->child_count;
            ASTNode *st = (nch > 0) ? NULL : body->body;
            int k = 0;
            for (;;) {
                ASTNode *stmt = (nch > 0) ? (k < nch ? body->children[k++] : NULL) : st;
                if (!stmt) break;
                if (nch == 0) st = stmt->next;
                if (stmt->type != AST_VAR_DECL && stmt->type != AST_CONST_DECL) {
                    c.failed = 1;
                    break;
                }
                if (!stmt->value) continue;
                int ki = prog_intern_str(p, stmt->value);
                emit(&c, OP_GET_LOCAL, (uint16_t)obj_slot, 0, 0, 0);
                if (stmt->right) compile_expr(&c, stmt->right);
                else emit(&c, OP_NULL, 0, 0, 0, 0);
                emit(&c, OP_PROP_SET, (uint16_t)ki, 0xFFFF, 0, 0);
                emit(&c, OP_POP, 0, 0, 0, 0);
            }
            emit(&c, OP_RET_LOCAL, (uint16_t)obj_slot, 0, 0, 0);
        } else if (f->ast && f->ast->type == AST_FUNCTION_DECL) {
            for (int i = 0; i < f->ast->child_count; i++) {
                ASTNode *param = f->ast->children[i];
                local_declare(&c, (param && param->value) ? param->value : "_");
            }
            compile_block_stmts(&c, f->ast->body, 0);
            emit(&c, OP_RET_NULL, 0, 0, 0, 0);
        }

        f->local_count = c.max_slot;
        local_restore(&c, 0);
        free(c.locals);
        free(c.loops);
        if (c.failed) return 0;
    }

    /* Compile __main__ (func 0) */
    {
        VmFunc *f = &p->funcs[0];
        Compiler c;
        memset(&c, 0, sizeof(c));
        c.prog = p;
        c.fn = f;
        c.is_main = 1;
        compile_block_stmts(&c, ast, 0);
        emit(&c, OP_HALT, 0, 0, 0, 0);
        f->local_count = c.max_slot;
        local_restore(&c, 0);
        free(c.locals);
        free(c.loops);
        if (c.failed) return 0;
    }
    return 1;
}

/* ================================================================
   Slow-Path Helpers (kept out-of-line to keep VM loop tiny & hot)
   ================================================================ */

static SubVal vm_add_slow(SubVal L, SubVal R) {
    if (L.type == VAL_STRING || R.type == VAL_STRING) {
        SubVal ls = (L.type == VAL_STRING) ? L : interp_val_to_str(L);
        SubVal rs = (R.type == VAL_STRING) ? R : interp_val_to_str(R);
        const char *a = ls.sv ? ls.sv : "";
        const char *b = rs.sv ? rs.sv : "";
        size_t la = strlen(a), lb = strlen(b);
        char *buf = malloc(la + lb + 1);
        if (buf) {
            memcpy(buf, a, la);
            memcpy(buf + la, b, lb + 1);
        } else {
            buf = strdup("");
        }
        if (L.type != VAL_STRING) vm_free_fast(ls);
        if (R.type != VAL_STRING) vm_free_fast(rs);
        vm_free_fast(L);
        vm_free_fast(R);
        return vm_make_str_owned(buf);
    }
    if ((L.type == VAL_INT || L.type == VAL_FLOAT) &&
        (R.type == VAL_INT || R.type == VAL_FLOAT)) {
        double a = L.type == VAL_FLOAT ? L.fv : (double)L.iv;
        double b = R.type == VAL_FLOAT ? R.fv : (double)R.iv;
        return vm_make_float(a + b);
    }
    vm_free_fast(L);
    vm_free_fast(R);
    interp_runtime_error_msg("cannot use '+' on incompatible types");
    return vm_make_null();
}

static SubVal vm_num_binop_slow(uint8_t op, SubVal L, SubVal R) {
    if (L.type == VAL_STRING && R.type == VAL_STRING) {
        int cmp = strcmp(L.sv ? L.sv : "", R.sv ? R.sv : "");
        vm_free_fast(L);
        vm_free_fast(R);
        switch (op) {
        case OP_EQ: return vm_make_bool(cmp == 0);
        case OP_NE: return vm_make_bool(cmp != 0);
        case OP_LT: return vm_make_bool(cmp <  0);
        case OP_LE: return vm_make_bool(cmp <= 0);
        case OP_GT: return vm_make_bool(cmp >  0);
        case OP_GE: return vm_make_bool(cmp >= 0);
        default:
            interp_runtime_error_msg("operator not supported for strings");
            return vm_make_null();
        }
    }
    if (op == OP_EQ) {
        int eq = interp_values_equal(L, R);
        vm_free_fast(L); vm_free_fast(R);
        return vm_make_bool(eq);
    }
    if (op == OP_NE) {
        int eq = interp_values_equal(L, R);
        vm_free_fast(L); vm_free_fast(R);
        return vm_make_bool(!eq);
    }
    if ((L.type != VAL_INT && L.type != VAL_FLOAT) ||
        (R.type != VAL_INT && R.type != VAL_FLOAT)) {
        vm_free_fast(L); vm_free_fast(R);
        interp_runtime_error_msg("invalid operand types for operator");
        return vm_make_null();
    }
    double a = L.type == VAL_FLOAT ? L.fv : (double)L.iv;
    double b = R.type == VAL_FLOAT ? R.fv : (double)R.iv;
    switch (op) {
    case OP_SUB: return vm_make_float(a - b);
    case OP_MUL: return vm_make_float(a * b);
    case OP_DIV:
        if (b == 0.0) { interp_runtime_error_msg("division by zero"); return vm_make_null(); }
        return vm_make_float(a / b);
    case OP_MOD:
        if (b == 0.0) { interp_runtime_error_msg("modulo by zero"); return vm_make_null(); }
        return vm_make_float(fmod(a, b));
    case OP_POW: {
        double res = pow(a, b);
        if (L.type == VAL_INT && R.type == VAL_INT) {
            if (R.iv < 0) return vm_make_float(res);
            return vm_make_int((long long)res);
        }
        return vm_make_float(res);
    }
    case OP_LT: return vm_make_bool(a <  b);
    case OP_LE: return vm_make_bool(a <= b);
    case OP_GT: return vm_make_bool(a >  b);
    case OP_GE: return vm_make_bool(a >= b);
    default:
        interp_runtime_error_msg("unsupported binary operator");
        return vm_make_null();
    }
}

/* ================================================================
   Bytecode Execution Engine (Computed Goto)
   ================================================================ */

#define VM_STACK_MAX  131072
#define VM_FRAMES_MAX 16384

typedef struct {
    VmFunc *fn;
    VmInst *ip;
    SubVal *bp;
    int     local_count;
} VmFrame;

static int vm_run(VmProg *prog) {
    SubVal  *stack  = calloc(VM_STACK_MAX, sizeof(SubVal));
    VmFrame *frames = calloc(VM_FRAMES_MAX, sizeof(VmFrame));
    SubVal  *globals = calloc((size_t)(prog->global_count + 1), sizeof(SubVal));
    if (!stack || !frames || !globals) {
        free(stack); free(frames); free(globals);
        return 1;
    }
    for (int i = 0; i < prog->global_count; i++) globals[i] = vm_make_null();
    str_acc_clear();

    VmFunc *cur_fn = &prog->funcs[0];
    VmInst *code = cur_fn->code;
    VmInst *ip = code;
    SubVal *bp = stack;
    SubVal *sp = stack + cur_fn->local_count;
    for (int i = 0; i < cur_fn->local_count; i++) bp[i] = vm_make_null();
    int fp = 0;
    SubVal *consts = prog->consts;
    VmFunc *funcs  = prog->funcs;

#if defined(__GNUC__) || defined(__clang__)
    static const void *dispatch_table[OP_COUNT] = {
        [OP_NOP]                 = &&L_OP_NOP,
        [OP_HALT]                = &&L_OP_HALT,
        [OP_POP]                 = &&L_OP_POP,
        [OP_DUP]                 = &&L_OP_DUP,
        [OP_NULL]                = &&L_OP_NULL,
        [OP_TRUE]                = &&L_OP_TRUE,
        [OP_FALSE]               = &&L_OP_FALSE,
        [OP_INT_IMM]             = &&L_OP_INT_IMM,
        [OP_CONST]               = &&L_OP_CONST,
        [OP_GET_LOCAL]           = &&L_OP_GET_LOCAL,
        [OP_SET_LOCAL]           = &&L_OP_SET_LOCAL,
        [OP_SET_LOCAL_POP]       = &&L_OP_SET_LOCAL_POP,
        [OP_GET_GLOBAL]          = &&L_OP_GET_GLOBAL,
        [OP_SET_GLOBAL]          = &&L_OP_SET_GLOBAL,
        [OP_SET_GLOBAL_POP]      = &&L_OP_SET_GLOBAL_POP,
        [OP_ADD]                 = &&L_OP_ADD,
        [OP_SUB]                 = &&L_OP_SUB,
        [OP_MUL]                 = &&L_OP_MUL,
        [OP_DIV]                 = &&L_OP_DIV,
        [OP_MOD]                 = &&L_OP_MOD,
        [OP_POW]                 = &&L_OP_POW,
        [OP_BAND]                = &&L_OP_BAND,
        [OP_BOR]                 = &&L_OP_BOR,
        [OP_BXOR]                = &&L_OP_BXOR,
        [OP_SHL]                 = &&L_OP_SHL,
        [OP_SHR]                 = &&L_OP_SHR,
        [OP_NEG]                 = &&L_OP_NEG,
        [OP_POS]                 = &&L_OP_POS,
        [OP_NOT]                 = &&L_OP_NOT,
        [OP_BNOT]                = &&L_OP_BNOT,
        [OP_EQ]                  = &&L_OP_EQ,
        [OP_NE]                  = &&L_OP_NE,
        [OP_LT]                  = &&L_OP_LT,
        [OP_LE]                  = &&L_OP_LE,
        [OP_GT]                  = &&L_OP_GT,
        [OP_GE]                  = &&L_OP_GE,
        [OP_JMP]                 = &&L_OP_JMP,
        [OP_JMP_FALSE]           = &&L_OP_JMP_FALSE,
        [OP_JMP_TRUE]            = &&L_OP_JMP_TRUE,
        [OP_JMP_FALSE_KEEP]      = &&L_OP_JMP_FALSE_KEEP,
        [OP_JMP_TRUE_KEEP]       = &&L_OP_JMP_TRUE_KEEP,
        [OP_LOCAL_ADD_IMM]       = &&L_OP_LOCAL_ADD_IMM,
        [OP_LOCAL_ADD_LOCAL]     = &&L_OP_LOCAL_ADD_LOCAL,
        [OP_GLOBAL_ADD_IMM]      = &&L_OP_GLOBAL_ADD_IMM,
        [OP_GLOBAL_ADD_GLOBAL]   = &&L_OP_GLOBAL_ADD_GLOBAL,
        [OP_PUSH_LOCAL_SUB_IMM]  = &&L_OP_PUSH_LOCAL_SUB_IMM,
        [OP_PUSH_LOCAL_ADD_IMM]  = &&L_OP_PUSH_LOCAL_ADD_IMM,
        [OP_JMP_GE_LOCAL_IMM]    = &&L_OP_JMP_GE_LOCAL_IMM,
        [OP_JMP_GT_LOCAL_IMM]    = &&L_OP_JMP_GT_LOCAL_IMM,
        [OP_JMP_GE_GLOBAL_IMM]   = &&L_OP_JMP_GE_GLOBAL_IMM,
        [OP_JMP_GT_GLOBAL_IMM]   = &&L_OP_JMP_GT_GLOBAL_IMM,
        [OP_RET_LOCAL]           = &&L_OP_RET_LOCAL,
        [OP_STR_APPEND_LOCAL]    = &&L_OP_STR_APPEND_LOCAL,
        [OP_STR_APPEND_GLOBAL]   = &&L_OP_STR_APPEND_GLOBAL,
        [OP_CALL_FN]             = &&L_OP_CALL_FN,
        [OP_CALL_BUILTIN]        = &&L_OP_CALL_BUILTIN,
        [OP_CALL_METHOD]         = &&L_OP_CALL_METHOD,
        [OP_CALL_VAL]            = &&L_OP_CALL_VAL,
        [OP_RET]                 = &&L_OP_RET,
        [OP_RET_NULL]            = &&L_OP_RET_NULL,
        [OP_MAKE_ARRAY]          = &&L_OP_MAKE_ARRAY,
        [OP_MAKE_OBJECT]         = &&L_OP_MAKE_OBJECT,
        [OP_INDEX_GET]           = &&L_OP_INDEX_GET,
        [OP_INDEX_SET]           = &&L_OP_INDEX_SET,
        [OP_PROP_GET]            = &&L_OP_PROP_GET,
        [OP_PROP_SET]            = &&L_OP_PROP_SET,
        [OP_PROP_ADD_IMM]        = &&L_OP_PROP_ADD_IMM,
        [OP_ARRAY_PUSH]          = &&L_OP_ARRAY_PUSH,
        [OP_LEN]                 = &&L_OP_LEN,
        [OP_ITER_LEN]            = &&L_OP_ITER_LEN,
        [OP_ITER_GET]            = &&L_OP_ITER_GET,
        [OP_PRINT_ONE]           = &&L_OP_PRINT_ONE,
        [OP_PRINTLN]             = &&L_OP_PRINTLN,
        [OP_CLASS_NEW]           = &&L_OP_CLASS_NEW,
        [OP_CLEAR_LOCALS]        = &&L_OP_CLEAR_LOCALS,
    };
    VmInst ins;
    #define DISPATCH() do { if (interp_aborted()) goto vm_done; ins = *ip++; goto *dispatch_table[ins.op]; } while (0)
    #define TARGET(name) L_##name:
    DISPATCH();
#else
    VmInst ins;
    #define DISPATCH() goto vm_loop
    #define TARGET(name) case name:
    vm_loop:
    if (interp_aborted()) goto vm_done;
    ins = *ip++;
    switch (ins.op) {
#endif

    TARGET(OP_NOP)
        DISPATCH();

    TARGET(OP_HALT)
        goto vm_done;

    TARGET(OP_POP) {
        SubVal v = *--sp;
        vm_free_fast(v);
        DISPATCH();
    }

    TARGET(OP_DUP) {
        SubVal v = sp[-1];
        *sp++ = vm_copy_fast(v);
        DISPATCH();
    }

    TARGET(OP_NULL)
        *sp++ = vm_make_null();
        DISPATCH();

    TARGET(OP_TRUE)
        *sp++ = vm_make_bool(1);
        DISPATCH();

    TARGET(OP_FALSE)
        *sp++ = vm_make_bool(0);
        DISPATCH();

    TARGET(OP_INT_IMM)
        *sp++ = vm_make_int((long long)ins.imm);
        DISPATCH();

    TARGET(OP_CONST)
        *sp++ = vm_copy_fast(consts[ins.a]);
        DISPATCH();

    TARGET(OP_GET_LOCAL)
        *sp++ = vm_copy_fast(bp[ins.a]);
        DISPATCH();

    TARGET(OP_SET_LOCAL) {
        SubVal v = sp[-1];
        vm_free_fast(bp[ins.a]);
        bp[ins.a] = vm_copy_fast(v);
        DISPATCH();
    }

    TARGET(OP_SET_LOCAL_POP) {
        SubVal v = *--sp;
        vm_free_fast(bp[ins.a]);
        bp[ins.a] = v;
        DISPATCH();
    }

    TARGET(OP_CLEAR_LOCALS) {
        for (uint16_t k = ins.a; k < ins.b; k++) {
            vm_free_fast(bp[k]);
            bp[k] = vm_make_null();
        }
        DISPATCH();
    }

    TARGET(OP_GET_GLOBAL)
        *sp++ = vm_copy_fast(globals[ins.a]);
        DISPATCH();

    TARGET(OP_SET_GLOBAL) {
        SubVal v = sp[-1];
        vm_free_fast(globals[ins.a]);
        globals[ins.a] = vm_copy_fast(v);
        DISPATCH();
    }

    TARGET(OP_SET_GLOBAL_POP) {
        SubVal v = *--sp;
        vm_free_fast(globals[ins.a]);
        globals[ins.a] = v;
        DISPATCH();
    }

    TARGET(OP_ADD) {
        SubVal R = *--sp;
        SubVal L = *--sp;
        if (L.type == VAL_INT && R.type == VAL_INT) {
            *sp++ = vm_make_int(L.iv + R.iv);
        } else {
            *sp++ = vm_add_slow(L, R);
        }
        DISPATCH();
    }

    TARGET(OP_SUB) {
        SubVal R = *--sp;
        SubVal L = *--sp;
        if (L.type == VAL_INT && R.type == VAL_INT)
            *sp++ = vm_make_int(L.iv - R.iv);
        else
            *sp++ = vm_num_binop_slow(OP_SUB, L, R);
        DISPATCH();
    }

    TARGET(OP_MUL) {
        SubVal R = *--sp;
        SubVal L = *--sp;
        if (L.type == VAL_INT && R.type == VAL_INT)
            *sp++ = vm_make_int(L.iv * R.iv);
        else
            *sp++ = vm_num_binop_slow(OP_MUL, L, R);
        DISPATCH();
    }

    TARGET(OP_DIV) {
        SubVal R = *--sp;
        SubVal L = *--sp;
        if (L.type == VAL_INT && R.type == VAL_INT) {
            if (R.iv == 0) {
                interp_runtime_error_msg("division by zero");
                *sp++ = vm_make_null();
            } else {
                *sp++ = vm_make_int(L.iv / R.iv);
            }
        } else {
            *sp++ = vm_num_binop_slow(OP_DIV, L, R);
        }
        DISPATCH();
    }

    TARGET(OP_MOD) {
        SubVal R = *--sp;
        SubVal L = *--sp;
        if (L.type == VAL_INT && R.type == VAL_INT) {
            if (R.iv == 0) {
                interp_runtime_error_msg("modulo by zero");
                *sp++ = vm_make_null();
            } else {
                *sp++ = vm_make_int(L.iv % R.iv);
            }
        } else {
            *sp++ = vm_num_binop_slow(OP_MOD, L, R);
        }
        DISPATCH();
    }

    TARGET(OP_POW) {
        SubVal R = *--sp;
        SubVal L = *--sp;
        *sp++ = vm_num_binop_slow(OP_POW, L, R);
        DISPATCH();
    }

    TARGET(OP_BAND) {
        SubVal R = *--sp; SubVal L = *--sp;
        *sp++ = vm_make_int(L.iv & R.iv);
        vm_free_fast(L); vm_free_fast(R);
        DISPATCH();
    }
    TARGET(OP_BOR) {
        SubVal R = *--sp; SubVal L = *--sp;
        *sp++ = vm_make_int(L.iv | R.iv);
        vm_free_fast(L); vm_free_fast(R);
        DISPATCH();
    }
    TARGET(OP_BXOR) {
        SubVal R = *--sp; SubVal L = *--sp;
        *sp++ = vm_make_int(L.iv ^ R.iv);
        vm_free_fast(L); vm_free_fast(R);
        DISPATCH();
    }
    TARGET(OP_SHL) {
        SubVal R = *--sp; SubVal L = *--sp;
        long long sh = (R.type == VAL_FLOAT) ? (long long)R.fv : R.iv;
        if (sh < 0 || sh >= 64) {
            interp_runtime_error_msg("left shift out of range");
            *sp++ = vm_make_null();
        } else {
            *sp++ = vm_make_int(L.iv << sh);
        }
        vm_free_fast(L); vm_free_fast(R);
        DISPATCH();
    }
    TARGET(OP_SHR) {
        SubVal R = *--sp; SubVal L = *--sp;
        long long sh = (R.type == VAL_FLOAT) ? (long long)R.fv : R.iv;
        if (sh < 0 || sh >= 64) {
            interp_runtime_error_msg("right shift out of range");
            *sp++ = vm_make_null();
        } else {
            *sp++ = vm_make_int(L.iv >> sh);
        }
        vm_free_fast(L); vm_free_fast(R);
        DISPATCH();
    }

    TARGET(OP_NEG) {
        SubVal v = *--sp;
        if (v.type == VAL_INT) *sp++ = vm_make_int(-v.iv);
        else if (v.type == VAL_FLOAT) *sp++ = vm_make_float(-v.fv);
        else { vm_free_fast(v); *sp++ = vm_make_int(0); }
        DISPATCH();
    }

    TARGET(OP_POS) {
        SubVal v = *--sp;
        SubVal r = interp_to_number(v);
        vm_free_fast(v);
        *sp++ = r;
        DISPATCH();
    }

    TARGET(OP_NOT) {
        SubVal v = *--sp;
        int t = interp_is_truthy(v);
        vm_free_fast(v);
        *sp++ = vm_make_bool(!t);
        DISPATCH();
    }

    TARGET(OP_BNOT) {
        SubVal v = *--sp;
        long long iv = (v.type == VAL_FLOAT) ? (long long)v.fv : v.iv;
        vm_free_fast(v);
        *sp++ = vm_make_int(~iv);
        DISPATCH();
    }

    TARGET(OP_EQ) {
        SubVal R = *--sp; SubVal L = *--sp;
        if (L.type == VAL_INT && R.type == VAL_INT)
            *sp++ = vm_make_bool(L.iv == R.iv);
        else
            *sp++ = vm_num_binop_slow(OP_EQ, L, R);
        DISPATCH();
    }
    TARGET(OP_NE) {
        SubVal R = *--sp; SubVal L = *--sp;
        if (L.type == VAL_INT && R.type == VAL_INT)
            *sp++ = vm_make_bool(L.iv != R.iv);
        else
            *sp++ = vm_num_binop_slow(OP_NE, L, R);
        DISPATCH();
    }
    TARGET(OP_LT) {
        SubVal R = *--sp; SubVal L = *--sp;
        if (L.type == VAL_INT && R.type == VAL_INT)
            *sp++ = vm_make_bool(L.iv < R.iv);
        else
            *sp++ = vm_num_binop_slow(OP_LT, L, R);
        DISPATCH();
    }
    TARGET(OP_LE) {
        SubVal R = *--sp; SubVal L = *--sp;
        if (L.type == VAL_INT && R.type == VAL_INT)
            *sp++ = vm_make_bool(L.iv <= R.iv);
        else
            *sp++ = vm_num_binop_slow(OP_LE, L, R);
        DISPATCH();
    }
    TARGET(OP_GT) {
        SubVal R = *--sp; SubVal L = *--sp;
        if (L.type == VAL_INT && R.type == VAL_INT)
            *sp++ = vm_make_bool(L.iv > R.iv);
        else
            *sp++ = vm_num_binop_slow(OP_GT, L, R);
        DISPATCH();
    }
    TARGET(OP_GE) {
        SubVal R = *--sp; SubVal L = *--sp;
        if (L.type == VAL_INT && R.type == VAL_INT)
            *sp++ = vm_make_bool(L.iv >= R.iv);
        else
            *sp++ = vm_num_binop_slow(OP_GE, L, R);
        DISPATCH();
    }

    TARGET(OP_JMP)
        ip = code + ins.imm;
        DISPATCH();

    TARGET(OP_JMP_FALSE) {
        SubVal v = *--sp;
        int t = (v.type == VAL_BOOL) ? v.bv : interp_is_truthy(v);
        vm_free_fast(v);
        if (!t) ip = code + ins.imm;
        DISPATCH();
    }

    TARGET(OP_JMP_TRUE) {
        SubVal v = *--sp;
        int t = (v.type == VAL_BOOL) ? v.bv : interp_is_truthy(v);
        vm_free_fast(v);
        if (t) ip = code + ins.imm;
        DISPATCH();
    }

    TARGET(OP_JMP_FALSE_KEEP) {
        SubVal v = sp[-1];
        int t = (v.type == VAL_BOOL) ? v.bv : interp_is_truthy(v);
        if (!t) ip = code + ins.imm;
        DISPATCH();
    }

    TARGET(OP_JMP_TRUE_KEEP) {
        SubVal v = sp[-1];
        int t = (v.type == VAL_BOOL) ? v.bv : interp_is_truthy(v);
        if (t) ip = code + ins.imm;
        DISPATCH();
    }

    /* ---- Hot Superinstructions ---- */

    TARGET(OP_LOCAL_ADD_IMM) {
        SubVal *slot = &bp[ins.a];
        if (slot->type == VAL_INT) {
            slot->iv += (long long)ins.imm;
        } else {
            SubVal L = vm_copy_fast(*slot);
            vm_free_fast(*slot);
            *slot = vm_add_slow(L, vm_make_int((long long)ins.imm));
        }
        DISPATCH();
    }

    TARGET(OP_LOCAL_ADD_LOCAL) {
        SubVal *dst = &bp[ins.a];
        SubVal *src = &bp[ins.b];
        if (dst->type == VAL_INT && src->type == VAL_INT) {
            dst->iv += src->iv;
        } else {
            str_acc_append_slot(dst, vm_copy_fast(*src));
        }
        DISPATCH();
    }

    TARGET(OP_GLOBAL_ADD_IMM) {
        SubVal *slot = &globals[ins.a];
        if (slot->type == VAL_INT) {
            slot->iv += (long long)ins.imm;
        } else {
            SubVal L = vm_copy_fast(*slot);
            vm_free_fast(*slot);
            *slot = vm_add_slow(L, vm_make_int((long long)ins.imm));
        }
        DISPATCH();
    }

    TARGET(OP_GLOBAL_ADD_GLOBAL) {
        SubVal *dst = &globals[ins.a];
        SubVal *src = &globals[ins.b];
        if (dst->type == VAL_INT && src->type == VAL_INT) {
            dst->iv += src->iv;
        } else {
            str_acc_append_slot(dst, vm_copy_fast(*src));
        }
        DISPATCH();
    }

    TARGET(OP_PUSH_LOCAL_SUB_IMM) {
        SubVal v = bp[ins.a];
        if (v.type == VAL_INT)
            *sp++ = vm_make_int(v.iv - (long long)ins.imm);
        else
            *sp++ = vm_num_binop_slow(OP_SUB, vm_copy_fast(v), vm_make_int((long long)ins.imm));
        DISPATCH();
    }

    TARGET(OP_PUSH_LOCAL_ADD_IMM) {
        SubVal v = bp[ins.a];
        if (v.type == VAL_INT)
            *sp++ = vm_make_int(v.iv + (long long)ins.imm);
        else
            *sp++ = vm_add_slow(vm_copy_fast(v), vm_make_int((long long)ins.imm));
        DISPATCH();
    }

    TARGET(OP_JMP_GE_LOCAL_IMM) {
        SubVal v = bp[ins.a];
        if (v.type == VAL_INT) {
            if (v.iv >= (long long)ins.imm) ip = code + ins.c;
        } else {
            SubVal r = vm_num_binop_slow(OP_LT, vm_copy_fast(v), vm_make_int((long long)ins.imm));
            if (!r.bv) ip = code + ins.c;
        }
        DISPATCH();
    }

    TARGET(OP_JMP_GT_LOCAL_IMM) {
        SubVal v = bp[ins.a];
        if (v.type == VAL_INT) {
            if (v.iv > (long long)ins.imm) ip = code + ins.c;
        } else {
            SubVal r = vm_num_binop_slow(OP_LE, vm_copy_fast(v), vm_make_int((long long)ins.imm));
            if (!r.bv) ip = code + ins.c;
        }
        DISPATCH();
    }

    TARGET(OP_JMP_GE_GLOBAL_IMM) {
        SubVal v = globals[ins.a];
        if (v.type == VAL_INT) {
            if (v.iv >= (long long)ins.imm) ip = code + ins.c;
        } else {
            SubVal r = vm_num_binop_slow(OP_LT, vm_copy_fast(v), vm_make_int((long long)ins.imm));
            if (!r.bv) ip = code + ins.c;
        }
        DISPATCH();
    }

    TARGET(OP_JMP_GT_GLOBAL_IMM) {
        SubVal v = globals[ins.a];
        if (v.type == VAL_INT) {
            if (v.iv > (long long)ins.imm) ip = code + ins.c;
        } else {
            SubVal r = vm_num_binop_slow(OP_LE, vm_copy_fast(v), vm_make_int((long long)ins.imm));
            if (!r.bv) ip = code + ins.c;
        }
        DISPATCH();
    }

    TARGET(OP_STR_APPEND_LOCAL) {
        SubVal rhs = *--sp;
        str_acc_append_slot(&bp[ins.a], rhs);
        DISPATCH();
    }

    TARGET(OP_STR_APPEND_GLOBAL) {
        SubVal rhs = *--sp;
        str_acc_append_slot(&globals[ins.a], rhs);
        DISPATCH();
    }

    /* ---- Function Calls & Returns ---- */

    TARGET(OP_CALL_FN) {
        VmFunc *callee = &funcs[ins.a];
        int argc = ins.b;
        if (fp >= VM_FRAMES_MAX - 1 || (sp - stack) + callee->local_count + 64 >= VM_STACK_MAX) {
            interp_runtime_error_msg("maximum recursion depth exceeded");
            goto vm_done;
        }
        frames[fp].fn = cur_fn;
        frames[fp].ip = ip;
        frames[fp].bp = bp;
        frames[fp].local_count = cur_fn->local_count;
        fp++;

        SubVal *new_bp = sp - argc;
        /* Free any excess args, zero-fill missing params + remaining locals */
        if (argc > callee->param_count) {
            for (int i = callee->param_count; i < argc; i++)
                vm_free_fast(new_bp[i]);
        }
        int init_from = (argc < callee->param_count) ? argc : callee->param_count;
        for (int i = init_from; i < callee->local_count; i++)
            new_bp[i] = vm_make_null();

        cur_fn = callee;
        code = callee->code;
        ip = code;
        bp = new_bp;
        sp = new_bp + callee->local_count;
        DISPATCH();
    }

    TARGET(OP_CLASS_NEW) {
        VmFunc *ctor = &funcs[ins.a];
        if (fp >= VM_FRAMES_MAX - 1) {
            interp_runtime_error_msg("maximum recursion depth exceeded");
            goto vm_done;
        }
        frames[fp].fn = cur_fn;
        frames[fp].ip = ip;
        frames[fp].bp = bp;
        frames[fp].local_count = cur_fn->local_count;
        fp++;
        SubVal *new_bp = sp;
        for (int i = 0; i < ctor->local_count; i++) new_bp[i] = vm_make_null();
        cur_fn = ctor;
        code = ctor->code;
        ip = code;
        bp = new_bp;
        sp = new_bp + ctor->local_count;
        DISPATCH();
    }

    TARGET(OP_RET_LOCAL) {
        SubVal res = bp[ins.a];
        bp[ins.a] = vm_make_null(); /* transfer ownership without copy! */
        for (int i = 0; i < cur_fn->local_count; i++)
            vm_free_fast(bp[i]);
        /* Free any remaining expression stack temporaries */
        while (sp > bp + cur_fn->local_count) vm_free_fast(*--sp);
        if (fp == 0) goto vm_done;
        sp = bp;
        fp--;
        cur_fn = frames[fp].fn;
        code = cur_fn->code;
        ip = frames[fp].ip;
        bp = frames[fp].bp;
        *sp++ = res;
        DISPATCH();
    }

    TARGET(OP_RET) {
        SubVal res = *--sp;
        while (sp > bp + cur_fn->local_count) vm_free_fast(*--sp);
        for (int i = 0; i < cur_fn->local_count; i++)
            vm_free_fast(bp[i]);
        if (fp == 0) { vm_free_fast(res); goto vm_done; }
        sp = bp;
        fp--;
        cur_fn = frames[fp].fn;
        code = cur_fn->code;
        ip = frames[fp].ip;
        bp = frames[fp].bp;
        *sp++ = res;
        DISPATCH();
    }

    TARGET(OP_RET_NULL) {
        while (sp > bp + cur_fn->local_count) vm_free_fast(*--sp);
        for (int i = 0; i < cur_fn->local_count; i++)
            vm_free_fast(bp[i]);
        if (fp == 0) goto vm_done;
        sp = bp;
        fp--;
        cur_fn = frames[fp].fn;
        code = cur_fn->code;
        ip = frames[fp].ip;
        bp = frames[fp].bp;
        *sp++ = vm_make_null();
        DISPATCH();
    }

    TARGET(OP_CALL_BUILTIN) {
        const char *bname = consts[ins.a].sv;
        int argc = ins.b;
        SubVal *argv = sp - argc;
        SubVal res = interp_call_builtin_vals(bname, argv, argc);
        for (int i = 0; i < argc; i++) vm_free_fast(argv[i]);
        sp = argv;
        *sp++ = res;
        DISPATCH();
    }

    TARGET(OP_CALL_METHOD) {
        const char *mname = consts[ins.a].sv;
        int argc = ins.b;
        SubVal *argv = sp - argc;
        SubVal recv = argv[-1];
        SubVal res = interp_call_method_vals(recv, mname, argv, argc);
        for (int i = 0; i < argc; i++) vm_free_fast(argv[i]);
        vm_free_fast(recv);
        sp = argv - 1;
        *sp++ = res;
        DISPATCH();
    }

    TARGET(OP_CALL_VAL) {
        int argc = ins.b;
        SubVal *argv = sp - argc;
        SubVal fnv = argv[-1];
        if (fnv.type == VAL_FUNC && fnv.fn) {
            int found = -1;
            for (int i = 1; i < prog->func_count; i++) {
                if (funcs[i].ast == fnv.fn) { found = i; break; }
            }
            if (found >= 0) {
                /* Shift args down over fnv and invoke */
                memmove(argv - 1, argv, (size_t)argc * sizeof(SubVal));
                sp--;
                VmFunc *callee = &funcs[found];
                if (fp >= VM_FRAMES_MAX - 1) {
                    interp_runtime_error_msg("maximum recursion depth exceeded");
                    goto vm_done;
                }
                frames[fp].fn = cur_fn;
                frames[fp].ip = ip;
                frames[fp].bp = bp;
                frames[fp].local_count = cur_fn->local_count;
                fp++;
                SubVal *new_bp = sp - argc;
                if (argc > callee->param_count) {
                    for (int i = callee->param_count; i < argc; i++) vm_free_fast(new_bp[i]);
                }
                int init_from = (argc < callee->param_count) ? argc : callee->param_count;
                for (int i = init_from; i < callee->local_count; i++) new_bp[i] = vm_make_null();
                cur_fn = callee;
                code = callee->code;
                ip = code;
                bp = new_bp;
                sp = new_bp + callee->local_count;
                DISPATCH();
            }
        }
        for (int i = 0; i < argc; i++) vm_free_fast(argv[i]);
        vm_free_fast(fnv);
        sp = argv - 1;
        interp_runtime_error_msg("value is not callable");
        *sp++ = vm_make_null();
        DISPATCH();
    }

    /* ---- Collections, Properties, Indexing ---- */

    TARGET(OP_MAKE_ARRAY) {
        int n = ins.a;
        SubVal arr = interp_make_array();
        SubVal *base = sp - n;
        for (int i = 0; i < n; i++)
            interp_array_push(arr.arr, base[i]);
        sp = base;
        *sp++ = arr;
        DISPATCH();
    }

    TARGET(OP_MAKE_OBJECT) {
        int pairs = ins.a;
        SubVal obj = interp_make_object();
        SubVal *base = sp - pairs * 2;
        for (int i = 0; i < pairs; i++) {
            SubVal k = base[i * 2];
            SubVal v = base[i * 2 + 1];
            if (k.type == VAL_STRING) {
                interp_object_set(obj.obj, k.sv ? k.sv : "", v);
                vm_free_fast(k);
            } else {
                SubVal ks = interp_val_to_str(k);
                interp_object_set(obj.obj, ks.sv ? ks.sv : "", v);
                vm_free_fast(ks);
                vm_free_fast(k);
            }
        }
        sp = base;
        *sp++ = obj;
        DISPATCH();
    }

    TARGET(OP_ARRAY_PUSH) {
        SubVal val = *--sp;
        SubVal arr = *--sp;
        if (arr.type == VAL_ARRAY && arr.arr) {
            interp_array_push(arr.arr, val);
            vm_free_fast(arr);
            *sp++ = vm_make_null();
        } else {
            vm_free_fast(val);
            vm_free_fast(arr);
            interp_runtime_error_msg("push() requires an array as first argument");
            *sp++ = vm_make_null();
        }
        DISPATCH();
    }

    TARGET(OP_LEN) {
        SubVal v = *--sp;
        long long res = 0;
        if (v.type == VAL_STRING) res = (long long)strlen(v.sv ? v.sv : "");
        else if (v.type == VAL_ARRAY  && v.arr) res = (long long)v.arr->count;
        else if (v.type == VAL_OBJECT && v.obj) res = (long long)v.obj->count;
        vm_free_fast(v);
        *sp++ = vm_make_int(res);
        DISPATCH();
    }

    TARGET(OP_INDEX_GET) {
        SubVal idx = *--sp;
        SubVal cont = *--sp;
        if (cont.type == VAL_ARRAY && cont.arr) {
            long long i = (idx.type == VAL_INT) ? idx.iv
                        : (idx.type == VAL_FLOAT ? (long long)idx.fv : (idx.type == VAL_BOOL ? idx.bv : 0));
            if (i < 0) i += cont.arr->count;
            if (i < 0 || i >= cont.arr->count) {
                char msg[96];
                snprintf(msg, sizeof(msg), "array index %lld out of bounds [0, %d)", i, cont.arr->count);
                vm_free_fast(cont); vm_free_fast(idx);
                interp_runtime_error_msg(msg);
                *sp++ = vm_make_null();
            } else {
                SubVal res = vm_copy_fast(cont.arr->items[i]);
                vm_free_fast(cont); vm_free_fast(idx);
                *sp++ = res;
            }
        } else if (cont.type == VAL_STRING) {
            long long i = (idx.type == VAL_INT) ? idx.iv : (long long)idx.fv;
            const char *s = cont.sv ? cont.sv : "";
            long long slen = (long long)strlen(s);
            if (i < 0) i += slen;
            if (i < 0 || i >= slen) {
                char msg[96];
                snprintf(msg, sizeof(msg), "string index %lld out of bounds", i);
                vm_free_fast(cont); vm_free_fast(idx);
                interp_runtime_error_msg(msg);
                *sp++ = vm_make_null();
            } else {
                char *ch = malloc(2);
                ch[0] = s[i]; ch[1] = '\0';
                vm_free_fast(cont); vm_free_fast(idx);
                *sp++ = vm_make_str_owned(ch);
            }
        } else if (cont.type == VAL_OBJECT && cont.obj) {
            SubVal ks = (idx.type == VAL_STRING) ? idx : interp_val_to_str(idx);
            SubVal res = vm_copy_fast(interp_object_get(cont.obj, ks.sv ? ks.sv : ""));
            if (idx.type != VAL_STRING) vm_free_fast(ks);
            vm_free_fast(cont); vm_free_fast(idx);
            *sp++ = res;
        } else {
            vm_free_fast(cont); vm_free_fast(idx);
            interp_runtime_error_msg("cannot index into value");
            *sp++ = vm_make_null();
        }
        DISPATCH();
    }

    TARGET(OP_INDEX_SET) {
        SubVal val = *--sp;
        SubVal idx = *--sp;
        SubVal cont = *--sp;
        if (cont.type == VAL_ARRAY && cont.arr) {
            if (cont.arr->frozen) {
                vm_free_fast(cont); vm_free_fast(idx); vm_free_fast(val);
                interp_runtime_error_msg("cannot modify element of frozen array");
                *sp++ = vm_make_null();
                DISPATCH();
            }
            long long i = (idx.type == VAL_INT) ? idx.iv
                        : (idx.type == VAL_FLOAT ? (long long)idx.fv : 0);
            if (i < 0) i += cont.arr->count;
            if (i < 0 || i >= cont.arr->count) {
                char msg[96];
                snprintf(msg, sizeof(msg), "array index %lld out of bounds [0, %d)", i, cont.arr->count);
                vm_free_fast(cont); vm_free_fast(idx); vm_free_fast(val);
                interp_runtime_error_msg(msg);
                *sp++ = vm_make_null();
            } else {
                vm_free_fast(cont.arr->items[i]);
                cont.arr->items[i] = vm_copy_fast(val);
                vm_free_fast(cont); vm_free_fast(idx);
                *sp++ = val;
            }
        } else if (cont.type == VAL_OBJECT && cont.obj) {
            SubVal ks = (idx.type == VAL_STRING) ? idx : interp_val_to_str(idx);
            interp_object_set(cont.obj, ks.sv ? ks.sv : "", vm_copy_fast(val));
            if (idx.type != VAL_STRING) vm_free_fast(ks);
            vm_free_fast(cont); vm_free_fast(idx);
            *sp++ = val;
        } else {
            vm_free_fast(cont); vm_free_fast(idx); vm_free_fast(val);
            interp_runtime_error_msg("cannot assign by index on this type");
            *sp++ = vm_make_null();
        }
        DISPATCH();
    }

    TARGET(OP_PROP_GET) {
        SubVal obj = *--sp;
        const char *key = consts[ins.a].sv;
        if (obj.type == VAL_OBJECT && obj.obj) {
            SubObject *o = obj.obj;
            uint16_t ic = ins.b;
            if (ic < (uint16_t)o->count && strcmp(o->keys[ic], key) == 0) {
                SubVal res = vm_copy_fast(o->values[ic]);
                vm_free_fast(obj);
                *sp++ = res;
                DISPATCH();
            }
            if (strcmp(key, "length") == 0) {
                long long n = o->count;
                vm_free_fast(obj);
                *sp++ = vm_make_int(n);
                DISPATCH();
            }
            int found = interp_object_find(o, key);
            if (found >= 0) {
                if (found < 65535) ip[-1].b = (uint16_t)found;
                SubVal res = vm_copy_fast(o->values[found]);
                vm_free_fast(obj);
                *sp++ = res;
                DISPATCH();
            }
            vm_free_fast(obj);
            char msg[128];
            snprintf(msg, sizeof(msg), "undefined object property '%s'", key);
            interp_runtime_error_msg(msg);
            *sp++ = vm_make_null();
            DISPATCH();
        }
        if (obj.type == VAL_ARRAY && obj.arr && strcmp(key, "length") == 0) {
            long long n = obj.arr->count;
            vm_free_fast(obj);
            *sp++ = vm_make_int(n);
            DISPATCH();
        }
        if (obj.type == VAL_STRING && strcmp(key, "length") == 0) {
            long long n = (long long)strlen(obj.sv ? obj.sv : "");
            vm_free_fast(obj);
            *sp++ = vm_make_int(n);
            DISPATCH();
        }
        vm_free_fast(obj);
        char msg[128];
        snprintf(msg, sizeof(msg), "cannot access property '%s'", key);
        interp_runtime_error_msg(msg);
        *sp++ = vm_make_null();
        DISPATCH();
    }

    TARGET(OP_PROP_SET) {
        SubVal val = *--sp;
        SubVal obj = *--sp;
        const char *key = consts[ins.a].sv;
        if (obj.type == VAL_OBJECT && obj.obj) {
            SubObject *o = obj.obj;
            uint16_t ic = ins.b;
            if (!o->frozen && !o->guards && !o->timeline &&
                ic < (uint16_t)o->count && strcmp(o->keys[ic], key) == 0) {
                vm_free_fast(o->values[ic]);
                o->values[ic] = vm_copy_fast(val);
                vm_free_fast(obj);
                *sp++ = val;
                DISPATCH();
            }
            interp_object_set(o, key, vm_copy_fast(val));
            int found = interp_object_find(o, key);
            if (found >= 0 && found < 65535) ip[-1].b = (uint16_t)found;
            vm_free_fast(obj);
            *sp++ = val;
        } else {
            vm_free_fast(obj); vm_free_fast(val);
            interp_runtime_error_msg("cannot set property on non-object");
            *sp++ = vm_make_null();
        }
        DISPATCH();
    }

    TARGET(OP_PROP_ADD_IMM) {
        SubVal obj = *--sp;
        const char *key = consts[ins.a].sv;
        if (obj.type == VAL_OBJECT && obj.obj) {
            SubObject *o = obj.obj;
            int found = -1;
            uint16_t ic = ins.b;
            if (ic < (uint16_t)o->count && strcmp(o->keys[ic], key) == 0) {
                found = (int)ic;
            } else {
                found = interp_object_find(o, key);
                if (found >= 0 && found < 65535) ip[-1].b = (uint16_t)found;
            }
            if (found >= 0) {
                SubVal *slot = &o->values[found];
                if (o->frozen || o->guards || o->timeline) {
                    SubVal updated = (slot->type == VAL_INT)
                        ? vm_make_int(slot->iv + (long long)ins.imm)
                        : vm_add_slow(vm_copy_fast(*slot), vm_make_int((long long)ins.imm));
                    interp_object_set(o, key, updated);
                } else if (slot->type == VAL_INT) {
                    slot->iv += (long long)ins.imm;
                } else {
                    SubVal L = vm_copy_fast(*slot);
                    vm_free_fast(*slot);
                    *slot = vm_add_slow(L, vm_make_int((long long)ins.imm));
                }
            } else {
                vm_free_fast(obj);
                char msg[128];
                snprintf(msg, sizeof(msg), "undefined object property '%s'", key);
                interp_runtime_error_msg(msg);
                DISPATCH();
            }
            vm_free_fast(obj);
        } else {
            vm_free_fast(obj);
            interp_runtime_error_msg("cannot update property on non-object");
        }
        DISPATCH();
    }

    TARGET(OP_ITER_LEN) {
        SubVal coll = sp[-1];
        if (coll.type == VAL_ARRAY && coll.arr) {
            *sp++ = vm_make_int(coll.arr->count);
        } else if (coll.type == VAL_STRING) {
            *sp++ = vm_make_int((long long)strlen(coll.sv ? coll.sv : ""));
        } else {
            interp_runtime_error_msg("cannot iterate over value");
            *sp++ = vm_make_int(0);
        }
        DISPATCH();
    }

    TARGET(OP_ITER_GET) {
        SubVal idx = *--sp;
        SubVal coll = *--sp;
        long long i = idx.iv;
        if (coll.type == VAL_ARRAY && coll.arr && i >= 0 && i < coll.arr->count) {
            SubVal res = vm_copy_fast(coll.arr->items[i]);
            vm_free_fast(coll);
            *sp++ = res;
        } else if (coll.type == VAL_STRING && coll.sv) {
            char *ch = malloc(2);
            ch[0] = coll.sv[i]; ch[1] = '\0';
            vm_free_fast(coll);
            *sp++ = vm_make_str_owned(ch);
        } else {
            vm_free_fast(coll);
            *sp++ = vm_make_null();
        }
        DISPATCH();
    }

    TARGET(OP_PRINT_ONE) {
        SubVal v = *--sp;
        if (ins.a == 0) {
            interp_print_val(v);
            fputc('\n', stdout);
        } else {
            SubVal s = interp_val_to_str(v);
            fputs(s.sv ? s.sv : "", stderr);
            vm_free_fast(s);
            fputc('\n', stderr);
        }
        vm_free_fast(v);
        DISPATCH();
    }

    TARGET(OP_PRINTLN) {
        int n = ins.a;
        FILE *out = (ins.b == 0) ? stdout : stderr;
        SubVal *base = sp - n;
        for (int i = 0; i < n; i++) {
            if (i > 0) fputc(' ', out);
            if (ins.b == 0) {
                interp_print_val(base[i]);
            } else {
                SubVal s = interp_val_to_str(base[i]);
                fputs(s.sv ? s.sv : "", stderr);
                vm_free_fast(s);
            }
            vm_free_fast(base[i]);
        }
        fputc('\n', out);
        sp = base;
        *sp++ = vm_make_null();
        DISPATCH();
    }

#if !defined(__GNUC__) && !defined(__clang__)
    default:
        goto vm_done;
    }
#endif

vm_done:
    /* Clean up live stack values & globals */
    while (sp > stack) vm_free_fast(*--sp);
    for (int i = 0; i < prog->global_count; i++)
        vm_free_fast(globals[i]);
    str_acc_clear();
    free(globals);
    free(frames);
    free(stack);
    return interp_aborted() ? 1 : 0;
}

int vm_try_execute(ASTNode *ast, int *exit_code_out) {
    if (!g_vm_enabled || !ast) return 0;
    if (!vm_ast_supported(ast, 0)) return 0;

    VmProg prog;
    prog_init(&prog);
    if (!compile_program(&prog, ast)) {
        prog_free(&prog);
        return 0;
    }

    int rc = vm_run(&prog);
    prog_free(&prog);
    if (exit_code_out) *exit_code_out = rc;
    return 1;
}
