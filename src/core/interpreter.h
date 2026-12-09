/* ============================================================
   SUB Language Interpreter - Runtime Header
   Professional-grade tree-walking interpreter with full
   operator support, control flow, try/catch, arrays, objects,
   string/array methods, and comprehensive builtins.
   ============================================================ */

#ifndef INTERPRETER_H
#define INTERPRETER_H

#include "sub_compiler.h"

/* ---------- Forward Declarations ---------- */

struct SubVal;
typedef struct SubVal SubVal;
typedef struct SubProvenance SubProvenance;
struct SubFastMap;
struct SubGuard;
struct SubTimeline;
struct SubForeign;

/* ---------- Cycle-Collecting GC Header ---------- */

typedef enum {
    GC_KIND_ARRAY  = 1,
    GC_KIND_OBJECT = 2
} SubGcKind;

typedef struct SubGcHeader {
    struct SubGcHeader *prev;
    struct SubGcHeader *next;
    int                 gc_refs;
    unsigned char       kind;       /* SubGcKind */
    unsigned char       mark;       /* 0 = white, 1 = live, 2 = dying */
    unsigned char       visiting;   /* cycle guard for print_val / val_to_str */
} SubGcHeader;

/* ---------- Dynamic Array Value ---------- */

typedef struct SubArray {
    SubGcHeader   gc;
    SubVal       *items;
    int           count;
    int           capacity;
    int           refcount;
    unsigned char frozen;
} SubArray;

/* ---------- Dynamic Object Value ---------- */

typedef struct SubObject {
    SubGcHeader         gc;
    char              **keys;
    SubVal             *values;
    struct SubFastMap  *index;
    struct SubGuard    *guards;
    struct SubTimeline *timeline;
    int                 count;
    int                 capacity;
    int                 refcount;
    unsigned char       frozen;
} SubObject;

/* ---------- Runtime Value ---------- */

typedef enum {
    VAL_INT,
    VAL_FLOAT,
    VAL_STRING,
    VAL_BOOL,
    VAL_NULL,
    VAL_FUNC,
    VAL_ARRAY,
    VAL_OBJECT,
    VAL_FOREIGN
} ValType;

struct SubVal {
    ValType type;
    union {
        long long          iv;
        double             fv;
        char              *sv;
        int                bv;
        ASTNode           *fn;      /* function declaration AST node   */
        SubArray          *arr;
        SubObject         *obj;
        struct SubForeign *foreign; /* live foreign runtime/FFI handle */
    };
    SubProvenance *provenance;
};

/* ---------- Environment (Variable Scope) ---------- */

typedef struct EnvEntry {
    char           *name;
    SubVal          val;
    int             slot;      /* index in env->slots, or -1 if not yet assigned */
    struct EnvEntry *next;
} EnvEntry;

typedef struct Env {
    EnvEntry    *vars;
    EnvEntry   **slots;      /* array of EnvEntry pointers for fast indexed access */
    int          slot_count; /* number of slots in use (next free index) */
    int          slot_capacity; /* allocated size of slots array */
    struct Env  *parent;
    int          returning;   /* return flag  - propagates up   */
    int          breaking;    /* break   flag - consumed by loop */
    int          continuing;  /* continue flag - consumed by loop */
    SubVal       ret_val;
} Env;

/* ---------- Environment Operations ---------- */

Env   *env_new(Env *parent);
void   env_free(Env *env);
/* env_get/env_set with node hint: when node->resolved_slot >= 0, use direct
   slot access instead of linear name search. Pass NULL for call sites without
   an AST node (e.g. builtins). */
SubVal env_get_node(ASTNode *node, Env *env, const char *name);
SubVal env_get(Env *env, const char *name);
void   env_set_node(ASTNode *node, Env *env, const char *name, SubVal val);
void   env_set(Env *env, const char *name, SubVal val);
void   env_define(Env *env, const char *name, SubVal val);

/* One-time pass after parsing: resolve every AST_IDENTIFIER to a
   (depth, slot) pair so env_get_node/env_set_node can use O(1) access. */
void resolve_variables(ASTNode *node);

/* ---------- Interpreter Entry Points ---------- */

SubVal eval(ASTNode *node, Env *env);
int    interpret_file(const char *path);
int    interpret_source(const char *source, Env *env);
void   interp_set_args(int argc, char **argv);

/* ---------- Runtime Error Policy ---------- */

/* A runtime error aborts the program with exit code 70 by default. A REPL
   should enable REPL mode instead, so that an error abandons only the line
   being evaluated and the session (and everything defined in it) survives.
   Call interp_clear_abort() before evaluating each REPL line. */
void interp_set_repl_mode(int enabled);
void interp_clear_abort(void);
int  interp_aborted(void);

#endif /* INTERPRETER_H */
