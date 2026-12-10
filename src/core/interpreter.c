/* ============================================================
   SUB Language Interpreter - Runtime Implementation
   Professional-grade tree-walking interpreter.

   Supported features:
     - Full operator suite (+, -, *, /, %, **, &, |, ^, ~, <<, >>)
     - Compound assignment (+=, -=, *=, /=, %=)
     - Pre/post increment and decrement (++, --)
     - Unary plus (+) and bitwise NOT (~)
     - Break and continue with proper loop propagation
     - For-in iteration over strings and arrays
     - Do-while loops
     - Try / catch / throw exception handling
     - Array and object literals
     - Member access (obj.prop, obj.method())
     - Ternary expressions (cond ? a : b)
     - Float modulo via fmod()
     - 22+ builtin functions
     - String methods: .length, .upper(), .lower(), .substring(),
       .split(), .contains(), .replace(), .trim(), .char_at()
     - Array methods: .length, .push(), .pop(), .join()
   ============================================================ */

#define _GNU_SOURCE
#include "interpreter.h"
#include "vm.h"
#include "module.h"
#include "sub_fast.h"
#include "sub_tls.h"
#include "sub_db.h"
#include "foreign.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <stdarg.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <dirent.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <unistd.h>
#else
#include <direct.h>
#include <io.h>
#include <process.h>
#define mkdir(path, mode) _mkdir(path)
#define chmod _chmod
#define rmdir _rmdir
#define stat _stat
#define S_ISDIR(mode) (((mode) & _S_IFDIR) != 0)
#endif
/* Networking builtins (net_fetch / net_post / net_download) speak plain
   HTTP over POSIX sockets. Windows gets a stub that reports the same
   runtime error the interpreter reports for other unsupported things. */
#ifndef _WIN32
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>   /* sockaddr_in / sockaddr_in6. glibc's
                             <sys/socket.h> pulls this in transitively, so
                             Linux builds never noticed its absence;
                             FreeBSD's headers do not, and clang failed on
                             the incomplete types. */
#include <netdb.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <signal.h>
#define SUB_NET_POSIX 1
#else
#define SUB_NET_POSIX 0
/* No winsock2.h / ws2tcpip.h here on purpose: winnt.h declares the
   TOKEN_INFORMATION_CLASS enumerator `TokenType`, which collides with
   SUB's own TokenType typedef (see the long note in windows_compat.h).
   The net builtins are a runtime-error stub on Windows anyway, so the
   socket headers buy nothing and break every MinGW build that includes
   this file. */
void* __stdcall LoadLibraryA(const char *lpLibFileName);
void* __stdcall GetProcAddress(void *hModule, const char *lpProcName);
int   __stdcall FreeLibrary(void *hLibModule);
void  __stdcall Sleep(unsigned int dwMilliseconds);
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32")
#endif
#endif
#ifndef _WIN32
#include <sys/resource.h>
#endif

/* ================================================================
   Global State
   ================================================================ */

static SubVal NULL_VAL = {VAL_NULL, {.iv = 0}, NULL};
static int g_provenance_enabled = 0;
static SubProvenance *g_binary_left = NULL;
static SubProvenance *g_binary_right = NULL;

#define PROVENANCE_MAX_DEPTH 64

struct SubProvenance {
    int refs;
    int line;
    int runtime;
    char *operation;
    struct SubProvenance *parents[2];
};

static void provenance_retain(SubProvenance *p) {
    if (p) p->refs++;
}

static void provenance_release(SubProvenance *p) {
    if (!p || --p->refs > 0) return;
    provenance_release(p->parents[0]);
    provenance_release(p->parents[1]);
    free(p->operation);
    free(p);
}

static SubProvenance *provenance_new(int line, const char *operation,
                                     int runtime, SubProvenance *a,
                                     SubProvenance *b) {
    if (!g_provenance_enabled) return NULL;
    SubProvenance *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->refs = 1;
    p->line = line;
    p->runtime = runtime;
    p->operation = strdup(operation ? operation : "value");
    p->parents[0] = a;
    p->parents[1] = b;
    provenance_retain(a);
    provenance_retain(b);
    return p;
}

static char *ast_expression_text(ASTNode *node) {
    if (!node) return strdup("value");
    if (node->type == AST_IDENTIFIER || node->type == AST_LITERAL)
        return strdup(node->value ? node->value : "value");
    if (node->type == AST_WHY_EXPR)
        return strdup("why");
    if (node->type == AST_BINARY_EXPR || node->type == AST_ASSIGN_STMT) {
        char *l = ast_expression_text(node->left);
        char *r = ast_expression_text(node->right);
        size_t n = strlen(l) + strlen(r) + strlen(node->value ? node->value : "=") + 5;
        char *s = malloc(n);
        if (s) snprintf(s, n, "%s %s %s", l, node->value ? node->value : "=", r);
        free(l); free(r);
        return s ? s : strdup("expression");
    }
    if (node->type == AST_CALL_EXPR) {
        size_t n = strlen(node->value ? node->value : "call") + 3;
        for (int i = 0; i < node->child_count; i++) {
            char *a = ast_expression_text(node->children[i]);
            n += strlen(a) + 2;
            free(a);
        }
        char *s = malloc(n);
        if (!s) return strdup("call()");
        snprintf(s, n, "%s(", node->value ? node->value : "call");
        for (int i = 0; i < node->child_count; i++) {
            char *a = ast_expression_text(node->children[i]);
            if (i) strcat(s, ", ");
            strcat(s, a);
            free(a);
        }
        strcat(s, ")");
        return s;
    }
    return strdup("expression");
}

static void provenance_attach(SubVal *v, ASTNode *node, const char *label,
                              SubProvenance *a, SubProvenance *b, int runtime) {
    if (!g_provenance_enabled || !v) return;
    char *text = label ? strdup(label) : ast_expression_text(node);
    SubProvenance *next = provenance_new(node ? node->line : 0, text, runtime, a, b);
    provenance_release(v->provenance);
    v->provenance = next;
    free(text);
}

static int ast_contains_why(ASTNode *node) {
    if (!node) return 0;
    if (node->type == AST_WHY_EXPR) return 1;
    if (ast_contains_why(node->left) || ast_contains_why(node->right) ||
        ast_contains_why(node->condition)) return 1;
    if (node->child_count > 0) {
        for (int i = 0; i < node->child_count; i++)
            if (ast_contains_why(node->children[i])) return 1;
        if (node->body && node->children[0] != node->body) {
            if (ast_contains_why(node->body)) return 1;
        }
    } else if (node->body) {
        for (ASTNode *s = node->body; s; s = s->next)
            if (ast_contains_why(s)) return 1;
    }
    return 0;
}

/* Read an integer out of a value whatever numeric form it arrived in.

   iv and fv share a union, so reading iv directly from a float value
   reinterprets the double's bit pattern as an integer. That is what made
   range(3.0) iterate ten times instead of three, and it is the same fault
   that made int(3.9) return 4615964438073389875. Every place that needs an
   integer out of a user-supplied value goes through this. */
static long long val_as_int(SubVal v) {
    switch (v.type) {
        case VAL_INT:   return v.iv;
        case VAL_FLOAT: return (long long)v.fv;
        case VAL_BOOL:  return v.bv ? 1 : 0;
        default:        return 0;
    }
}


/* Exception handling state (checked at every eval entry) */
static SubVal g_exception    = {VAL_NULL, {.iv = 0}, NULL};
static int    g_exception_thrown = 0;
static int    g_try_depth         = 0; /* >0 inside try or tx: guard/freeze errors throw catchable exceptions */
static int    g_suppress_guards   = 0; /* >0 during internal restore/undo/redo */
static int    g_suppress_timeline = 0; /* >0 during internal restore/undo/redo */
static Env   *g_active_env        = NULL;

/* ---- Runtime error policy ----
   Continuing after a runtime error with a null placeholder is the worst of
   both worlds: the user sees a warning scroll past and still gets wrong
   results, from a process that exits 0. So an error is fatal (exit 70).

   A REPL is the one place where that is too harsh — killing the process over
   a typo would discard everything defined in the session — so it aborts just
   the line under evaluation. g_runtime_aborted unwinds the evaluator the same
   way the return/break flags do; it is deliberately separate from the
   try/catch exception state so that runtime errors stay uncatchable in both
   modes rather than behaving differently depending on how you ran the code. */
static int g_repl_mode       = 0;
static int g_runtime_aborted = 0;
static int g_argc = 0;
static char **g_argv = NULL;

void interp_set_args(int argc, char **argv) {
    g_argc = argc;
    g_argv = argv;
}

void interp_set_repl_mode(int enabled) { g_repl_mode = enabled ? 1 : 0; }
void interp_clear_abort(void)          { g_runtime_aborted = 0; }
int  interp_aborted(void)              { return g_runtime_aborted; }

static void runtime_error(const char *fmt, ...) {
    /* Once an abort is pending every enclosing eval() is bailing out, so any
       follow-on complaint is noise about a value the error itself created. */
    if (g_runtime_aborted) return;

    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "RuntimeError: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);

    if (!g_repl_mode) exit(70);
    g_runtime_aborted = 1;
}

/* ---- Recursion guard ----
   A SUB-level call nests many C-level eval() frames, so runaway recursion
   overflows the C stack and the OS kills the process with no diagnostic.
   We measure how much stack the evaluator has actually consumed rather than
   counting calls: a fixed call limit can't be right on both an 8 MiB Linux
   stack and a 1 MiB Windows one, and it silently stops guarding whenever a
   frame grows. */
/* The base is kept as an integer, not a pointer. It is only ever used to
   subtract one stack address from another and is never dereferenced, and
   storing it as a char* made newer gcc report -Wdangling-pointer for
   holding the address of a local past its lifetime - which would fail the
   -Werror build the moment a runner picked up that compiler. */
static uintptr_t g_stack_base   = 0;
static size_t    g_stack_budget = 0;

/* Set when the interpreter runs on a dedicated big-stack thread (see
   interp_run_on_big_stack): the budget then reflects that thread's actual
   stack, not the main thread's RLIMIT_STACK of a few megabytes. */
static size_t g_thread_stack_size = 0;

static void interp_stack_guard_init(void) {
    char probe;
    g_stack_base = (uintptr_t)&probe;

    size_t limit = g_thread_stack_size;
    if (limit == 0) limit = (size_t)1 << 20;  /* Windows default: 1 MiB */
#ifndef _WIN32
    struct rlimit rl;
    if (g_thread_stack_size == 0 && getrlimit(RLIMIT_STACK, &rl) == 0 &&
        rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur > 0)
        limit = (size_t)rl.rlim_cur;
    else if (g_thread_stack_size == 0)
        limit = (size_t)8 << 20;
#endif
    /* Spend at most half the stack so the error is reported well before the
       real overflow, leaving room for the frames below us. */
    g_stack_budget = limit / 2;
    if (getenv("SUB_DEBUG_STACK")) fprintf(stderr, "[guard] budget=%zu MB\n", g_stack_budget >> 20);
}

static void interp_check_stack(void) {
    char probe;
    uintptr_t here = (uintptr_t)&probe;
    if (!g_stack_base) interp_stack_guard_init();
    size_t used = (size_t)(g_stack_base > here
                           ? g_stack_base - here
                           : here - g_stack_base);
    if (used > g_stack_budget)
        runtime_error("max recursion depth exceeded");
}

/* ================================================================
   Forward Declarations
   ================================================================ */

static SubVal eval_block(ASTNode *node, Env *env);
static void   val_free(SubVal v);
static void   print_val(SubVal v);
static SubVal val_to_str(SubVal v);
static const char *type_name(ValType t);
static void array_push(SubArray *arr, SubVal item);
static int  object_check_guards(SubObject *obj, const char *key, SubVal new_val, int existed, SubVal old_val);
static void timeline_record(SubObject *obj, const char *key, int had_before, SubVal old_val, SubVal new_val);
static void raise_state_error(const char *fmt, ...);

/* Networking builtins (defined near the bottom, after the helpers they
   use; eval()'s builtin dispatch appears earlier in the file). */
static char *net_http_request(const char *method, const char *url,
                              const char *body, int *status_out,
                              size_t *body_len_out);

/* ================================================================
   Value Constructors
   ================================================================ */

static SubVal make_int(long long v)    { SubVal r = {VAL_INT, .iv = v};   return r; }
static SubVal make_float(double v)    { SubVal r = {VAL_FLOAT, .fv = v}; return r; }
static SubVal make_bool(int v)        { SubVal r = {VAL_BOOL, .bv = v ? 1 : 0}; return r; }

static SubVal make_str(const char *s) {
    SubVal r = {VAL_STRING, {.sv = NULL}, NULL};
    r.sv = strdup(s ? s : "");
    return r;
}

static void raise_state_error(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (g_try_depth > 0) {
        if (!g_exception_thrown) {
            g_exception = make_str(msg);
            g_exception_thrown = 1;
        }
        return;
    }
    runtime_error("%s", msg);
}

void interp_foreign_error(const char *msg) {
    raise_state_error("%s", msg ? msg : "foreign bridge error");
}

/* ================================================================
   Live Reactive Guards & Per-Object Time-Travel Timeline Types
   ================================================================ */

typedef struct SubGuard {
    char            *key;        /* property name, or "*" for all properties */
    char            *type_req;   /* optional expected type ("int", "number", "string", ...) */
    int              has_min;
    double           min_val;
    int              has_max;
    double           max_val;
    int              non_empty;
    int              readonly;
    ASTNode         *predicate;  /* optional user fn(new_val[, old_val]) -> bool */
    struct SubGuard *next;
} SubGuard;

typedef struct SubTimelineEntry {
    int     rev;
    char   *key;
    int     had_before;
    SubVal  before;
    SubVal  after;
} SubTimelineEntry;

typedef struct SubTimeline {
    SubTimelineEntry *entries;
    int               count;
    int               capacity;
    int               cursor;
    int               next_rev;
} SubTimeline;

static void guards_free_list(SubGuard *g) {
    while (g) {
        SubGuard *next = g->next;
        free(g->key);
        free(g->type_req);
        free(g);
        g = next;
    }
}

static inline SubGcHeader *gc_val_header(SubVal v);

static void timeline_free_internal(SubTimeline *tl, int gc_sweep) {
    if (!tl) return;
    for (int i = 0; i < tl->count; i++) {
        free(tl->entries[i].key);
        SubVal b = tl->entries[i].before;
        SubVal a = tl->entries[i].after;
        if (gc_sweep) {
            SubGcHeader *bh = gc_val_header(b);
            if (bh && bh->mark == 2) provenance_release(b.provenance);
            else val_free(b);
            SubGcHeader *ah = gc_val_header(a);
            if (ah && ah->mark == 2) provenance_release(a.provenance);
            else val_free(a);
        } else {
            val_free(b);
            val_free(a);
        }
    }
    free(tl->entries);
    free(tl);
}

/* ================================================================
   Cycle-Collecting Garbage Collector (Trial-Deletion on RC Heap)
   ----------------------------------------------------------------
   Non-cyclic SubArray / SubObject containers are freed immediately
   when refcount drops to 0. Cyclic graphs (e.g. a.next = b; b.next = a
   or push(a, a)) are tracked in an intrusive doubly-linked list and
   reclaimed via CPython-style trial deletion:
     1. Copy refcount -> gc_refs for every tracked container.
     2. Subtract all internal container-to-container edges.
     3. Any container with gc_refs > 0 has an external root (local/global
        Env, VM operand stack, or C temporary). BFS-mark all reachable
        containers from those roots.
     4. Unlink and safely free all unmarked (provably unreachable) cyclic
        containers, releasing non-cycle children normally.
   ================================================================ */

static SubGcHeader *g_gc_head = NULL;
static SubGcHeader *g_gc_tail = NULL;
static long long    g_gc_tracked = 0;
static long long    g_gc_allocs_since_collect = 0;
static long long    g_gc_threshold = 4096;
static long long    g_gc_collections = 0;
static long long    g_gc_total_freed = 0;
static int          g_gc_in_progress = 0;

static long long gc_collect_internal(void);

static void gc_track(SubGcHeader *h, SubGcKind kind) {
    h->kind     = (unsigned char)kind;
    h->gc_refs  = 0;
    h->mark     = 0;
    h->visiting = 0;
    h->prev     = NULL;
    h->next     = g_gc_head;
    if (g_gc_head) g_gc_head->prev = h;
    else           g_gc_tail = h;
    g_gc_head = h;
    g_gc_tracked++;
    g_gc_allocs_since_collect++;
}

static void gc_untrack(SubGcHeader *h) {
    if (h->prev) h->prev->next = h->next;
    else if (g_gc_head == h) g_gc_head = h->next;
    if (h->next) h->next->prev = h->prev;
    else if (g_gc_tail == h) g_gc_tail = h->prev;
    h->prev = NULL;
    h->next = NULL;
    if (g_gc_tracked > 0) g_gc_tracked--;
}

static void gc_maybe_collect(void) {
    if (g_gc_in_progress || g_gc_threshold <= 0) return;
    long long eff = g_gc_threshold;
    long long half_live = g_gc_tracked / 2;
    if (half_live > eff) eff = half_live;
    if (g_gc_allocs_since_collect >= eff) {
        gc_collect_internal();
    }
}

static inline SubGcHeader *gc_val_header(SubVal v) {
    if (v.type == VAL_ARRAY && v.arr)   return &v.arr->gc;
    if (v.type == VAL_OBJECT && v.obj)  return &v.obj->gc;
    return NULL;
}

static long long gc_collect_internal(void) {
    if (g_gc_in_progress) return 0;
    g_gc_in_progress = 1;
    g_gc_allocs_since_collect = 0;
    g_gc_collections++;

    if (g_gc_tracked <= 0 || !g_gc_head) {
        g_gc_in_progress = 0;
        return 0;
    }

    /* Pass 1: snapshot refcounts and clear marks */
    for (SubGcHeader *h = g_gc_head; h; h = h->next) {
        h->mark = 0;
        h->gc_refs = (h->kind == GC_KIND_ARRAY)
                         ? ((SubArray *)h)->refcount
                         : ((SubObject *)h)->refcount;
    }

    /* Pass 2: subtract internal container-to-container references */
    for (SubGcHeader *h = g_gc_head; h; h = h->next) {
        if (h->kind == GC_KIND_ARRAY) {
            SubArray *a = (SubArray *)h;
            for (int i = 0; i < a->count; i++) {
                SubGcHeader *ch = gc_val_header(a->items[i]);
                if (ch) ch->gc_refs--;
            }
        } else {
            SubObject *o = (SubObject *)h;
            for (int i = 0; i < o->count; i++) {
                SubGcHeader *ch = gc_val_header(o->values[i]);
                if (ch) ch->gc_refs--;
            }
            if (o->timeline) {
                for (int i = 0; i < o->timeline->count; i++) {
                    SubGcHeader *bh = gc_val_header(o->timeline->entries[i].before);
                    if (bh) bh->gc_refs--;
                    SubGcHeader *ah = gc_val_header(o->timeline->entries[i].after);
                    if (ah) ah->gc_refs--;
                }
            }
        }
    }

    /* Pass 3: BFS from external roots (gc_refs > 0) */
    SubGcHeader **queue = malloc((size_t)g_gc_tracked * sizeof(SubGcHeader *));
    if (!queue) {
        g_gc_in_progress = 0;
        return 0;
    }
    size_t qh = 0, qt = 0;
    for (SubGcHeader *h = g_gc_head; h; h = h->next) {
        if (h->gc_refs > 0) {
            h->mark = 1;
            queue[qt++] = h;
        }
    }
    while (qh < qt) {
        SubGcHeader *cur = queue[qh++];
        if (cur->kind == GC_KIND_ARRAY) {
            SubArray *a = (SubArray *)cur;
            for (int i = 0; i < a->count; i++) {
                SubGcHeader *ch = gc_val_header(a->items[i]);
                if (ch && ch->mark == 0) {
                    ch->mark = 1;
                    queue[qt++] = ch;
                }
            }
        } else {
            SubObject *o = (SubObject *)cur;
            for (int i = 0; i < o->count; i++) {
                SubGcHeader *ch = gc_val_header(o->values[i]);
                if (ch && ch->mark == 0) {
                    ch->mark = 1;
                    queue[qt++] = ch;
                }
            }
            if (o->timeline) {
                for (int i = 0; i < o->timeline->count; i++) {
                    SubGcHeader *bh = gc_val_header(o->timeline->entries[i].before);
                    if (bh && bh->mark == 0) {
                        bh->mark = 1;
                        queue[qt++] = bh;
                    }
                    SubGcHeader *ah = gc_val_header(o->timeline->entries[i].after);
                    if (ah && ah->mark == 0) {
                        ah->mark = 1;
                        queue[qt++] = ah;
                    }
                }
            }
        }
    }
    free(queue);

    /* Pass 4: unlink unreachable cyclic containers into garbage list */
    SubGcHeader *garbage = NULL;
    long long freed = 0;
    for (SubGcHeader *h = g_gc_head; h; ) {
        SubGcHeader *next = h->next;
        if (h->mark == 0) {
            gc_untrack(h);
            h->mark = 2; /* dying */
            h->next = garbage;
            garbage = h;
            freed++;
        }
        h = next;
    }

    /* Pass 5a: break cycles & release non-garbage children safely */
    for (SubGcHeader *h = garbage; h; h = h->next) {
        if (h->kind == GC_KIND_ARRAY) {
            SubArray *a = (SubArray *)h;
            for (int i = 0; i < a->count; i++) {
                SubVal child = a->items[i];
                SubGcHeader *ch = gc_val_header(child);
                if (ch && ch->mark == 2) {
                    provenance_release(child.provenance);
                } else {
                    val_free(child);
                }
            }
            free(a->items);
            a->items = NULL;
            a->count = 0;
            a->capacity = 0;
        } else {
            SubObject *o = (SubObject *)h;
            for (int i = 0; i < o->count; i++) {
                free(o->keys[i]);
                SubVal child = o->values[i];
                SubGcHeader *ch = gc_val_header(child);
                if (ch && ch->mark == 2) {
                    provenance_release(child.provenance);
                } else {
                    val_free(child);
                }
            }
            free(o->keys);
            free(o->values);
            sub_fast_map_free(o->index);
            guards_free_list(o->guards);
            timeline_free_internal(o->timeline, 1);
            o->keys = NULL;
            o->values = NULL;
            o->index = NULL;
            o->guards = NULL;
            o->timeline = NULL;
            o->count = 0;
            o->capacity = 0;
        }
    }

    /* Pass 5b: free the container structs themselves */
    for (SubGcHeader *h = garbage; h; ) {
        SubGcHeader *next = h->next;
        free(h);
        h = next;
    }

    g_gc_total_freed += freed;
    g_gc_in_progress = 0;
    return freed;
}

static SubVal make_array_val(void) {
    gc_maybe_collect();
    SubVal r = {VAL_ARRAY, {.arr = NULL}, NULL};
    r.arr = calloc(1, sizeof(SubArray));
    if (r.arr) {
        r.arr->refcount = 1;
        gc_track(&r.arr->gc, GC_KIND_ARRAY);
    }
    return r;
}

static SubVal make_object_val(void) {
    gc_maybe_collect();
    SubVal r = {VAL_OBJECT, {.obj = NULL}, NULL};
    r.obj = calloc(1, sizeof(SubObject));
    if (r.obj) {
        r.obj->refcount = 1;
        gc_track(&r.obj->gc, GC_KIND_OBJECT);
    }
    return r;
}

/* ================================================================
   Value Lifecycle
   ================================================================ */

static void val_free(SubVal v) {
    provenance_release(v.provenance);
    switch (v.type) {
    case VAL_STRING:
        free(v.sv);
        break;
    case VAL_ARRAY:
        if (v.arr) {
            if (v.arr->gc.mark == 2) break;
            if (--v.arr->refcount > 0) break;
            gc_untrack(&v.arr->gc);
            for (int i = 0; i < v.arr->count; i++)
                val_free(v.arr->items[i]);
            free(v.arr->items);
            free(v.arr);
        }
        break;
    case VAL_OBJECT:
        if (v.obj) {
            if (v.obj->gc.mark == 2) break;
            if (--v.obj->refcount > 0) break;
            gc_untrack(&v.obj->gc);
            for (int i = 0; i < v.obj->count; i++) {
                free(v.obj->keys[i]);
                val_free(v.obj->values[i]);
            }
            free(v.obj->keys);
            free(v.obj->values);
            sub_fast_map_free(v.obj->index);
            guards_free_list(v.obj->guards);
            timeline_free_internal(v.obj->timeline, 0);
            free(v.obj);
        }
        break;
    case VAL_FOREIGN:
        foreign_release(v.foreign);
        break;
    default:
        break;
    }
}

/* Copy/retain a SubVal.
   Strings are immutable values and are duplicated.
   Arrays and objects use REFERENCE semantics (shared mutable nodes) so
   compiler work can build and mutate shared AST structures. val_copy retains
   the reference; val_free releases it and frees when the refcount reaches 0. */
static SubVal val_copy(SubVal v) {
    SubVal r = v;
    provenance_retain(r.provenance);
    if (v.type == VAL_STRING && v.sv) {
        r.sv = strdup(v.sv);
        return r;
    }
    if (v.type == VAL_ARRAY && v.arr) {
        v.arr->refcount++;
        r.arr = v.arr;
        return r;
    }
    if (v.type == VAL_OBJECT && v.obj) {
        v.obj->refcount++;
        r.obj = v.obj;
        return r;
    }
    if (v.type == VAL_FOREIGN && v.foreign) {
        foreign_retain(v.foreign);
        r.foreign = v.foreign;
        return r;
    }
    return r;
}

/* ================================================================
   Array Helpers
   ================================================================ */

static void array_push(SubArray *arr, SubVal item) {
    if (!arr) { val_free(item); return; }
    if (!g_suppress_guards && arr->frozen) {
        val_free(item);
        raise_state_error("cannot push to frozen array");
        return;
    }
    if (arr->count >= arr->capacity) {
        int new_cap = arr->capacity ? arr->capacity * 2 : 8;
        arr->items = realloc(arr->items, (size_t)new_cap * sizeof(SubVal));
        arr->capacity = new_cap;
    }
    arr->items[arr->count++] = item;
}

static SubVal array_pop(SubArray *arr) {
    if (!arr || arr->count <= 0) {
        runtime_error("pop from empty array");
        return NULL_VAL;
    }
    if (!g_suppress_guards && arr->frozen) {
        raise_state_error("cannot pop from frozen array");
        return NULL_VAL;
    }
    return arr->items[--arr->count];
}

/* ================================================================
   Object Helpers
   ================================================================ */

#define SUB_OBJECT_INDEX_THRESHOLD 12

static int object_find_index(const SubObject *obj, const char *key) {
    if (!obj || !key) return -1;
    if (obj->index) {
        size_t klen = strlen(key);
        uint64_t h = sub_fast_hash64((const uint8_t *)key, klen);
        return sub_fast_map_get(obj->index, (const uint8_t *)key, klen, h);
    }
    for (int i = 0; i < obj->count; i++) {
        if (strcmp(obj->keys[i], key) == 0) return i;
    }
    return -1;
}

static void object_ensure_index(SubObject *obj) {
    if (!obj || obj->index || obj->count < SUB_OBJECT_INDEX_THRESHOLD) return;
    obj->index = sub_fast_map_new((uint32_t)(obj->count * 2));
    if (!obj->index) return;
    for (int i = 0; i < obj->count; i++) {
        size_t klen = strlen(obj->keys[i]);
        uint64_t h = sub_fast_hash64((const uint8_t *)obj->keys[i], klen);
        sub_fast_map_insert(obj->index, (const uint8_t *)obj->keys[i], klen, h, i);
    }
}

static void object_rebuild_index(SubObject *obj) {
    if (!obj) return;
    sub_fast_map_free(obj->index);
    obj->index = NULL;
    if (obj->count >= SUB_OBJECT_INDEX_THRESHOLD) {
        object_ensure_index(obj);
    }
}

static void object_delete_key(SubObject *obj, const char *key) {
    if (!obj || !key) return;
    int idx = object_find_index(obj, key);
    if (idx < 0) return;
    free(obj->keys[idx]);
    val_free(obj->values[idx]);
    for (int i = idx; i < obj->count - 1; i++) {
        obj->keys[i]   = obj->keys[i + 1];
        obj->values[i] = obj->values[i + 1];
    }
    obj->count--;
    if (obj->index) {
        object_rebuild_index(obj);
    }
}

static void object_set(SubObject *obj, const char *key, SubVal val) {
    if (!obj || !key) { val_free(val); return; }
    if (!g_suppress_guards && obj->frozen) {
        val_free(val);
        raise_state_error("cannot modify frozen object property '%s'", key);
        return;
    }
    int existing = object_find_index(obj, key);
    if (!g_suppress_guards && obj->guards) {
        SubVal old_v = (existing >= 0) ? obj->values[existing] : NULL_VAL;
        if (!object_check_guards(obj, key, val, existing >= 0, old_v)) {
            val_free(val);
            return;
        }
    }
    if (obj->timeline && !g_suppress_timeline) {
        SubVal old_v = (existing >= 0) ? obj->values[existing] : NULL_VAL;
        timeline_record(obj, key, existing >= 0, old_v, val);
    }
    if (existing >= 0) {
        val_free(obj->values[existing]);
        obj->values[existing] = val;
        return;
    }
    if (obj->count >= obj->capacity) {
        int new_cap = obj->capacity ? obj->capacity * 2 : 8;
        obj->keys   = realloc(obj->keys,   (size_t)new_cap * sizeof(char *));
        obj->values = realloc(obj->values,  (size_t)new_cap * sizeof(SubVal));
        obj->capacity = new_cap;
    }
    int idx = obj->count;
    obj->keys[idx]   = strdup(key);
    obj->values[idx] = val;
    obj->count++;
    if (obj->index) {
        size_t klen = strlen(key);
        uint64_t h = sub_fast_hash64((const uint8_t *)key, klen);
        sub_fast_map_insert(obj->index, (const uint8_t *)key, klen, h, idx);
    } else if (obj->count >= SUB_OBJECT_INDEX_THRESHOLD) {
        object_ensure_index(obj);
    }
}

static int object_has_key(SubObject *obj, const char *key) {
    return object_find_index(obj, key) >= 0;
}

static SubVal object_get(SubObject *obj, const char *key) {
    if (!obj) {
        runtime_error("cannot access property '%s' of null", key);
        return NULL_VAL;
    }
    int idx = object_find_index(obj, key);
    if (idx >= 0) return obj->values[idx];
    runtime_error("undefined object property '%s'", key);
    return NULL_VAL;
}

static char *read_file_bytes(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        runtime_error("read_file: cannot seek '%s'", path);
        return NULL;
    }
    long end = ftell(f);
    if (end < 0 || (unsigned long long)end > (unsigned long long)SIZE_MAX - 1) {
        fclose(f);
        runtime_error("read_file: size overflow for '%s'", path);
        return NULL;
    }
    rewind(f);
    size_t len = (size_t)end;
    char *data = malloc(len + 1);
    if (!data) {
        fclose(f);
        runtime_error("read_file: out of memory for '%s'", path);
        return NULL;
    }
    if (len && fread(data, 1, len, f) != len) {
        free(data);
        fclose(f);
        runtime_error("read_file: cannot read '%s'", path);
        return NULL;
    }
    fclose(f);
    data[len] = '\0';
    if (out_len) *out_len = len;
    return data;
}

static char *sha256_string(const char *input) {
    const char *s = input ? input : "";
    size_t len = strlen(s);
    char *out = malloc(65);
    if (!out) {
        runtime_error("sha256: out of memory");
        return NULL;
    }
    if (sub_fast_sha256_hex((const uint8_t *)s, len, out) != 0) {
        free(out);
        runtime_error("sha256: hashing failed");
        return NULL;
    }
    return out;
}

static int mkdir_parents(const char *path) {
    char *tmp = strdup(path ? path : "");
    if (!tmp) return -1;
    size_t n = strlen(tmp);
    while (n > 1 && (tmp[n - 1] == '/' || tmp[n - 1] == '\\')) tmp[--n] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/' && *p != '\\') continue;
        char save = *p;
        *p = '\0';
        if (tmp[0] && mkdir(tmp, 0777) != 0 && errno != EEXIST) {
            *p = save; free(tmp); return -1;
        }
        *p = save;
    }
    int rc = mkdir(tmp, 0777);
    if (rc != 0 && errno != EEXIST) { free(tmp); return -1; }
    free(tmp);
    return 0;
}

static SubVal builtin_args(void) {
    SubVal result = make_array_val();
    int start = g_argc > 1 ? 1 : g_argc;
    for (int i = start; i < g_argc; i++)
        array_push(result.arr, make_str(g_argv[i]));
    return result;
}

/* ================================================================
   Type Utilities
   ================================================================ */

static const char *type_name(ValType t) {
    switch (t) {
    case VAL_INT:    return "int";
    case VAL_FLOAT:  return "float";
    case VAL_STRING: return "string";
    case VAL_BOOL:   return "bool";
    case VAL_NULL:   return "null";
    case VAL_FUNC:   return "function";
    case VAL_ARRAY:  return "array";
    case VAL_OBJECT: return "object";
    case VAL_FOREIGN: return "foreign";
    default:         return "unknown";
    }
}

static int values_equal(SubVal a, SubVal b) {
    if (a.type != b.type) {
        /* Allow int/float comparison */
        if ((a.type == VAL_INT && b.type == VAL_FLOAT) ||
            (a.type == VAL_FLOAT && b.type == VAL_INT))
            return (a.type == VAL_INT ? (double)a.iv : a.fv) ==
                   (b.type == VAL_INT ? (double)b.iv : b.fv);
        return 0;
    }
    switch (a.type) {
    case VAL_INT:    return a.iv == b.iv;
    case VAL_FLOAT:  return a.fv == b.fv;
    case VAL_BOOL:   return a.bv == b.bv;
    case VAL_STRING: return a.sv && b.sv && strcmp(a.sv, b.sv) == 0;
    case VAL_NULL:   return 1;
    case VAL_FOREIGN: return a.foreign == b.foreign;
    default:         return 0;
    }
}

static int is_truthy(SubVal v) {
    switch (v.type) {
    case VAL_BOOL:   return v.bv;
    case VAL_INT:    return v.iv != 0;
    case VAL_FLOAT:  return v.fv != 0.0;
    case VAL_STRING: return v.sv && v.sv[0];
    case VAL_ARRAY:  return v.arr != NULL && v.arr->count > 0;
    case VAL_OBJECT: return v.obj != NULL && v.obj->count > 0;
    case VAL_FOREIGN: return v.foreign != NULL;
    default:         return 0;
    }
}

static SubVal to_number(SubVal v) {
    switch (v.type) {
    case VAL_INT:   return v;
    case VAL_FLOAT: return v;
    case VAL_BOOL:  return make_int((long long)v.bv);
    case VAL_STRING: {
        if (!v.sv || !v.sv[0]) return make_int(0);
        bool is_f = false;
        long long iv = 0;
        if (sub_classify_number_literal(v.sv, &is_f, &iv) && !is_f)
            return make_int(iv);
        char *end;
        long long i = strtoll(v.sv, &end, 10);
        if (*end == '\0') return make_int(i);
        double f = strtod(v.sv, &end);
        if (*end == '\0') return make_float(f);
        return make_int(0);
    }
    default: return make_int(0);
    }
}

/* ================================================================
   Value to String Conversion
   ================================================================ */

static SubVal val_to_str(SubVal v) {
    char buf[512];
    switch (v.type) {
    case VAL_INT:
        snprintf(buf, sizeof(buf), "%lld", v.iv);
        return make_str(buf);
    case VAL_FLOAT:
        snprintf(buf, sizeof(buf), "%g", v.fv);
        return make_str(buf);
    case VAL_BOOL:
        return make_str(v.bv ? "true" : "false");
    case VAL_STRING:
        return make_str(v.sv ? v.sv : "");
    case VAL_NULL:
        return make_str("null");
    case VAL_FUNC:
        return make_str("<function>");
    case VAL_ARRAY: {
        if (v.arr && v.arr->gc.visiting) return make_str("[...]");
        if (v.arr) v.arr->gc.visiting = 1;
        size_t cap = 256;
        char  *str = malloc(cap);
        size_t len = 0;
        str[len++] = '[';
        for (int i = 0; i < (v.arr ? v.arr->count : 0); i++) {
            SubVal s = val_to_str(v.arr->items[i]);
            const char *item = s.sv ? s.sv : "null";
            size_t ilen = strlen(item);
            while (len + ilen + 4 > cap) { cap *= 2; str = realloc(str, cap); }
            if (i > 0) { str[len++] = ','; str[len++] = ' '; }
            memcpy(str + len, item, ilen);
            len += ilen;
            val_free(s);
        }
        str[len++] = ']';
        str[len]   = '\0';
        if (v.arr) v.arr->gc.visiting = 0;
        SubVal r = {VAL_STRING, .sv = str};
        return r;
    }
    case VAL_OBJECT: {
        if (v.obj && v.obj->gc.visiting) return make_str("{...}");
        if (v.obj) v.obj->gc.visiting = 1;
        size_t cap = 256;
        char  *str = malloc(cap);
        size_t len = 0;
        str[len++] = '{';
        for (int i = 0; i < (v.obj ? v.obj->count : 0); i++) {
            const char *key = v.obj->keys[i];
            SubVal s = val_to_str(v.obj->values[i]);
            const char *vs = s.sv ? s.sv : "null";
            size_t needed = strlen(key) + strlen(vs) + 16;
            while (len + needed > cap) { cap *= 2; str = realloc(str, cap); }
            if (i > 0) { str[len++] = ','; str[len++] = ' '; }
            len += (size_t)snprintf(str + len, cap - len, "%s: %s", key, vs);
            val_free(s);
        }
        str[len++] = '}';
        str[len]   = '\0';
        if (v.obj) v.obj->gc.visiting = 0;
        SubVal r = {VAL_STRING, .sv = str};
        return r;
    }
    case VAL_FOREIGN:
        return make_str((v.foreign && v.foreign->repr_str) ? v.foreign->repr_str : "<foreign>");
    default:
        return make_str("null");
    }
}

/* ================================================================
   Reversible, Self-Explaining State Engine
   ----------------------------------------------------------------
   First-class primitives built into the SUB runtime:
     - snapshot(v) / restore(target, snap)  : cycle-safe deep clone & in-place atomic restore
     - diff(before, after)                  : cycle-safe deep structural diff
     - fingerprint(v)                       : canonical key-sorted SHA-256 content hash
     - guard(obj, key, rule_or_fn) / guards : live reactive property invariants
     - freeze(v) / is_frozen(v)             : deep cycle-safe runtime immutability
     - timeline(obj) / undo / redo / history: built-in per-object time-travel log
     - tx target [, ...] { ... }            : atomic transactional mutation blocks
   ================================================================ */

typedef struct {
    const void **src;
    void       **dst;
    int          count;
    int          cap;
} CloneMap;

static void *clone_map_find(const CloneMap *m, const void *src) {
    for (int i = 0; i < m->count; i++) {
        if (m->src[i] == src) return m->dst[i];
    }
    return NULL;
}

static void clone_map_put(CloneMap *m, const void *src, void *dst) {
    if (m->count >= m->cap) {
        int nc = m->cap ? m->cap * 2 : 16;
        m->src = realloc(m->src, (size_t)nc * sizeof(const void *));
        m->dst = realloc(m->dst, (size_t)nc * sizeof(void *));
        m->cap = nc;
    }
    m->src[m->count] = src;
    m->dst[m->count] = dst;
    m->count++;
}

static SubVal snapshot_clone_rec(SubVal v, CloneMap *map) {
    if (v.type == VAL_ARRAY && v.arr) {
        SubArray *existing = (SubArray *)clone_map_find(map, v.arr);
        if (existing) {
            existing->refcount++;
            SubVal r = {VAL_ARRAY, {.arr = existing}, NULL};
            return r;
        }
        SubVal copy = make_array_val();
        if (!copy.arr) return copy;
        clone_map_put(map, v.arr, copy.arr);
        g_suppress_guards++;
        for (int i = 0; i < v.arr->count; i++) {
            array_push(copy.arr, snapshot_clone_rec(v.arr->items[i], map));
        }
        g_suppress_guards--;
        return copy;
    }
    if (v.type == VAL_OBJECT && v.obj) {
        SubObject *existing = (SubObject *)clone_map_find(map, v.obj);
        if (existing) {
            existing->refcount++;
            SubVal r = {VAL_OBJECT, {.obj = existing}, NULL};
            return r;
        }
        SubVal copy = make_object_val();
        if (!copy.obj) return copy;
        clone_map_put(map, v.obj, copy.obj);
        g_suppress_guards++;
        g_suppress_timeline++;
        for (int i = 0; i < v.obj->count; i++) {
            object_set(copy.obj, v.obj->keys[i], snapshot_clone_rec(v.obj->values[i], map));
        }
        g_suppress_timeline--;
        g_suppress_guards--;
        return copy;
    }
    return val_copy(v);
}

static SubVal snapshot_val(SubVal v) {
    CloneMap map = {NULL, NULL, 0, 0};
    SubVal res = snapshot_clone_rec(v, &map);
    free(map.src);
    free(map.dst);
    return res;
}

static int restore_in_place(SubVal target, SubVal snap, int allow_frozen) {
    if (target.type == VAL_OBJECT && target.obj && snap.type == VAL_OBJECT && snap.obj) {
        if (!allow_frozen && target.obj->frozen) {
            raise_state_error("cannot restore into frozen object");
            return 0;
        }
        CloneMap map = {NULL, NULL, 0, 0};
        clone_map_put(&map, snap.obj, target.obj);

        /* Hold old entries temporarily while cloning in case snap aliases target */
        char   **old_keys   = target.obj->keys;
        SubVal  *old_values = target.obj->values;
        int      old_count  = target.obj->count;
        sub_fast_map_free(target.obj->index);
        target.obj->keys     = NULL;
        target.obj->values   = NULL;
        target.obj->index    = NULL;
        target.obj->count    = 0;
        target.obj->capacity = 0;

        g_suppress_guards++;
        g_suppress_timeline++;
        for (int i = 0; i < snap.obj->count; i++) {
            object_set(target.obj, snap.obj->keys[i], snapshot_clone_rec(snap.obj->values[i], &map));
        }
        g_suppress_timeline--;
        g_suppress_guards--;

        for (int i = 0; i < old_count; i++) {
            free(old_keys[i]);
            val_free(old_values[i]);
        }
        free(old_keys);
        free(old_values);
        free(map.src);
        free(map.dst);
        return 1;
    }
    if (target.type == VAL_ARRAY && target.arr && snap.type == VAL_ARRAY && snap.arr) {
        if (!allow_frozen && target.arr->frozen) {
            raise_state_error("cannot restore into frozen array");
            return 0;
        }
        CloneMap map = {NULL, NULL, 0, 0};
        clone_map_put(&map, snap.arr, target.arr);

        SubVal *old_items = target.arr->items;
        int     old_count = target.arr->count;
        target.arr->items    = NULL;
        target.arr->count    = 0;
        target.arr->capacity = 0;

        g_suppress_guards++;
        for (int i = 0; i < snap.arr->count; i++) {
            array_push(target.arr, snapshot_clone_rec(snap.arr->items[i], &map));
        }
        g_suppress_guards--;

        for (int i = 0; i < old_count; i++) {
            val_free(old_items[i]);
        }
        free(old_items);
        free(map.src);
        free(map.dst);
        return 1;
    }
    raise_state_error("restore() requires matching object or array target and snapshot");
    return 0;
}

/* ---- Deep Structural Diff ---- */

typedef struct {
    const void **a;
    const void **b;
    int          count;
    int          cap;
} PairSet;

static int pair_set_has(const PairSet *s, const void *a, const void *b) {
    for (int i = 0; i < s->count; i++) {
        if (s->a[i] == a && s->b[i] == b) return 1;
    }
    return 0;
}

static void pair_set_add(PairSet *s, const void *a, const void *b) {
    if (s->count >= s->cap) {
        int nc = s->cap ? s->cap * 2 : 16;
        s->a = realloc(s->a, (size_t)nc * sizeof(const void *));
        s->b = realloc(s->b, (size_t)nc * sizeof(const void *));
        s->cap = nc;
    }
    s->a[s->count] = a;
    s->b[s->count] = b;
    s->count++;
}

static void diff_emit(SubArray *out, const char *path, const char *kind, SubVal before, SubVal after) {
    SubVal entry = make_object_val();
    object_set(entry.obj, "path", make_str((path && path[0]) ? path : "$"));
    object_set(entry.obj, "kind", make_str(kind));
    object_set(entry.obj, "before", val_copy(before));
    object_set(entry.obj, "after", val_copy(after));
    array_push(out, entry);
}

static void diff_rec(SubVal before, SubVal after, const char *path, SubArray *out, PairSet *seen) {
    if (before.type == VAL_OBJECT && before.obj && after.type == VAL_OBJECT && after.obj) {
        if (before.obj == after.obj) return;
        if (pair_set_has(seen, before.obj, after.obj)) return;
        pair_set_add(seen, before.obj, after.obj);

        for (int i = 0; i < before.obj->count; i++) {
            const char *k = before.obj->keys[i];
            size_t plen = strlen(path);
            size_t klen = strlen(k);
            char *child_path = malloc(plen + klen + 2);
            if (plen > 0) snprintf(child_path, plen + klen + 2, "%s.%s", path, k);
            else          snprintf(child_path, plen + klen + 2, "%s", k);

            int ai = object_find_index(after.obj, k);
            if (ai < 0) {
                diff_emit(out, child_path, "removed", before.obj->values[i], NULL_VAL);
            } else {
                diff_rec(before.obj->values[i], after.obj->values[ai], child_path, out, seen);
            }
            free(child_path);
        }
        for (int i = 0; i < after.obj->count; i++) {
            const char *k = after.obj->keys[i];
            if (object_find_index(before.obj, k) < 0) {
                size_t plen = strlen(path);
                size_t klen = strlen(k);
                char *child_path = malloc(plen + klen + 2);
                if (plen > 0) snprintf(child_path, plen + klen + 2, "%s.%s", path, k);
                else          snprintf(child_path, plen + klen + 2, "%s", k);
                diff_emit(out, child_path, "added", NULL_VAL, after.obj->values[i]);
                free(child_path);
            }
        }
        return;
    }

    if (before.type == VAL_ARRAY && before.arr && after.type == VAL_ARRAY && after.arr) {
        if (before.arr == after.arr) return;
        if (pair_set_has(seen, before.arr, after.arr)) return;
        pair_set_add(seen, before.arr, after.arr);

        int n = before.arr->count > after.arr->count ? before.arr->count : after.arr->count;
        for (int i = 0; i < n; i++) {
            size_t plen = strlen(path);
            char *child_path = malloc(plen + 24);
            snprintf(child_path, plen + 24, "%s[%d]", path, i);
            if (i >= before.arr->count) {
                diff_emit(out, child_path, "added", NULL_VAL, after.arr->items[i]);
            } else if (i >= after.arr->count) {
                diff_emit(out, child_path, "removed", before.arr->items[i], NULL_VAL);
            } else {
                diff_rec(before.arr->items[i], after.arr->items[i], child_path, out, seen);
            }
            free(child_path);
        }
        return;
    }

    if (before.type == VAL_FUNC && after.type == VAL_FUNC) {
        if (before.fn == after.fn) return;
        diff_emit(out, path, "changed", before, after);
        return;
    }

    if (!values_equal(before, after)) {
        diff_emit(out, path, "changed", before, after);
    }
}

static SubVal diff_values(SubVal before, SubVal after) {
    SubVal res = make_array_val();
    PairSet seen = {NULL, NULL, 0, 0};
    diff_rec(before, after, "", res.arr, &seen);
    free(seen.a);
    free(seen.b);
    return res;
}

/* ---- Canonical Structural SHA-256 Fingerprint ---- */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} FpBuf;

static void fp_append(FpBuf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 256;
        while (nc < b->len + n + 1) nc *= 2;
        b->data = realloc(b->data, nc);
        b->cap = nc;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void fp_append_str(FpBuf *b, const char *s) {
    fp_append(b, s, strlen(s));
}

typedef struct {
    const void **ptrs;
    int          count;
    int          cap;
} PtrList;

static int ptr_list_find(const PtrList *pl, const void *p) {
    for (int i = 0; i < pl->count; i++) {
        if (pl->ptrs[i] == p) return i;
    }
    return -1;
}

static int ptr_list_add(PtrList *pl, const void *p) {
    if (pl->count >= pl->cap) {
        int nc = pl->cap ? pl->cap * 2 : 16;
        pl->ptrs = realloc(pl->ptrs, (size_t)nc * sizeof(const void *));
        pl->cap = nc;
    }
    int id = pl->count;
    pl->ptrs[pl->count++] = p;
    return id;
}

typedef struct {
    const char *key;
    int         idx;
} FpKeyIdx;

static int cmp_fp_key(const void *a, const void *b) {
    const FpKeyIdx *ka = (const FpKeyIdx *)a;
    const FpKeyIdx *kb = (const FpKeyIdx *)b;
    return strcmp(ka->key, kb->key);
}

static void fp_encode_rec(SubVal v, FpBuf *b, PtrList *seen) {
    char tmp[64];
    switch (v.type) {
    case VAL_NULL:
        fp_append_str(b, "N;");
        break;
    case VAL_BOOL:
        fp_append_str(b, v.bv ? "B:1;" : "B:0;");
        break;
    case VAL_INT:
        snprintf(tmp, sizeof(tmp), "I:%lld;", v.iv);
        fp_append_str(b, tmp);
        break;
    case VAL_FLOAT: {
        double fv = (v.fv == 0.0) ? 0.0 : v.fv;
        snprintf(tmp, sizeof(tmp), "F:%.17g;", fv);
        fp_append_str(b, tmp);
        break;
    }
    case VAL_STRING: {
        const char *s = v.sv ? v.sv : "";
        size_t slen = strlen(s);
        snprintf(tmp, sizeof(tmp), "S:%zu:", slen);
        fp_append_str(b, tmp);
        fp_append(b, s, slen);
        fp_append_str(b, ";");
        break;
    }
    case VAL_FUNC: {
        const char *nm = (v.fn && v.fn->value) ? v.fn->value : "<anon>";
        snprintf(tmp, sizeof(tmp), "Fn:%zu:", strlen(nm));
        fp_append_str(b, tmp);
        fp_append_str(b, nm);
        fp_append_str(b, ";");
        break;
    }
    case VAL_FOREIGN: {
        const char *td = (v.foreign && v.foreign->type_desc) ? v.foreign->type_desc : "foreign";
        const char *rp = (v.foreign && v.foreign->repr_str) ? v.foreign->repr_str : "";
        snprintf(tmp, sizeof(tmp), "Fg:%zu:", strlen(td));
        fp_append_str(b, tmp);
        fp_append_str(b, td);
        snprintf(tmp, sizeof(tmp), ":%lld:%zu:", v.foreign ? v.foreign->handle_id : 0LL, strlen(rp));
        fp_append_str(b, tmp);
        fp_append_str(b, rp);
        fp_append_str(b, ";");
        break;
    }
    case VAL_ARRAY: {
        if (!v.arr) { fp_append_str(b, "A:0[];"); break; }
        int id = ptr_list_find(seen, v.arr);
        if (id >= 0) {
            snprintf(tmp, sizeof(tmp), "@A%d;", id);
            fp_append_str(b, tmp);
            break;
        }
        ptr_list_add(seen, v.arr);
        snprintf(tmp, sizeof(tmp), "A:%d[", v.arr->count);
        fp_append_str(b, tmp);
        for (int i = 0; i < v.arr->count; i++) {
            fp_encode_rec(v.arr->items[i], b, seen);
        }
        fp_append_str(b, "];");
        break;
    }
    case VAL_OBJECT: {
        if (!v.obj) { fp_append_str(b, "O:0{};"); break; }
        int id = ptr_list_find(seen, v.obj);
        if (id >= 0) {
            snprintf(tmp, sizeof(tmp), "@O%d;", id);
            fp_append_str(b, tmp);
            break;
        }
        ptr_list_add(seen, v.obj);
        int n = v.obj->count;
        FpKeyIdx *sorted = n > 0 ? malloc((size_t)n * sizeof(FpKeyIdx)) : NULL;
        for (int i = 0; i < n; i++) {
            sorted[i].key = v.obj->keys[i];
            sorted[i].idx = i;
        }
        if (n > 1) qsort(sorted, (size_t)n, sizeof(FpKeyIdx), cmp_fp_key);
        snprintf(tmp, sizeof(tmp), "O:%d{", n);
        fp_append_str(b, tmp);
        for (int i = 0; i < n; i++) {
            const char *k = sorted[i].key;
            size_t klen = strlen(k);
            snprintf(tmp, sizeof(tmp), "K:%zu:", klen);
            fp_append_str(b, tmp);
            fp_append(b, k, klen);
            fp_append_str(b, "=");
            fp_encode_rec(v.obj->values[sorted[i].idx], b, seen);
        }
        free(sorted);
        fp_append_str(b, "};");
        break;
    }
    }
}

static SubVal fingerprint_val(SubVal v) {
    FpBuf b = {NULL, 0, 0};
    PtrList seen = {NULL, 0, 0};
    fp_encode_rec(v, &b, &seen);
    char hex[65];
    sub_fast_sha256_hex((const uint8_t *)(b.data ? b.data : ""), b.len, hex);
    free(b.data);
    free(seen.ptrs);
    return make_str(hex);
}

/* ---- Deep Cycle-Safe Freeze ---- */

static void freeze_rec(SubVal v, PtrList *seen) {
    if (v.type == VAL_ARRAY && v.arr) {
        if (ptr_list_find(seen, v.arr) >= 0) return;
        ptr_list_add(seen, v.arr);
        v.arr->frozen = 1;
        for (int i = 0; i < v.arr->count; i++) {
            freeze_rec(v.arr->items[i], seen);
        }
    } else if (v.type == VAL_OBJECT && v.obj) {
        if (ptr_list_find(seen, v.obj) >= 0) return;
        ptr_list_add(seen, v.obj);
        v.obj->frozen = 1;
        for (int i = 0; i < v.obj->count; i++) {
            freeze_rec(v.obj->values[i], seen);
        }
    }
}

static SubVal freeze_val(SubVal v) {
    PtrList seen = {NULL, 0, 0};
    freeze_rec(v, &seen);
    free(seen.ptrs);
    return val_copy(v);
}

static int is_frozen_val(SubVal v) {
    if (v.type == VAL_ARRAY && v.arr)  return v.arr->frozen != 0;
    if (v.type == VAL_OBJECT && v.obj) return v.obj->frozen != 0;
    return 0;
}

/* ---- Live Reactive Property Guards ---- */

static int guard_matches_type(SubVal v, const char *req) {
    if (!req) return 1;
    if (strcmp(req, "number") == 0) {
        return v.type == VAL_INT || v.type == VAL_FLOAT;
    }
    return strcmp(type_name(v.type), req) == 0;
}

static int guard_check_one(SubGuard *g, const char *key, SubVal new_val, int existed, SubVal old_val) {
    if (g->readonly && existed) {
        raise_state_error("guard violation on '%s': property is readonly", key);
        return 0;
    }
    if (g->type_req && !guard_matches_type(new_val, g->type_req)) {
        raise_state_error("guard violation on '%s': expected type '%s', got '%s'",
                          key, g->type_req, type_name(new_val.type));
        return 0;
    }
    if (g->non_empty) {
        int empty = 0;
        if (new_val.type == VAL_NULL) empty = 1;
        else if (new_val.type == VAL_STRING) empty = (!new_val.sv || new_val.sv[0] == '\0');
        else if (new_val.type == VAL_ARRAY)  empty = (!new_val.arr || new_val.arr->count == 0);
        else if (new_val.type == VAL_OBJECT) empty = (!new_val.obj || new_val.obj->count == 0);
        if (empty) {
            raise_state_error("guard violation on '%s': value must not be empty", key);
            return 0;
        }
    }
    if (g->has_min || g->has_max) {
        int has_measure = 0;
        double m = 0.0;
        if (new_val.type == VAL_INT) { has_measure = 1; m = (double)new_val.iv; }
        else if (new_val.type == VAL_FLOAT) { has_measure = 1; m = new_val.fv; }
        else if (new_val.type == VAL_STRING && new_val.sv) { has_measure = 1; m = (double)strlen(new_val.sv); }
        else if (new_val.type == VAL_ARRAY && new_val.arr) { has_measure = 1; m = (double)new_val.arr->count; }
        if (has_measure) {
            if (g->has_min && m < g->min_val) {
                raise_state_error("guard violation on '%s': value %g is below min %g", key, m, g->min_val);
                return 0;
            }
            if (g->has_max && m > g->max_val) {
                raise_state_error("guard violation on '%s': value %g exceeds max %g", key, m, g->max_val);
                return 0;
            }
        }
    }
    if (g->predicate) {
        ASTNode *fn_decl = g->predicate;
        interp_check_stack();
        Env *fn_env = env_new(g_active_env);
        if (fn_decl->children) {
            if (fn_decl->child_count >= 1)
                env_define(fn_env, fn_decl->children[0]->value, new_val);
            if (fn_decl->child_count >= 2)
                env_define(fn_env, fn_decl->children[1]->value, existed ? old_val : NULL_VAL);
        }
        Env *prev_env = g_active_env;
        g_active_env = fn_env;
        SubVal body_res = eval(fn_decl->body, fn_env);
        g_active_env = prev_env;
        val_free(body_res);
        SubVal ret = fn_env->returning ? fn_env->ret_val : NULL_VAL;
        env_free(fn_env);
        if (g_exception_thrown || g_runtime_aborted) {
            val_free(ret);
            return 0;
        }
        int ok = is_truthy(ret);
        val_free(ret);
        if (!ok) {
            raise_state_error("guard violation on '%s': predicate rejected value", key);
            return 0;
        }
    }
    return 1;
}

static int object_check_guards(SubObject *obj, const char *key, SubVal new_val, int existed, SubVal old_val) {
    for (SubGuard *g = obj->guards; g; g = g->next) {
        if (strcmp(g->key, "*") == 0 || strcmp(g->key, key) == 0) {
            if (!guard_check_one(g, key, new_val, existed, old_val)) {
                return 0;
            }
        }
    }
    return 1;
}

static void guard_remove_key(SubObject *obj, const char *key) {
    SubGuard **pp = &obj->guards;
    while (*pp) {
        SubGuard *g = *pp;
        if (strcmp(g->key, key) == 0) {
            *pp = g->next;
            free(g->key);
            free(g->type_req);
            free(g);
        } else {
            pp = &g->next;
        }
    }
}

static int guard_attach(SubObject *obj, const char *key, SubVal rule) {
    if (!obj || !key) return 0;
    if (obj->frozen) {
        raise_state_error("cannot attach guard to frozen object");
        return 0;
    }
    if (rule.type == VAL_NULL) {
        guard_remove_key(obj, key);
        return 1;
    }

    SubGuard *g = calloc(1, sizeof(SubGuard));
    if (!g) return 0;
    g->key = strdup(key);

    if (rule.type == VAL_FUNC && rule.fn) {
        g->predicate = rule.fn;
    } else if (rule.type == VAL_OBJECT && rule.obj) {
        for (int i = 0; i < rule.obj->count; i++) {
            const char *rk = rule.obj->keys[i];
            SubVal rv = rule.obj->values[i];
            if (strcmp(rk, "type") == 0 && rv.type == VAL_STRING && rv.sv) {
                free(g->type_req);
                g->type_req = strdup(rv.sv);
            } else if (strcmp(rk, "min") == 0 && (rv.type == VAL_INT || rv.type == VAL_FLOAT)) {
                g->has_min = 1;
                g->min_val = (rv.type == VAL_FLOAT) ? rv.fv : (double)rv.iv;
            } else if (strcmp(rk, "max") == 0 && (rv.type == VAL_INT || rv.type == VAL_FLOAT)) {
                g->has_max = 1;
                g->max_val = (rv.type == VAL_FLOAT) ? rv.fv : (double)rv.iv;
            } else if (strcmp(rk, "non_empty") == 0) {
                g->non_empty = is_truthy(rv);
            } else if (strcmp(rk, "readonly") == 0) {
                g->readonly = is_truthy(rv);
            } else if (strcmp(rk, "check") == 0 && rv.type == VAL_FUNC && rv.fn) {
                g->predicate = rv.fn;
            }
        }
    } else {
        free(g->key);
        free(g);
        raise_state_error("guard() rule must be a rule object, predicate function, or null");
        return 0;
    }

    /* Validate existing property values immediately (skip readonly on already-present value) */
    int saved_ro = g->readonly;
    g->readonly = 0;
    if (strcmp(key, "*") == 0) {
        for (int i = 0; i < obj->count; i++) {
            if (!guard_check_one(g, obj->keys[i], obj->values[i], 1, obj->values[i])) {
                free(g->key); free(g->type_req); free(g);
                return 0;
            }
        }
    } else {
        int idx = object_find_index(obj, key);
        if (idx >= 0) {
            if (!guard_check_one(g, key, obj->values[idx], 1, obj->values[idx])) {
                free(g->key); free(g->type_req); free(g);
                return 0;
            }
        }
    }
    g->readonly = saved_ro;

    /* Append to guard list */
    SubGuard **tail = &obj->guards;
    while (*tail) tail = &(*tail)->next;
    *tail = g;
    return 1;
}

/* ---- Per-Object Time-Travel Timeline ---- */

static void timeline_enable(SubObject *obj) {
    if (!obj || obj->timeline) return;
    obj->timeline = calloc(1, sizeof(SubTimeline));
}

static void timeline_record(SubObject *obj, const char *key, int had_before, SubVal old_val, SubVal new_val) {
    SubTimeline *tl = obj->timeline;
    if (!tl) return;
    /* Discard redo branch if writing after undo */
    if (tl->cursor < tl->count) {
        for (int i = tl->cursor; i < tl->count; i++) {
            free(tl->entries[i].key);
            val_free(tl->entries[i].before);
            val_free(tl->entries[i].after);
        }
        tl->count = tl->cursor;
    }
    if (tl->count >= tl->capacity) {
        int nc = tl->capacity ? tl->capacity * 2 : 16;
        tl->entries = realloc(tl->entries, (size_t)nc * sizeof(SubTimelineEntry));
        tl->capacity = nc;
    }
    SubTimelineEntry *e = &tl->entries[tl->count++];
    e->rev        = ++tl->next_rev;
    e->key        = strdup(key);
    e->had_before = had_before;
    e->before     = had_before ? val_copy(old_val) : NULL_VAL;
    e->after      = val_copy(new_val);
    tl->cursor    = tl->count;
}

static SubTimeline *timeline_clone(const SubTimeline *src) {
    if (!src) return NULL;
    SubTimeline *dst = calloc(1, sizeof(SubTimeline));
    if (!dst) return NULL;
    dst->count    = src->count;
    dst->capacity = src->count > 0 ? src->count : 0;
    dst->cursor   = src->cursor;
    dst->next_rev = src->next_rev;
    if (src->count > 0) {
        dst->entries = malloc((size_t)src->count * sizeof(SubTimelineEntry));
        for (int i = 0; i < src->count; i++) {
            dst->entries[i].rev        = src->entries[i].rev;
            dst->entries[i].key        = strdup(src->entries[i].key);
            dst->entries[i].had_before = src->entries[i].had_before;
            dst->entries[i].before     = val_copy(src->entries[i].before);
            dst->entries[i].after      = val_copy(src->entries[i].after);
        }
    }
    return dst;
}

static int timeline_undo(SubObject *obj) {
    if (!obj || !obj->timeline || obj->timeline->cursor <= 0) return 0;
    if (obj->frozen) {
        raise_state_error("cannot undo on frozen object");
        return 0;
    }
    SubTimeline *tl = obj->timeline;
    SubTimelineEntry *e = &tl->entries[tl->cursor - 1];
    g_suppress_guards++;
    g_suppress_timeline++;
    if (e->had_before) {
        object_set(obj, e->key, val_copy(e->before));
    } else {
        object_delete_key(obj, e->key);
    }
    g_suppress_timeline--;
    g_suppress_guards--;
    tl->cursor--;
    return 1;
}

static int timeline_redo(SubObject *obj) {
    if (!obj || !obj->timeline || obj->timeline->cursor >= obj->timeline->count) return 0;
    if (obj->frozen) {
        raise_state_error("cannot redo on frozen object");
        return 0;
    }
    SubTimeline *tl = obj->timeline;
    SubTimelineEntry *e = &tl->entries[tl->cursor];
    g_suppress_guards++;
    g_suppress_timeline++;
    object_set(obj, e->key, val_copy(e->after));
    g_suppress_timeline--;
    g_suppress_guards--;
    tl->cursor++;
    return 1;
}

static SubVal timeline_history_val(SubObject *obj) {
    SubVal arr = make_array_val();
    if (!obj || !obj->timeline) return arr;
    SubTimeline *tl = obj->timeline;
    for (int i = 0; i < tl->count; i++) {
        SubVal item = make_object_val();
        object_set(item.obj, "rev",    make_int(tl->entries[i].rev));
        object_set(item.obj, "key",    make_str(tl->entries[i].key));
        object_set(item.obj, "before", val_copy(tl->entries[i].before));
        object_set(item.obj, "after",  val_copy(tl->entries[i].after));
        object_set(item.obj, "active", make_bool(i < tl->cursor));
        array_push(arr.arr, item);
    }
    return arr;
}

/* ================================================================
   Value Printing
   ================================================================ */

static void print_val(SubVal v) {
    switch (v.type) {
    case VAL_INT:    printf("%lld", v.iv); break;
    case VAL_FLOAT:  printf("%g",   v.fv); break;
    case VAL_BOOL:   printf("%s",   v.bv ? "true" : "false"); break;
    case VAL_STRING: printf("%s",   v.sv ? v.sv : ""); break;
    case VAL_NULL:   printf("null"); break;
    case VAL_FUNC:   printf("<function>"); break;
    case VAL_ARRAY: {
        if (v.arr && v.arr->gc.visiting) { printf("[...]"); break; }
        if (v.arr) v.arr->gc.visiting = 1;
        printf("[");
        for (int i = 0; i < (v.arr ? v.arr->count : 0); i++) {
            if (i > 0) printf(", ");
            print_val(v.arr->items[i]);
        }
        printf("]");
        if (v.arr) v.arr->gc.visiting = 0;
        break;
    }
    case VAL_OBJECT: {
        if (v.obj && v.obj->gc.visiting) { printf("{...}"); break; }
        if (v.obj) v.obj->gc.visiting = 1;
        printf("{");
        for (int i = 0; i < (v.obj ? v.obj->count : 0); i++) {
            if (i > 0) printf(", ");
            printf("%s: ", v.obj->keys[i]);
            print_val(v.obj->values[i]);
        }
        printf("}");
        if (v.obj) v.obj->gc.visiting = 0;
        break;
    }
    case VAL_FOREIGN:
        printf("%s", (v.foreign && v.foreign->repr_str) ? v.foreign->repr_str : "<foreign>");
        break;
    }
}

static int provenance_depth(SubProvenance *p, SubProvenance **seen, int count) {
    if (!p || count >= PROVENANCE_MAX_DEPTH) return 0;
    for (int i = 0; i < count; i++) if (seen[i] == p) return 0;
    seen[count++] = p;
    int a = provenance_depth(p->parents[0], seen, count);
    int b = provenance_depth(p->parents[1], seen, count);
    return 1 + (a > b ? a : b);
}

static void provenance_sources(SubProvenance *p, SubArray *out,
                               SubProvenance **seen, int *count,
                               int *remaining) {
    if (!p || !out || !remaining || *remaining <= 0 ||
        *count >= PROVENANCE_MAX_DEPTH) return;
    for (int i = 0; i < *count; i++) if (seen[i] == p) return;
    seen[(*count)++] = p;
    char line[512];
    if (p->runtime)
        snprintf(line, sizeof(line), "%s (line %d, runtime)", p->operation, p->line);
    else
        snprintf(line, sizeof(line), "%s (line %d)", p->operation, p->line);
    array_push(out, make_str(line));
    (*remaining)--;
    provenance_sources(p->parents[0], out, seen, count, remaining);
    provenance_sources(p->parents[1], out, seen, count, remaining);
}

static SubVal make_why_value(SubVal value, ASTNode *operand) {
    SubVal result = make_object_val();
    SubVal depth = make_int(0);
    SubVal sources = make_array_val();
    SubVal rendered = val_to_str(value);
    SubVal text = make_str("");
    if (value.provenance) {
        SubProvenance *seen[PROVENANCE_MAX_DEPTH] = {0};
        depth = make_int(provenance_depth(value.provenance, seen, 0));
        int count = 0, remaining = PROVENANCE_MAX_DEPTH;
        memset(seen, 0, sizeof(seen));
        provenance_sources(value.provenance, sources.arr, seen, &count, &remaining);
        if (remaining == 0) array_push(sources.arr, make_str("... (more)"));
    } else {
        array_push(sources.arr, make_str("(no history)"));
    }
    if (operand && operand->type == AST_IDENTIFIER && operand->value) {
        size_t n = strlen(operand->value) + strlen(rendered.sv ? rendered.sv : "") + 4;
        char *named = malloc(n);
        if (named) {
            snprintf(named, n, "%s = %s", operand->value, rendered.sv ? rendered.sv : "null");
            val_free(text);
            text = make_str(named);
            free(named);
        }
    }
    object_set(result.obj, "depth", depth);
    object_set(result.obj, "sources", sources);
    object_set(result.obj, "value", rendered);
    object_set(result.obj, "text", text);
    return result;
}

/* ================================================================
   Environment Management
   ================================================================ */

Env *env_new(Env *parent) {
    Env *e = calloc(1, sizeof(Env));
    e->parent = parent;
    e->slots = NULL;
    e->slot_count = 0;
    e->slot_capacity = 0;
    return e;
}

void env_free(Env *env) {
    if (!env) return;
    EnvEntry *e = env->vars;
    while (e) {
        EnvEntry *n = e->next;
        free(e->name);
        val_free(e->val);
        free(e);
        e = n;
    }
    free(env->slots);
    free(env);
}

SubVal env_get_node(ASTNode *node, Env *env, const char *name) {
    /* Fast path: direct slot access when the identifier was resolved to the
       current env (depth 0). Depth > 0 is context-dependent so not cached. */
    if (node && node->resolved_slot >= 0 && node->resolved_depth == 0) {
        if (node->resolved_slot < env->slot_count)
            return env->slots[node->resolved_slot]->val;
    }
    /* Slow path: linear name search */
    for (Env *s = env; s; s = s->parent)
        for (EnvEntry *e = s->vars; e; e = e->next)
            if (strcmp(e->name, name) == 0) {
                /* Cache only depth-0 resolutions (variable in current env) */
                if (node && s == env) {
                    node->resolved_depth = 0;
                    node->resolved_slot = e->slot;
                }
                return e->val;
            }
    runtime_error("undefined variable '%s'", name);
    return NULL_VAL;
}

SubVal env_get(Env *env, const char *name) {
    return env_get_node(NULL, env, name);
}

static void env_ensure_slot(Env *env, int slot) {
    if (slot < 0) return;
    if (slot >= env->slot_capacity) {
        int new_cap = env->slot_capacity ? env->slot_capacity * 2 : 4;
        while (new_cap <= slot) new_cap *= 2;
        EnvEntry **ns = realloc(env->slots, (size_t)new_cap * sizeof(EnvEntry *));
        if (!ns) return;
        for (int i = env->slot_capacity; i < new_cap; i++)
            ns[i] = NULL;
        env->slots = ns;
        env->slot_capacity = new_cap;
    }
}

void env_define(Env *env, const char *name, SubVal val) {
    if (!env) return;
    EnvEntry *e = calloc(1, sizeof(EnvEntry));
    e->name = strdup(name);
    e->val  = val_copy(val);      /* see val_copy: a value, not a share */
    e->slot = env->slot_count;
    env_ensure_slot(env, e->slot);
    env->slots[e->slot] = e;
    env->slot_count++;
    e->next = env->vars;
    env->vars = e;
}

void env_set_node(ASTNode *node, Env *env, const char *name, SubVal val) {
    /* Fast path: direct slot access when the identifier was resolved to the
       current env (depth 0). Depth > 0 is context-dependent so not cached. */
    if (node && node->resolved_slot >= 0 && node->resolved_depth == 0) {
        if (node->resolved_slot < env->slot_count) {
            val_free(env->slots[node->resolved_slot]->val);
            env->slots[node->resolved_slot]->val = val_copy(val);
            return;
        }
    }
    /* Slow path: linear name search */
    for (Env *s = env; s; s = s->parent)
        for (EnvEntry *e = s->vars; e; e = e->next)
            if (strcmp(e->name, name) == 0) {
                if (node && s == env) {
                    node->resolved_depth = 0;
                    node->resolved_slot = e->slot;
                }
                val_free(e->val);
                e->val = val_copy(val);
                return;
            }
    /* Variable not found - create in current scope */
    env_define(env, name, val);
}

void env_set(Env *env, const char *name, SubVal val) {
    env_set_node(NULL, env, name, val);
}

/* ================================================================
   Binary Expression Evaluation
   ================================================================ */

static SubVal eval_binary(ASTNode *node, Env *env) {
    const char *op = node->value;

    /* --- Logical short-circuit (eval right lazily) --- */
    if (strcmp(op, "&&") == 0) {
        SubVal L = eval(node->left, env);
        if (!is_truthy(L)) {
            g_binary_left = L.provenance;
            g_binary_right = NULL;
            provenance_retain(g_binary_left);
            val_free(L);
            return make_bool(0);
        }
        SubVal R = eval(node->right, env);
        g_binary_left = L.provenance;
        g_binary_right = R.provenance;
        provenance_retain(g_binary_left);
        provenance_retain(g_binary_right);
        SubVal result = make_bool(is_truthy(R));
        val_free(L);
        val_free(R);
        return result;
    }
    if (strcmp(op, "||") == 0) {
        SubVal L = eval(node->left, env);
        if (is_truthy(L)) {
            g_binary_left = L.provenance;
            g_binary_right = NULL;
            provenance_retain(g_binary_left);
            val_free(L);
            return make_bool(1);
        }
        SubVal R = eval(node->right, env);
        g_binary_left = L.provenance;
        g_binary_right = R.provenance;
        provenance_retain(g_binary_left);
        provenance_retain(g_binary_right);
        SubVal result = make_bool(is_truthy(R));
        val_free(L);
        val_free(R);
        return result;
    }

    SubVal L = eval(node->left, env);
    SubVal R = eval(node->right, env);
    g_binary_left = L.provenance;
    g_binary_right = R.provenance;
    /* The operands may be released below before the caller adds the
       expression node to the provenance chain. Keep these parent references
       alive until that attachment is complete. */
    provenance_retain(g_binary_left);
    provenance_retain(g_binary_right);

    /* Extract all data into locals safely (never read union fields of wrong tag). */
    ValType ltype = L.type, rtype = R.type;
    const char *lsv = (ltype == VAL_STRING && L.sv) ? L.sv : "";
    const char *rsv = (rtype == VAL_STRING && R.sv) ? R.sv : "";
    long long liv = L.iv, riv = R.iv;
    double lfv = L.fv, rfv = R.fv;
    int lbv = L.bv, rbv = R.bv;
    ASTNode *lfn = L.fn, *rfn = R.fn;
    SubArray *larr = L.arr, *rarr = R.arr;
    SubObject *lobj = L.obj, *robj = R.obj;

    /* --- String concatenation (+) --- */
    if (strcmp(op, "+") == 0 && (ltype == VAL_STRING || rtype == VAL_STRING)) {
        SubVal ltmp = NULL_VAL, rtmp = NULL_VAL;
        if (ltype != VAL_STRING) {
            ltmp = val_to_str(L);
            lsv = ltmp.sv ? ltmp.sv : "";
        }
        if (rtype != VAL_STRING) {
            rtmp = val_to_str(R);
            rsv = rtmp.sv ? rtmp.sv : "";
        }
        size_t l_len = strlen(lsv);
        size_t r_len = strlen(rsv);
        size_t total = l_len + r_len + 1;
        char *buf = NULL;

        if (ltype == VAL_STRING && L.sv) {
            /* Capacity-doubling append: try to grow L's buffer.
               Makes s = s + x amortized O(1) instead of O(n). */
            /* Grow with room for a future append.  The allocator's usable
               size is not portable (and is unavailable on Windows/macOS). */
            size_t new_cap = total * 2;
            char *new_sv = (char *)realloc(L.sv, new_cap);
            if (new_sv) {
                L.sv = NULL;
                memcpy(new_sv + l_len, rsv, r_len + 1);
                SubVal r = {VAL_STRING, {.sv = new_sv}, NULL};
                val_free(ltmp);
                val_free(rtmp);
                val_free(L);
                val_free(R);
                return r;
            }
        }

        /* Fallback: allocate a fresh buffer */
        buf = (char *)malloc(total);
        if (buf) {
            memcpy(buf, lsv, l_len);
            memcpy(buf + l_len, rsv, r_len + 1);
        } else {
            buf = strdup("");
        }
        val_free(ltmp);
        val_free(rtmp);
        val_free(L);
        val_free(R);
        SubVal r = {VAL_STRING, {.sv = buf}, NULL};
        return r;
    }

    /* --- String comparison --- */
    if (ltype == VAL_STRING || rtype == VAL_STRING) {
        if (ltype != VAL_STRING || rtype != VAL_STRING) {
            val_free(L);
            val_free(R);
            if (strcmp(op, "==") == 0) return make_bool(0);
            if (strcmp(op, "!=") == 0) return make_bool(1);
            runtime_error("cannot compare string with %s using '%s'",
                    type_name(ltype == VAL_STRING ? rtype : ltype), op);
            return NULL_VAL;
        }
        int cmp = strcmp(lsv, rsv);
        val_free(L);
        val_free(R);
        if (strcmp(op, "==") == 0) return make_bool(cmp == 0);
        if (strcmp(op, "!=") == 0) return make_bool(cmp != 0);
        if (strcmp(op, "<")  == 0) return make_bool(cmp <  0);
        if (strcmp(op, "<=") == 0) return make_bool(cmp <= 0);
        if (strcmp(op, ">")  == 0) return make_bool(cmp >  0);
        if (strcmp(op, ">=") == 0) return make_bool(cmp >= 0);
        runtime_error("operator '%s' not supported for strings", op);
        return NULL_VAL;
    }
    val_free(L);
    val_free(R);

    /* --- Same-type non-numeric comparison --- */
    if (ltype == rtype) {
        switch (ltype) {
        case VAL_NULL:
            if (strcmp(op, "==") == 0) return make_bool(1);
            if (strcmp(op, "!=") == 0) return make_bool(0);
            runtime_error("cannot use '%s' on null", op);
            return NULL_VAL;
        case VAL_BOOL:
            if (strcmp(op, "==") == 0) return make_bool(lbv == rbv);
            if (strcmp(op, "!=") == 0) return make_bool(lbv != rbv);
            break; /* fall through to numeric */
        case VAL_FUNC:
            if (strcmp(op, "==") == 0) return make_bool(lfn == rfn);
            if (strcmp(op, "!=") == 0) return make_bool(lfn != rfn);
            runtime_error("cannot use '%s' on functions", op);
            return NULL_VAL;
        case VAL_ARRAY:
            if (strcmp(op, "==") == 0) return make_bool(larr == rarr);
            if (strcmp(op, "!=") == 0) return make_bool(larr != rarr);
            runtime_error("cannot use '%s' on arrays", op);
            return NULL_VAL;
        case VAL_OBJECT:
            if (strcmp(op, "==") == 0) return make_bool(lobj == robj);
            if (strcmp(op, "!=") == 0) return make_bool(lobj != robj);
            runtime_error("cannot use '%s' on objects", op);
            return NULL_VAL;
        default:
            break;
        }
    }

    /* --- Mixed type check --- */
    int both_numeric = (ltype == VAL_INT || ltype == VAL_FLOAT) &&
                       (rtype == VAL_INT || rtype == VAL_FLOAT);
    if (!both_numeric) {
        if (strcmp(op, "==") == 0) return make_bool(0);
        if (strcmp(op, "!=") == 0) return make_bool(1);
        runtime_error("cannot use '%s' on %s and %s",
                op, type_name(ltype), type_name(rtype));
        return NULL_VAL;
    }

    /* --- Numeric operations --- */
    /* Integers stay integers: routing int+int through a double silently
       loses the low bits above 2^53, so 4611686018427387904 + 1 answered
       ...904 through the interpreter while every other backend said ...905.
       Floats still go through double, and a comparison may mix the two. */
    int use_float = (ltype == VAL_FLOAT || rtype == VAL_FLOAT);
    long long ia = liv, ib = riv;
    double a = (ltype == VAL_FLOAT) ? lfv : (double)liv;
    double b = (rtype == VAL_FLOAT) ? rfv : (double)riv;

    /* Arithmetic */
    if (strcmp(op, "+") == 0)  return use_float ? make_float(a + b)    : make_int(ia + ib);
    if (strcmp(op, "-") == 0)  return use_float ? make_float(a - b)    : make_int(ia - ib);
    if (strcmp(op, "*") == 0)  return use_float ? make_float(a * b)    : make_int(ia * ib);

    if (strcmp(op, "/") == 0) {
        if (use_float ? b == 0.0 : ib == 0) { runtime_error("division by zero"); return NULL_VAL; }
        return use_float ? make_float(a / b) : make_int(ia / ib);
    }

    if (strcmp(op, "%") == 0) {
        if (use_float ? b == 0.0 : ib == 0) { runtime_error("modulo by zero"); return NULL_VAL; }
        return use_float ? make_float(fmod(a, b)) : make_int(ia % ib);
    }

    if (strcmp(op, "**") == 0) {
        double r = pow(a, b);
        /* A negative exponent produces a fraction, so truncating it to an
           integer turns 2 ** -1 into 0 rather than 0.5. Two integers still
           give an integer for non-negative exponents (2 ** 10 is 1024). */
        if (!use_float && b < 0) return make_float(r);
        return use_float ? make_float(r) : make_int((long long)r);
    }

    /* Comparison */
    if (strcmp(op, "==") == 0) return make_bool(a == b);
    if (strcmp(op, "!=") == 0) return make_bool(a != b);
    if (strcmp(op, "<")  == 0) return make_bool(a <  b);
    if (strcmp(op, "<=") == 0) return make_bool(a <= b);
    if (strcmp(op, ">")  == 0) return make_bool(a >  b);
    if (strcmp(op, ">=") == 0) return make_bool(a >= b);

    /* Bitwise (integers only) */
    if (strcmp(op, "&")  == 0) return make_int(ia & ib);
    if (strcmp(op, "|")  == 0) return make_int(ia | ib);
    if (strcmp(op, "^")  == 0) return make_int(ia ^ ib);
    if (strcmp(op, "<<") == 0) {
        if (ib < 0 || ib >= (long long)(sizeof(long long) * 8)) {
            runtime_error("left shift by %lld out of range", ib);
            return NULL_VAL;
        }
        return make_int(ia << ib);
    }
    if (strcmp(op, ">>") == 0) {
        if (ib < 0 || ib >= (long long)(sizeof(long long) * 8)) {
            runtime_error("right shift by %lld out of range", ib);
            return NULL_VAL;
        }
        return make_int(ia >> ib);
    }

    runtime_error("unknown binary operator '%s'", op);
    return NULL_VAL;
}

/* ================================================================
   Helper: check if flow-control flags should stop evaluation
   ================================================================ */

static int should_stop(Env *env) {
    return env->returning || env->breaking || env->continuing ||
           g_exception_thrown || g_runtime_aborted;
}

/* ================================================================
   Block Evaluation (walks children[] AND body->next chain)
   ================================================================ */

static SubVal eval_block(ASTNode *node, Env *env) {
    if (!node) return NULL_VAL;
    SubVal last = NULL_VAL;

    if (node->child_count > 0) {
        /* Walk children[] array (primary storage).
           Inline AST_IDENTIFIER to avoid the full eval() dispatch
           overhead for the common case of variable lookups. */
        for (int i = 0; i < node->child_count && !should_stop(env); i++) {
            val_free(last);
            last = NULL_VAL;
            ASTNode *child = node->children[i];
            if (child->type == AST_IDENTIFIER)
                last = val_copy(env_get_node(child, env, child->value));
            else if (child->type == AST_LITERAL) {
                if (child->data_type == TYPE_NULL) last = NULL_VAL;
                else if (child->data_type == TYPE_STRING) last = make_str(child->value);
                else if (child->data_type == TYPE_BOOL)
                    last = make_bool(child->value && strcmp(child->value, "true") == 0);
                else if (child->data_type == TYPE_FLOAT)
                    last = make_float(atof(child->value ? child->value : "0"));
                else last = make_int(sub_parse_int_literal(child->value));
            } else
                last = eval(child, env);
        }
    } else {
        /* Walk body->next linked-list chain (fallback for parser linked-list storage) */
        for (ASTNode *n = node->body; n && !should_stop(env); n = n->next) {
            val_free(last);
            last = eval(n, env);
        }
    }

    return last;
}

/* First statement of a statement list, honouring the same dual storage
   (children[] array or body->next chain) that eval_block walks. */
static ASTNode *stmt_first(ASTNode *node) {
    if (!node) return NULL;
    if (node->child_count > 0) return node->children[0];
    return node->body;
}

/* ================================================================
   Helper: propagate loop control from child env to parent
   Returns 1 if the caller should break out of the C loop.
   ================================================================ */

static int propagate_loop_control(Env *loop_env, Env *parent_env) {
    if (loop_env->returning) {
        parent_env->returning = 1;
        parent_env->ret_val   = loop_env->ret_val;
        return 1; /* break the C loop */
    }
    if (loop_env->breaking) {
        return 1; /* break the C loop */
    }
    /* continuing: just let the C loop continue to next iteration */
    return 0;
}

/* ================================================================
   String Method Helper (called from both CALL_EXPR and MEMBER_ACCESS)
   ================================================================ */

static SubVal eval_string_method(const char *str, const char *method,
                                 ASTNode *call_node, Env *env) {
    if (!str) str = "";

    /* --- Properties --- */
    if (strcmp(method, "length") == 0)
        return make_int((long long)strlen(str));

    /* --- Methods --- */
    if (strcmp(method, "upper") == 0) {
        char *r = strdup(str);
        for (int i = 0; r[i]; i++)
            r[i] = (char)toupper((unsigned char)r[i]);
        SubVal v = {VAL_STRING, .sv = r};
        return v;
    }

    if (strcmp(method, "lower") == 0) {
        char *r = strdup(str);
        for (int i = 0; r[i]; i++)
            r[i] = (char)tolower((unsigned char)r[i]);
        SubVal v = {VAL_STRING, .sv = r};
        return v;
    }

    if (strcmp(method, "substring") == 0) {
        long long start = 0;
        long long end   = (long long)strlen(str);
        int nargs = call_node ? call_node->child_count : 0;
        if (nargs > 0) {
            SubVal a = eval(call_node->children[0], env);
            start = val_as_int(a);
            val_free(a);
        }
        if (nargs > 1) {
            SubVal b = eval(call_node->children[1], env);
            end = val_as_int(b);
            val_free(b);
        }
        long long slen = (long long)strlen(str);
        if (start < 0) start = 0;
        if (end   < 0) end   = 0;
        if (start > slen) start = slen;
        if (end   > slen) end   = slen;
        if (start > end)   start = end;
        long long len = end - start;
        char *r = malloc((size_t)len + 1);
        memcpy(r, str + start, (size_t)len);
        r[len] = '\0';
        SubVal v = {VAL_STRING, .sv = r};
        return v;
    }

    if (strcmp(method, "split") == 0) {
        const char *sep = " ";
        SubVal sv = NULL_VAL;
        if (call_node && call_node->child_count > 0) {
            sv = eval(call_node->children[0], env);
            if (sv.type == VAL_STRING && sv.sv) sep = sv.sv;
        }
        SubVal arr = make_array_val();
        size_t sep_len = strlen(sep);
        if (sep_len == 0) {
            /* Split into individual characters */
            for (int i = 0; str[i]; i++) {
                char ch[2] = {str[i], '\0'};
                array_push(arr.arr, make_str(ch));
            }
        } else {
            const char *p = str;
            while (1) {
                const char *next = strstr(p, sep);
                size_t part_len = next ? (size_t)(next - p) : strlen(p);
                char *part = malloc(part_len + 1);
                memcpy(part, p, part_len);
                part[part_len] = '\0';
                array_push(arr.arr, (SubVal){VAL_STRING, .sv = part});
                if (next) p = next + sep_len; else break;
            }
        }
        val_free(sv);
        return arr;
    }

    if (strcmp(method, "contains") == 0) {
        int found = 0;
        if (call_node && call_node->child_count > 0) {
            SubVal sv = eval(call_node->children[0], env);
            if (sv.type == VAL_STRING && sv.sv) {
                found = sub_fast_find_bytes((const uint8_t *)str, strlen(str),
                                            (const uint8_t *)sv.sv, strlen(sv.sv)) >= 0;
            }
            val_free(sv);
        }
        return make_bool(found);
    }

    if (strcmp(method, "replace") == 0) {
        const char *old_s = "", *new_s = "";
        SubVal v0 = NULL_VAL, v1 = NULL_VAL;
        if (call_node) {
            if (call_node->child_count > 0) {
                v0 = eval(call_node->children[0], env);
                if (v0.type == VAL_STRING) old_s = v0.sv ? v0.sv : "";
            }
            if (call_node->child_count > 1) {
                v1 = eval(call_node->children[1], env);
                if (v1.type == VAL_STRING) new_s = v1.sv ? v1.sv : "";
            }
        }
        size_t slen = strlen(str);
        size_t old_len = strlen(old_s);
        size_t new_len = strlen(new_s);
        if (old_len == 0) { val_free(v0); val_free(v1); return make_str(str); }

        int64_t need = sub_fast_replace_bytes((const uint8_t *)str, slen,
                                              (const uint8_t *)old_s, old_len,
                                              (const uint8_t *)new_s, new_len,
                                              NULL, 0);
        char *result = malloc((need > 0 ? (size_t)need : 0) + 1);
        if (need > 0) {
            sub_fast_replace_bytes((const uint8_t *)str, slen,
                                   (const uint8_t *)old_s, old_len,
                                   (const uint8_t *)new_s, new_len,
                                   (uint8_t *)result, (size_t)need);
        }
        result[need > 0 ? (size_t)need : 0] = '\0';
        val_free(v0);
        val_free(v1);
        SubVal v = {VAL_STRING, .sv = result};
        return v;
    }

    if (strcmp(method, "trim") == 0) {
        const char *start = str;
        while (*start && isspace((unsigned char)*start)) start++;
        const char *end = str + strlen(str);
        while (end > start && isspace((unsigned char)*(end - 1))) end--;
        size_t len = (size_t)(end - start);
        char *r = malloc(len + 1);
        memcpy(r, start, len);
        r[len] = '\0';
        SubVal v = {VAL_STRING, .sv = r};
        return v;
    }

    if (strcmp(method, "char_at") == 0) {
        long long idx = 0;
        if (call_node && call_node->child_count > 0) {
            SubVal iv = eval(call_node->children[0], env);
            idx = val_as_int(iv);
            val_free(iv);
        }
        long long slen = (long long)strlen(str);
        if (idx < 0) idx += slen; /* support negative indices */
        if (idx < 0 || idx >= slen) {
            runtime_error("char_at(%lld) out of range [0, %lld)", idx, slen);
            return NULL_VAL;
        }
        char ch[2] = {str[idx], '\0'};
        return make_str(ch);
    }

    runtime_error("string has no method '%s'", method);
    return NULL_VAL;
}

/* ================================================================
   Array Method Helper
   ================================================================ */

static SubVal eval_array_method(SubArray *arr, const char *method,
                                ASTNode *call_node, Env *env) {
    if (!arr) {
        runtime_error("cannot call method on null array");
        return NULL_VAL;
    }

    /* --- Properties --- */
    if (strcmp(method, "length") == 0)
        return make_int((long long)arr->count);

    /* --- Methods --- */
    if (strcmp(method, "push") == 0) {
        if (call_node && call_node->child_count > 0) {
            SubVal item = eval(call_node->children[0], env);
            array_push(arr, item);
        }
        return NULL_VAL;
    }

    if (strcmp(method, "pop") == 0)
        return array_pop(arr);

    if (strcmp(method, "join") == 0) {
        const char *sep = "";
        SubVal v = NULL_VAL;
        if (call_node && call_node->child_count > 0) {
            v = eval(call_node->children[0], env);
            if (v.type == VAL_STRING) sep = v.sv ? v.sv : "";
        }
        /* Calculate total length */
        size_t total = 1; /* at least NUL terminator */
        for (int i = 0; i < arr->count; i++) {
            SubVal s = val_to_str(arr->items[i]);
            total += strlen(s.sv);
            if (i < arr->count - 1) total += strlen(sep);
            val_free(s);
        }
        char *result = malloc(total);
        char *r = result;
        for (int i = 0; i < arr->count; i++) {
            SubVal s = val_to_str(arr->items[i]);
            size_t slen = strlen(s.sv);
            memcpy(r, s.sv, slen);
            r += slen;
            val_free(s);
            if (i < arr->count - 1) {
                size_t seplen = strlen(sep);
                memcpy(r, sep, seplen);
                r += seplen;
            }
        }
        *r = '\0';
        val_free(v);
        SubVal res = {VAL_STRING, .sv = result};
        return res;
    }

    runtime_error("array has no method '%s'", method);
    return NULL_VAL;
}


static long long sub_tcp_listen(const char *host, int port);
static long long sub_tcp_accept(int server_fd);
static long long sub_tcp_connect(const char *host, int port);
static char     *sub_tcp_read(int fd, long long max_bytes, size_t *out_len);
static long long sub_tcp_write(int fd, const char *data, size_t len);
static int       sub_tcp_close(int fd);
static char     *sub_tcp_peer(int fd);
static long long sub_tcp_port(int fd);
static SubVal    sub_http_read_request(int fd);
static long long sub_http_send_response(int fd, int status, const char *ctype, const char *body);
static long long sub_http_respond(int fd, int status, SubObject *headers, const char *body);
static SubVal    sub_https_read_request(int handle);
static long long sub_https_send_response(int handle, int status, const char *ctype, const char *body);
static long long sub_https_respond(int handle, int status, SubObject *headers, const char *body);
static SubVal    sub_https_request(const char *method, const char *url, SubObject *headers,
                                   const char *body, int verify, const char *ca_path);
static SubVal    sub_https_download(const char *url, const char *dest_path, SubObject *headers,
                                    int verify, const char *ca_path);
static SubVal    sub_exec_argv(SubArray *argv_arr);
static long long sub_time_ms(void);
static void      sub_sleep_ms(long long ms);
static long long sub_ffi_open(const char *path);
static long long sub_ffi_sym(long long lib_id, const char *name);
static int       sub_ffi_close(long long lib_id);
static const char *sub_ffi_last_error(void);
static SubVal    sub_ffi_call_id(long long sym_id, DataType ret_type, SubVal *args, int argc);
static void     *sub_ffi_lookup_decl(ASTNode *fn_decl);
static void      sub_ffi_bind_decl(ASTNode *ffi_node, Env *env);
static SubVal    sub_ffi_invoke(void *fn, DataType ret_type, SubVal *args, int argc);

static SubVal eval_foreign_method_args(SubForeign *f, const char *method,
                                       ASTNode *node, int start_idx, Env *env) {
    int argc = (node->child_count > start_idx) ? (node->child_count - start_idx) : 0;
    SubVal *argv = argc > 0 ? malloc((size_t)argc * sizeof(SubVal)) : NULL;
    int evaluated = 0;
    for (int i = 0; i < argc; i++) {
        argv[i] = eval(node->children[start_idx + i], env);
        evaluated++;
        if (g_runtime_aborted || g_exception_thrown) break;
    }
    SubVal res = NULL_VAL;
    if (!g_runtime_aborted && !g_exception_thrown) {
        res = foreign_call_method(f, method, argv, argc);
    }
    for (int i = 0; i < evaluated; i++) val_free(argv[i]);
    free(argv);
    return res;
}

static SubVal eval_foreign_direct_args(SubForeign *f, ASTNode *node, int start_idx, Env *env) {
    int argc = (node->child_count > start_idx) ? (node->child_count - start_idx) : 0;
    SubVal *argv = argc > 0 ? malloc((size_t)argc * sizeof(SubVal)) : NULL;
    int evaluated = 0;
    for (int i = 0; i < argc; i++) {
        argv[i] = eval(node->children[start_idx + i], env);
        evaluated++;
        if (g_runtime_aborted || g_exception_thrown) break;
    }
    SubVal res = NULL_VAL;
    if (!g_runtime_aborted && !g_exception_thrown) {
        res = foreign_call_direct(f, argv, argc);
    }
    for (int i = 0; i < evaluated; i++) val_free(argv[i]);
    free(argv);
    return res;
}

static SubVal eval_call_expr(ASTNode *node, Env *env) {


        /* --- Member method call: obj.method(args) --- */
        if (node->left && node->left->type == AST_MEMBER_ACCESS) {
            ASTNode *member_node = node->left;
            const char *method   = member_node->value;
            SubVal obj           = eval(member_node->left, env);
            SubVal res           = NULL_VAL;

            if (obj.type == VAL_STRING) {
                res = eval_string_method(obj.sv, method, node, env);
                val_free(obj);
                return res;
            }

            if (obj.type == VAL_ARRAY && obj.arr) {
                res = eval_array_method(obj.arr, method, node, env);
                val_free(obj);
                return res;
            }

            if (obj.type == VAL_FOREIGN && obj.foreign) {
                res = eval_foreign_method_args(obj.foreign, method, node, 0, env);
                val_free(obj);
                return res;
            }

            runtime_error("cannot call method '%s' on %s",
                    method ? method : "(null)", type_name(obj.type));
            val_free(obj);
            return NULL_VAL;
        }

        /* --- Named builtin / user function call --- */
        const char *fn = node->value;

        /* ==== Builtins ==== */

        /* print / show / eprint: each arg on its own line.
           An argument that failed to evaluate has no value worth showing —
           printing it would put a bare "null" under the error message. */
        if (fn && (strcmp(fn, "print") == 0 || strcmp(fn, "show") == 0 ||
                   strcmp(fn, "eprint") == 0)) {
            FILE *out = (strcmp(fn, "eprint") == 0) ? stderr : stdout;
            for (int i = 0; i < node->child_count; i++) {
                SubVal arg = eval(node->children[i], env);
                if (g_runtime_aborted) { val_free(arg); return NULL_VAL; }
                if (out == stdout) {
                    print_val(arg);
                } else {
                    SubVal s = val_to_str(arg);
                    fputs(s.sv ? s.sv : "", stderr);
                    val_free(s);
                }
                val_free(arg);
                fputc('\n', out);
            }
            return NULL_VAL;
        }

        /* println / eprintln: all args on one line, space-separated, then newline */
        if (fn && (strcmp(fn, "println") == 0 || strcmp(fn, "eprintln") == 0)) {
            FILE *out = (strcmp(fn, "eprintln") == 0) ? stderr : stdout;
            for (int i = 0; i < node->child_count; i++) {
                SubVal arg = eval(node->children[i], env);
                if (g_runtime_aborted) { val_free(arg); return NULL_VAL; }
                if (i > 0) fputc(' ', out);
                if (out == stdout) {
                    print_val(arg);
                } else {
                    SubVal s = val_to_str(arg);
                    fputs(s.sv ? s.sv : "", stderr);
                    val_free(s);
                }
                val_free(arg);
            }
            fputc('\n', out);
            return NULL_VAL;
        }

        /* str / to_string: convert to string */
        if (fn && (strcmp(fn, "str") == 0 || strcmp(fn, "to_string") == 0)) {
            if (node->child_count > 0) {
                SubVal v = eval(node->children[0], env);
                SubVal r = val_to_str(v);
                val_free(v);
                return r;
            }
            return make_str("");
        }

        /* int: convert to integer */
        if (fn && strcmp(fn, "int") == 0) {
            if (node->child_count > 0) {
                SubVal raw = eval(node->children[0], env);
                SubVal v = to_number(raw);
                long long res = (v.type == VAL_FLOAT) ? (long long)v.fv : v.iv;
                val_free(raw);
                return make_int(res);
            }
            return make_int(0);
        }

        /* float: convert to float */
        if (fn && strcmp(fn, "float") == 0) {
            if (node->child_count > 0) {
                SubVal raw = eval(node->children[0], env);
                SubVal v = to_number(raw);
                double res = (v.type == VAL_FLOAT ? v.fv : (double)v.iv);
                val_free(raw);
                return make_float(res);
            }
            return make_float(0.0);
        }

        /* len: length of string, array, object, or foreign container */
        if (fn && strcmp(fn, "len") == 0) {
            if (node->child_count > 0) {
                SubVal v = eval(node->children[0], env);
                long long result = 0;
                if (v.type == VAL_STRING) result = (long long)strlen(v.sv ? v.sv : "");
                else if (v.type == VAL_ARRAY  && v.arr) result = (long long)v.arr->count;
                else if (v.type == VAL_OBJECT && v.obj) result = (long long)v.obj->count;
                else if (v.type == VAL_FOREIGN && v.foreign) result = foreign_len(v.foreign);
                val_free(v);
                return make_int(result);
            }
            return make_int(0);
        }

        /* type: return type name as string */
        if (fn && strcmp(fn, "type") == 0) {
            if (node->child_count > 0) {
                SubVal v = eval(node->children[0], env);
                SubVal r = make_str(type_name(v.type));
                val_free(v);
                return r;
            }
            return make_str("null");
        }

        /* abs: absolute value */
        if (fn && strcmp(fn, "abs") == 0 && node->child_count > 0) {
            SubVal v = eval(node->children[0], env);
            SubVal result;
            if (v.type == VAL_FLOAT) result = make_float(fabs(v.fv));
            else if (v.type == VAL_INT) result = make_int(llabs(v.iv));
            else result = v;
            val_free(v);
            return result;
        }

        /* min: minimum of two values */
        if (fn && strcmp(fn, "min") == 0 && node->child_count >= 2) {
            SubVal a = eval(node->children[0], env);
            SubVal b = eval(node->children[1], env);
            double da = (a.type == VAL_FLOAT) ? a.fv : (double)a.iv;
            double db = (b.type == VAL_FLOAT) ? b.fv : (double)b.iv;
            int uf = (a.type == VAL_FLOAT || b.type == VAL_FLOAT);
            SubVal result = uf ? make_float(da < db ? da : db) : make_int(da < db ? (long long)da : (long long)db);
            val_free(a);
            val_free(b);
            return result;
        }

        /* max: maximum of two values */
        if (fn && strcmp(fn, "max") == 0 && node->child_count >= 2) {
            SubVal a = eval(node->children[0], env);
            SubVal b = eval(node->children[1], env);
            double da = (a.type == VAL_FLOAT) ? a.fv : (double)a.iv;
            double db = (b.type == VAL_FLOAT) ? b.fv : (double)b.iv;
            int uf = (a.type == VAL_FLOAT || b.type == VAL_FLOAT);
            SubVal result = uf ? make_float(da > db ? da : db) : make_int(da > db ? (long long)da : (long long)db);
            val_free(a);
            val_free(b);
            return result;
        }

        /* sqrt: square root */
        if (fn && strcmp(fn, "sqrt") == 0 && node->child_count > 0) {
            SubVal v = to_number(eval(node->children[0], env));
            double d = (v.type == VAL_FLOAT) ? v.fv : (double)v.iv;
            val_free(v);
            return make_float(sqrt(d));
        }

        /* floor: floor */
        if (fn && strcmp(fn, "floor") == 0 && node->child_count > 0) {
            SubVal v = to_number(eval(node->children[0], env));
            double d = (v.type == VAL_FLOAT) ? v.fv : (double)v.iv;
            val_free(v);
            return make_int((long long)floor(d));
        }

        /* ceil: ceiling */
        if (fn && strcmp(fn, "ceil") == 0 && node->child_count > 0) {
            SubVal v = to_number(eval(node->children[0], env));
            double d = (v.type == VAL_FLOAT) ? v.fv : (double)v.iv;
            val_free(v);
            return make_int((long long)ceil(d));
        }

        /* round: round to nearest integer */
        if (fn && strcmp(fn, "round") == 0 && node->child_count > 0) {
            SubVal v = to_number(eval(node->children[0], env));
            double d = (v.type == VAL_FLOAT) ? v.fv : (double)v.iv;
            val_free(v);
            return make_int((long long)round(d));
        }

        /* upper: string to uppercase */
        if (fn && strcmp(fn, "upper") == 0 && node->child_count > 0) {
            SubVal v = eval(node->children[0], env);
            SubVal result;
            if (v.type == VAL_STRING && v.sv) {
                char *r = strdup(v.sv);
                for (int i = 0; r[i]; i++)
                    r[i] = (char)toupper((unsigned char)r[i]);
                result = (SubVal){VAL_STRING, .sv = r};
            } else {
                result = v;
            }
            val_free(v);
            return result;
        }

        /* lower: string to lowercase */
        if (fn && strcmp(fn, "lower") == 0 && node->child_count > 0) {
            SubVal v = eval(node->children[0], env);
            SubVal result;
            if (v.type == VAL_STRING && v.sv) {
                char *r = strdup(v.sv);
                for (int i = 0; r[i]; i++)
                    r[i] = (char)tolower((unsigned char)r[i]);
                result = (SubVal){VAL_STRING, .sv = r};
            } else {
                result = v;
            }
            val_free(v);
            return result;
        }

        /* split(s[, sep]) */
        if (fn && strcmp(fn, "split") == 0 && node->child_count > 0) {
            SubVal sv = eval(node->children[0], env);
            SubVal result;
            if (sv.type == VAL_FOREIGN && sv.foreign) {
                result = eval_foreign_method_args(sv.foreign, "split", node, 1, env);
            } else if (sv.type == VAL_STRING) {
                ASTNode temp = *node;
                temp.child_count = node->child_count - 1;
                temp.children    = node->child_count > 1 ? &node->children[1] : NULL;
                result = eval_string_method(sv.sv, "split", &temp, env);
            } else {
                result = make_array_val();
            }
            val_free(sv);
            return result;
        }

        /* join: join array elements with separator (or forward to foreign .join()) */
        if (fn && strcmp(fn, "join") == 0 && node->child_count >= 1) {
            SubVal arr = eval(node->children[0], env);
            SubVal result;
            if (arr.type == VAL_FOREIGN && arr.foreign) {
                result = eval_foreign_method_args(arr.foreign, "join", node, 1, env);
            } else if (arr.type == VAL_ARRAY && arr.arr) {
                ASTNode temp = *node;
                temp.child_count = node->child_count - 1;
                temp.children    = node->child_count > 1 ? &node->children[1] : NULL;
                result = eval_array_method(arr.arr, "join", &temp, env);
            } else {
                result = make_str("");
            }
            val_free(arr);
            return result;
        }

        /* substring(s, start[, end]) */
        if (fn && strcmp(fn, "substring") == 0 && node->child_count >= 1) {
            SubVal sv = eval(node->children[0], env);
            SubVal result;
            if (sv.type == VAL_FOREIGN && sv.foreign) {
                result = eval_foreign_method_args(sv.foreign, "substring", node, 1, env);
            } else if (sv.type == VAL_STRING && node->child_count >= 2) {
                ASTNode temp = *node;
                temp.child_count = node->child_count - 1;
                temp.children    = &node->children[1];
                result = eval_string_method(sv.sv, "substring", &temp, env);
            } else {
                result = NULL_VAL;
            }
            val_free(sv);
            return result;
        }

        /* contains(s, sub) */
        if (fn && strcmp(fn, "contains") == 0 && node->child_count >= 1) {
            SubVal sv = eval(node->children[0], env);
            SubVal result;
            if (sv.type == VAL_FOREIGN && sv.foreign) {
                result = eval_foreign_method_args(sv.foreign, "contains", node, 1, env);
            } else if (sv.type == VAL_STRING && node->child_count >= 2) {
                ASTNode temp = *node;
                temp.child_count = node->child_count - 1;
                temp.children    = &node->children[1];
                result = eval_string_method(sv.sv, "contains", &temp, env);
            } else {
                result = make_bool(0);
            }
            val_free(sv);
            return result;
        }

        /* replace(s, old, new) */
        if (fn && strcmp(fn, "replace") == 0 && node->child_count >= 1) {
            SubVal sv = eval(node->children[0], env);
            SubVal result;
            if (sv.type == VAL_FOREIGN && sv.foreign) {
                result = eval_foreign_method_args(sv.foreign, "replace", node, 1, env);
            } else if (sv.type == VAL_STRING && node->child_count >= 3) {
                ASTNode temp = *node;
                temp.child_count = node->child_count - 1;
                temp.children    = &node->children[1];
                result = eval_string_method(sv.sv, "replace", &temp, env);
            } else {
                result = NULL_VAL;
            }
            val_free(sv);
            return result;
        }

        /* trim(s) */
        if (fn && strcmp(fn, "trim") == 0 && node->child_count > 0) {
            SubVal sv = eval(node->children[0], env);
            SubVal result;
            if (sv.type == VAL_STRING) {
                result = eval_string_method(sv.sv, "trim", NULL, env);
            } else {
                result = sv;
            }
            val_free(sv);
            return result;
        }

        /* char_at(s, i) */
        if (fn && strcmp(fn, "char_at") == 0 && node->child_count >= 1) {
            SubVal sv = eval(node->children[0], env);
            SubVal result;
            if (sv.type == VAL_FOREIGN && sv.foreign) {
                result = eval_foreign_method_args(sv.foreign, "char_at", node, 1, env);
            } else if (sv.type == VAL_STRING && node->child_count >= 2) {
                ASTNode temp = *node;
                temp.child_count = node->child_count - 1;
                temp.children    = &node->children[1];
                result = eval_string_method(sv.sv, "char_at", &temp, env);
            } else {
                result = NULL_VAL;
            }
            val_free(sv);
            return result;
        }

        /* push(arr, item) / append(arr, item) */
        if (fn && (strcmp(fn, "push") == 0 || strcmp(fn, "append") == 0) &&
            node->child_count >= 2) {
            int borrowed_arr = node->children[0]->type == AST_IDENTIFIER;
            SubVal arr = borrowed_arr
                ? env_get_node(node->children[0], env, node->children[0]->value)
                : eval(node->children[0], env);
            if (arr.type == VAL_ARRAY && arr.arr) {
                SubVal item = eval(node->children[1], env);
                array_push(arr.arr, item);
            }
            if (!borrowed_arr)
                val_free(arr);
            return NULL_VAL;
        }

        /* pop(arr) */
        if (fn && strcmp(fn, "pop") == 0 && node->child_count > 0) {
            int borrowed_arr = node->children[0]->type == AST_IDENTIFIER;
            SubVal arr = borrowed_arr
                ? env_get_node(node->children[0], env, node->children[0]->value)
                : eval(node->children[0], env);
            SubVal result;
            if (arr.type == VAL_ARRAY && arr.arr)
                result = array_pop(arr.arr);
            else
                result = NULL_VAL;
            if (!borrowed_arr)
                val_free(arr);
            return result;
        }

        /* input([prompt]) */
        if (fn && strcmp(fn, "input") == 0) {
            SubVal prompt = NULL_VAL;
            if (node->child_count > 0) {
                prompt = eval(node->children[0], env);
                print_val(prompt);
                val_free(prompt);
            }
            char buf[1024];
            if (!fgets(buf, sizeof(buf), stdin)) {
                SubVal empty = make_str("");
                provenance_attach(&empty, node, "input() = \"\"", NULL, NULL, 1);
                return empty;
            }
            size_t l = strlen(buf);
            if (l > 0 && buf[l - 1] == '\n') buf[l - 1] = '\0';
            SubVal input = make_str(buf);
            char label[1200];
            snprintf(label, sizeof(label), "input() = %s", buf);
            provenance_attach(&input, node, label, NULL, NULL, 1);
            return input;
        }

        if (fn && strcmp(fn, "read_file") == 0) {
            if (node->child_count < 1) runtime_error("read_file needs a path");
            SubVal pv = eval(node->children[0], env);
            const char *path = pv.type == VAL_STRING && pv.sv ? pv.sv : "";
            size_t len = 0;
            char *data = read_file_bytes(path, &len);
            val_free(pv);
            if (!data) return NULL_VAL;
            (void)len;
            return (SubVal){VAL_STRING, {.sv = data}, NULL};
        }

        if (fn && strcmp(fn, "sha256") == 0) {
            if (node->child_count < 1) runtime_error("sha256 needs a string");
            SubVal input = eval(node->children[0], env);
            const char *text = input.type == VAL_STRING && input.sv ? input.sv : "";
            char *digest = sha256_string(text);
            val_free(input);
            if (!digest) return NULL_VAL;
            return (SubVal){VAL_STRING, {.sv = digest}, NULL};
        }

        if (fn && (strcmp(fn, "write_file") == 0 ||
                   strcmp(fn, "append_file") == 0)) {
            if (node->child_count < 2)
                runtime_error("%s needs a path and content", fn);
            SubVal pv = eval(node->children[0], env);
            SubVal cv = eval(node->children[1], env);
            const char *path = pv.type == VAL_STRING && pv.sv ? pv.sv : "";
            const char *content = cv.type == VAL_STRING && cv.sv ? cv.sv : "";
            FILE *f = fopen(path, strcmp(fn, "write_file") == 0 ? "wb" : "ab");
            if (!f) {
                val_free(pv);
                val_free(cv);
                runtime_error("%s: cannot open '%s': %s", fn, path, strerror(errno));
                return NULL_VAL;
            }
            size_t len = strlen(content);
            size_t wrote = len ? fwrite(content, 1, len, f) : 0;
            int failed = ferror(f);
            fclose(f);
            val_free(pv);
            val_free(cv);
            if (failed || wrote != len) {
                runtime_error("%s: cannot write '%s'", fn, path);
                return NULL_VAL;
            }
            return make_int((long long)wrote);
        }

        if (fn && (strcmp(fn, "file_exists") == 0 || strcmp(fn, "is_dir") == 0)) {
            if (node->child_count < 1)
                runtime_error("%s needs a path", fn);
            SubVal pv = eval(node->children[0], env);
            const char *path = pv.type == VAL_STRING && pv.sv ? pv.sv : "";
            struct stat st;
            int exists = stat(path, &st) == 0;
            val_free(pv);
            if (strcmp(fn, "is_dir") == 0) exists = exists && S_ISDIR(st.st_mode);
            return make_bool(exists);
        }

        if (fn && strcmp(fn, "mkdir") == 0) {
            if (node->child_count < 1) runtime_error("mkdir needs a path");
            SubVal pv = eval(node->children[0], env);
            const char *path = pv.type == VAL_STRING && pv.sv ? pv.sv : "";
            if (mkdir_parents(path) != 0) {
                val_free(pv);
                runtime_error("mkdir: cannot create '%s': %s", path, strerror(errno));
                return NULL_VAL;
            }
            val_free(pv);
            return make_bool(1);
        }

        if (fn && strcmp(fn, "list_dir") == 0) {
            if (node->child_count < 1) runtime_error("list_dir needs a path");
            SubVal pv = eval(node->children[0], env);
            const char *path = pv.type == VAL_STRING && pv.sv ? pv.sv : "";
            SubVal result = make_array_val();
#ifdef _WIN32
            char pattern[4096];
            if (snprintf(pattern, sizeof(pattern), "%s\\*", path) >= (int)sizeof(pattern))
                runtime_error("list_dir: path too long '%s'", path);
            struct _finddata_t item;
            intptr_t h = _findfirst(pattern, &item);
            if (h == -1) {
                val_free(pv);
                runtime_error("list_dir: cannot read '%s': %s", path, strerror(errno));
                return NULL_VAL;
            }
            do {
                if (strcmp(item.name, ".") && strcmp(item.name, ".."))
                    array_push(result.arr, make_str(item.name));
            } while (_findnext(h, &item) == 0);
            _findclose(h);
#else
            DIR *dir = opendir(path);
            if (!dir) {
                val_free(pv);
                runtime_error("list_dir: cannot read '%s': %s", path, strerror(errno));
                return NULL_VAL;
            }
            struct dirent *entry;
            while ((entry = readdir(dir)) != NULL)
                if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
                    array_push(result.arr, make_str(entry->d_name));
            closedir(dir);
#endif
            val_free(pv);
            for (int i = 0; i < result.arr->count; i++)
                for (int j = i + 1; j < result.arr->count; j++)
                    if (strcmp(result.arr->items[i].sv, result.arr->items[j].sv) > 0) {
                        SubVal t = result.arr->items[i];
                        result.arr->items[i] = result.arr->items[j];
                        result.arr->items[j] = t;
                    }
            return result;
        }

        if (fn && strcmp(fn, "remove") == 0) {
            if (node->child_count < 1) runtime_error("remove needs a path");
            SubVal pv = eval(node->children[0], env);
            const char *path = pv.type == VAL_STRING && pv.sv ? pv.sv : "";
            int rc = rmdir(path);
            if (rc != 0 && (errno == ENOTDIR || errno == EINVAL))
                rc = remove(path);
            if (rc != 0 && errno == ENOENT) {
                val_free(pv);
                return make_bool(0);
            }
            if (rc != 0) {
                runtime_error("remove: cannot remove '%s': %s", path, strerror(errno));
                val_free(pv);
                return NULL_VAL;
            }
            val_free(pv);
            return make_bool(1);
        }

        if (fn && strcmp(fn, "rename") == 0) {
            if (node->child_count < 2) runtime_error("rename needs source and destination");
            SubVal from = eval(node->children[0], env);
            SubVal to = eval(node->children[1], env);
            const char *src = from.type == VAL_STRING && from.sv ? from.sv : "";
            const char *dst = to.type == VAL_STRING && to.sv ? to.sv : "";
            if (rename(src, dst) != 0) {
                val_free(from);
                val_free(to);
                runtime_error("rename: cannot rename '%s' to '%s': %s",
                              src, dst, strerror(errno));
                return NULL_VAL;
            }
            val_free(from);
            val_free(to);
            return make_bool(1);
        }

        if (fn && strcmp(fn, "env") == 0) {
            if (node->child_count < 1) runtime_error("env needs a name");
            SubVal nv = eval(node->children[0], env);
            const char *name = nv.type == VAL_STRING && nv.sv ? nv.sv : "";
            const char *value = getenv(name);
            val_free(nv);
            return make_str(value ? value : "");
        }

        if (fn && strcmp(fn, "args") == 0)
            return builtin_args();

        if (fn && strcmp(fn, "gc_collect") == 0) {
            return make_int(gc_collect_internal());
        }

        if (fn && strcmp(fn, "gc_stats") == 0) {
            /* Snapshot counters before allocating the stats object itself. */
            long long tracked     = g_gc_tracked;
            long long collections = g_gc_collections;
            long long freed       = g_gc_total_freed;
            long long threshold   = g_gc_threshold;
            SubVal obj = make_object_val();
            if (obj.obj) {
                object_set(obj.obj, "tracked",     make_int(tracked));
                object_set(obj.obj, "collections", make_int(collections));
                object_set(obj.obj, "freed",       make_int(freed));
                object_set(obj.obj, "threshold",   make_int(threshold));
            }
            return obj;
        }

        if (fn && strcmp(fn, "gc_threshold") == 0) {
            long long prev = g_gc_threshold;
            if (node->child_count >= 1) {
                SubVal tv = eval(node->children[0], env);
                long long next = val_as_int(tv);
                val_free(tv);
                if (next < 0) next = 0;
                g_gc_threshold = next;
            }
            return make_int(prev);
        }

        if (fn && strcmp(fn, "fast_backend") == 0) {
            return make_str(sub_fast_backend_name());
        }

        if (fn && strcmp(fn, "fast_runtime_info") == 0) {
            SubVal obj = make_object_val();
            if (obj.obj) {
                object_set(obj.obj, "backend", make_str(sub_fast_backend_name()));
                object_set(obj.obj, "abi_version", make_int((long long)sub_fast_abi_version()));
                object_set(obj.obj, "modules", make_str(sub_fast_modules_list()));
            }
            return obj;
        }

        if (fn && strcmp(fn, "hmac_sha256") == 0 && node->child_count >= 2) {
            SubVal kv = eval(node->children[0], env);
            SubVal mv = eval(node->children[1], env);
            SubVal ks = val_to_str(kv), ms = val_to_str(mv);
            const char *k = ks.sv ? ks.sv : "";
            const char *m = ms.sv ? ms.sv : "";
            char hex[65];
            hex[0] = '\0';
            sub_fast_hmac_sha256_hex((const uint8_t *)k, strlen(k),
                                     (const uint8_t *)m, strlen(m), hex);
            val_free(kv); val_free(mv); val_free(ks); val_free(ms);
            return make_str(hex);
        }

        if (fn && strcmp(fn, "ct_equal") == 0 && node->child_count >= 2) {
            SubVal av = eval(node->children[0], env);
            SubVal bv = eval(node->children[1], env);
            SubVal as = val_to_str(av), bs = val_to_str(bv);
            const char *sa = as.sv ? as.sv : "";
            const char *sb = bs.sv ? bs.sv : "";
            int eq = sub_fast_ct_eq((const uint8_t *)sa, strlen(sa),
                                    (const uint8_t *)sb, strlen(sb));
            val_free(av); val_free(bv); val_free(as); val_free(bs);
            return make_bool(eq != 0);
        }

        if (fn && (strcmp(fn, "fast_base64_encode") == 0 ||
                   strcmp(fn, "fast_base64_decode") == 0 ||
                   strcmp(fn, "fast_hex_encode") == 0 ||
                   strcmp(fn, "fast_hex_decode") == 0 ||
                   strcmp(fn, "fast_url_encode") == 0 ||
                   strcmp(fn, "fast_url_decode") == 0) && node->child_count >= 1) {
            SubVal sv = eval(node->children[0], env);
            SubVal ss = val_to_str(sv);
            const uint8_t *in = (const uint8_t *)(ss.sv ? ss.sv : "");
            size_t in_len = strlen((const char *)in);
            int64_t need = -1;
            if (strcmp(fn, "fast_base64_encode") == 0) need = sub_fast_base64_encode(in, in_len, NULL, 0);
            else if (strcmp(fn, "fast_base64_decode") == 0) need = sub_fast_base64_decode(in, in_len, NULL, 0);
            else if (strcmp(fn, "fast_hex_encode") == 0) need = sub_fast_hex_encode(in, in_len, NULL, 0);
            else if (strcmp(fn, "fast_hex_decode") == 0) need = sub_fast_hex_decode(in, in_len, NULL, 0);
            else if (strcmp(fn, "fast_url_encode") == 0) need = sub_fast_url_encode(in, in_len, NULL, 0);
            else need = sub_fast_url_decode(in, in_len, NULL, 0);
            if (need < 0) {
                val_free(sv); val_free(ss);
                return NULL_VAL;
            }
            char *buf = malloc((size_t)need + 1);
            int64_t wrote = 0;
            if (need > 0) {
                if (strcmp(fn, "fast_base64_encode") == 0) wrote = sub_fast_base64_encode(in, in_len, (uint8_t *)buf, (size_t)need);
                else if (strcmp(fn, "fast_base64_decode") == 0) wrote = sub_fast_base64_decode(in, in_len, (uint8_t *)buf, (size_t)need);
                else if (strcmp(fn, "fast_hex_encode") == 0) wrote = sub_fast_hex_encode(in, in_len, (uint8_t *)buf, (size_t)need);
                else if (strcmp(fn, "fast_hex_decode") == 0) wrote = sub_fast_hex_decode(in, in_len, (uint8_t *)buf, (size_t)need);
                else if (strcmp(fn, "fast_url_encode") == 0) wrote = sub_fast_url_encode(in, in_len, (uint8_t *)buf, (size_t)need);
                else wrote = sub_fast_url_decode(in, in_len, (uint8_t *)buf, (size_t)need);
            }
            val_free(sv); val_free(ss);
            if (wrote < 0) { free(buf); return NULL_VAL; }
            buf[wrote] = '\0';
            SubVal res = {VAL_STRING, .sv = buf};
            return res;
        }

        if (fn && strcmp(fn, "json_valid") == 0 && node->child_count >= 1) {
            SubVal sv = eval(node->children[0], env);
            int ok = 0;
            if (sv.type == VAL_STRING && sv.sv) {
                ok = sub_fast_json_validate((const uint8_t *)sv.sv, strlen(sv.sv), NULL);
            }
            val_free(sv);
            return make_bool(ok != 0);
        }

        if (fn && strcmp(fn, "fast_http_parse") == 0 && node->child_count >= 1) {
            SubVal sv = eval(node->children[0], env);
            if (sv.type != VAL_STRING || !sv.sv) {
                val_free(sv);
                return NULL_VAL;
            }
            const uint8_t *raw = (const uint8_t *)sv.sv;
            size_t rlen = strlen(sv.sv);
            SubFastHttpHead head;
            SubFastHttpHeader hdrs[64];
            int st = sub_fast_http_parse_head(raw, rlen, &head, hdrs, 64);
            if (st != 1) {
                val_free(sv);
                return NULL_VAL;
            }
            SubVal obj = make_object_val();
            if (obj.obj) {
                char *m_s = strndup((const char *)(raw + head.method_off), head.method_len);
                char *p_s = strndup((const char *)(raw + head.path_off), head.path_len);
                char *q_s = head.query_len ? strndup((const char *)(raw + head.query_off), head.query_len) : strdup("");
                object_set(obj.obj, "method", (SubVal){VAL_STRING, .sv = m_s});
                object_set(obj.obj, "path", (SubVal){VAL_STRING, .sv = p_s});
                object_set(obj.obj, "query", (SubVal){VAL_STRING, .sv = q_s});
                object_set(obj.obj, "version_minor", make_int((long long)head.version_minor));
                object_set(obj.obj, "content_length", make_int((long long)head.content_length));
                object_set(obj.obj, "header_end", make_int((long long)head.header_end));
                SubVal hobj = make_object_val();
                uint32_t hlim = head.header_count < 64 ? head.header_count : 64;
                for (uint32_t hi = 0; hi < hlim; hi++) {
                    char *nk = strndup((const char *)(raw + hdrs[hi].name_off), hdrs[hi].name_len);
                    for (char *cp = nk; *cp; cp++) *cp = (char)tolower((unsigned char)*cp);
                    char *nv = strndup((const char *)(raw + hdrs[hi].value_off), hdrs[hi].value_len);
                    object_set(hobj.obj, nk, (SubVal){VAL_STRING, .sv = nv});
                    free(nk);
                }
                object_set(obj.obj, "headers", hobj);
            }
            val_free(sv);
            return obj;
        }

        if (fn && strcmp(fn, "regex_match") == 0 && node->child_count >= 2) {
            SubVal pv = eval(node->children[0], env);
            SubVal tv = eval(node->children[1], env);
            SubVal ps = val_to_str(pv), ts = val_to_str(tv);
            const char *p = ps.sv ? ps.sv : "";
            const char *t = ts.sv ? ts.sv : "";
            int r = sub_fast_regex_match((const uint8_t *)p, strlen(p),
                                         (const uint8_t *)t, strlen(t));
            val_free(pv); val_free(tv); val_free(ps); val_free(ts);
            if (r < 0) {
                runtime_error("regex_match: invalid regular expression pattern");
                return make_bool(0);
            }
            return make_bool(r != 0);
        }

        if (fn && strcmp(fn, "regex_find") == 0 && node->child_count >= 2) {
            SubVal pv = eval(node->children[0], env);
            SubVal tv = eval(node->children[1], env);
            SubVal ps = val_to_str(pv), ts = val_to_str(tv);
            const char *p = ps.sv ? ps.sv : "";
            const char *t = ts.sv ? ts.sv : "";
            size_t ms = 0, me = 0;
            int r = sub_fast_regex_find((const uint8_t *)p, strlen(p),
                                        (const uint8_t *)t, strlen(t), &ms, &me);
            SubVal res = NULL_VAL;
            if (r < 0) {
                val_free(pv); val_free(tv); val_free(ps); val_free(ts);
                runtime_error("regex_find: invalid regular expression pattern");
                return NULL_VAL;
            }
            if (r == 1) {
                res = make_object_val();
                if (res.obj) {
                    char *sub = strndup(t + ms, me - ms);
                    object_set(res.obj, "start", make_int((long long)ms));
                    object_set(res.obj, "end", make_int((long long)me));
                    object_set(res.obj, "match", (SubVal){VAL_STRING, .sv = sub});
                }
            }
            val_free(pv); val_free(tv); val_free(ps); val_free(ts);
            return res;
        }

        if (fn && (strcmp(fn, "vec_dot") == 0 || strcmp(fn, "vec_cosine") == 0) && node->child_count >= 2) {
            SubVal av = eval(node->children[0], env);
            SubVal bv = eval(node->children[1], env);
            double res = 0.0;
            if (av.type == VAL_ARRAY && av.arr && bv.type == VAL_ARRAY && bv.arr) {
                size_t n = (size_t)(av.arr->count < bv.arr->count ? av.arr->count : bv.arr->count);
                if (n > 0) {
                    double *da = malloc(n * sizeof(double));
                    double *db = malloc(n * sizeof(double));
                    for (size_t i = 0; i < n; i++) {
                        SubVal xa = av.arr->items[i], xb = bv.arr->items[i];
                        da[i] = (xa.type == VAL_FLOAT) ? xa.fv : (double)val_as_int(xa);
                        db[i] = (xb.type == VAL_FLOAT) ? xb.fv : (double)val_as_int(xb);
                    }
                    res = (strcmp(fn, "vec_dot") == 0)
                        ? sub_fast_vec_dot(da, db, n)
                        : sub_fast_vec_cosine(da, db, n);
                    free(da); free(db);
                }
            }
            val_free(av); val_free(bv);
            return make_float(res);
        }

        if (fn && strcmp(fn, "vec_norm") == 0 && node->child_count >= 1) {
            SubVal av = eval(node->children[0], env);
            double res = 0.0;
            if (av.type == VAL_ARRAY && av.arr && av.arr->count > 0) {
                size_t n = (size_t)av.arr->count;
                double *da = malloc(n * sizeof(double));
                for (size_t i = 0; i < n; i++) {
                    SubVal x = av.arr->items[i];
                    da[i] = (x.type == VAL_FLOAT) ? x.fv : (double)val_as_int(x);
                }
                res = sub_fast_vec_norm(da, n);
                free(da);
            }
            val_free(av);
            return make_float(res);
        }

        if (fn && strcmp(fn, "vec_softmax") == 0 && node->child_count >= 1) {
            SubVal av = eval(node->children[0], env);
            SubVal out = make_array_val();
            if (av.type == VAL_ARRAY && av.arr && av.arr->count > 0 && out.arr) {
                size_t n = (size_t)av.arr->count;
                double *src = malloc(n * sizeof(double));
                double *dst = malloc(n * sizeof(double));
                for (size_t i = 0; i < n; i++) {
                    SubVal x = av.arr->items[i];
                    src[i] = (x.type == VAL_FLOAT) ? x.fv : (double)val_as_int(x);
                }
                sub_fast_vec_softmax(src, dst, n);
                for (size_t i = 0; i < n; i++) array_push(out.arr, make_float(dst[i]));
                free(src); free(dst);
            }
            val_free(av);
            return out;
        }

        if (fn && strcmp(fn, "vec_stats") == 0 && node->child_count >= 1) {
            SubVal av = eval(node->children[0], env);
            SubFastVecStats st;
            memset(&st, 0, sizeof(st));
            if (av.type == VAL_ARRAY && av.arr && av.arr->count > 0) {
                size_t n = (size_t)av.arr->count;
                double *da = malloc(n * sizeof(double));
                for (size_t i = 0; i < n; i++) {
                    SubVal x = av.arr->items[i];
                    da[i] = (x.type == VAL_FLOAT) ? x.fv : (double)val_as_int(x);
                }
                sub_fast_vec_stats(da, n, &st);
                free(da);
            }
            val_free(av);
            SubVal obj = make_object_val();
            if (obj.obj) {
                object_set(obj.obj, "min", make_float(st.min));
                object_set(obj.obj, "max", make_float(st.max));
                object_set(obj.obj, "sum", make_float(st.sum));
                object_set(obj.obj, "mean", make_float(st.mean));
                object_set(obj.obj, "std", make_float(st.stddev));
                object_set(obj.obj, "count", make_int((long long)st.count));
            }
            return obj;
        }

        if (fn && strcmp(fn, "matmul") == 0 && node->child_count >= 2) {
            SubVal av = eval(node->children[0], env);
            SubVal bv = eval(node->children[1], env);
            SubVal out = make_array_val();
            if (av.type == VAL_ARRAY && av.arr && av.arr->count > 0 &&
                bv.type == VAL_ARRAY && bv.arr && bv.arr->count > 0 &&
                av.arr->items[0].type == VAL_ARRAY && av.arr->items[0].arr &&
                bv.arr->items[0].type == VAL_ARRAY && bv.arr->items[0].arr) {
                size_t m = (size_t)av.arr->count;
                size_t k = (size_t)av.arr->items[0].arr->count;
                size_t bk = (size_t)bv.arr->count;
                size_t n = (size_t)bv.arr->items[0].arr->count;
                if (k == bk && m > 0 && k > 0 && n > 0) {
                    double *fa = calloc(m * k, sizeof(double));
                    double *fb = calloc(k * n, sizeof(double));
                    double *fc = calloc(m * n, sizeof(double));
                    for (size_t i = 0; i < m; i++) {
                        SubVal row = av.arr->items[i];
                        if (row.type == VAL_ARRAY && row.arr) {
                            size_t lim = (size_t)row.arr->count < k ? (size_t)row.arr->count : k;
                            for (size_t j = 0; j < lim; j++) {
                                SubVal x = row.arr->items[j];
                                fa[i * k + j] = (x.type == VAL_FLOAT) ? x.fv : (double)val_as_int(x);
                            }
                        }
                    }
                    for (size_t i = 0; i < k; i++) {
                        SubVal row = bv.arr->items[i];
                        if (row.type == VAL_ARRAY && row.arr) {
                            size_t lim = (size_t)row.arr->count < n ? (size_t)row.arr->count : n;
                            for (size_t j = 0; j < lim; j++) {
                                SubVal x = row.arr->items[j];
                                fb[i * n + j] = (x.type == VAL_FLOAT) ? x.fv : (double)val_as_int(x);
                            }
                        }
                    }
                    sub_fast_matmul(fa, fb, fc, m, k, n);
                    for (size_t i = 0; i < m; i++) {
                        SubVal r = make_array_val();
                        for (size_t j = 0; j < n; j++) array_push(r.arr, make_float(fc[i * n + j]));
                        array_push(out.arr, r);
                    }
                    free(fa); free(fb); free(fc);
                }
            }
            val_free(av); val_free(bv);
            return out;
        }

        if (fn && strcmp(fn, "fast_sort") == 0) {
            if (node->child_count < 1) {
                runtime_error("fast_sort needs an array");
                return make_array_val();
            }
            SubVal av = eval(node->children[0], env);
            if (av.type != VAL_ARRAY || !av.arr) {
                val_free(av);
                runtime_error("fast_sort expects an array");
                return make_array_val();
            }
            int n = av.arr->count;
            SubVal out = make_array_val();
            if (n == 0 || !out.arr) {
                val_free(av);
                return out;
            }
            int all_int = 1, all_num = 1;
            for (int i = 0; i < n; i++) {
                ValType t = av.arr->items[i].type;
                if (t != VAL_INT) all_int = 0;
                if (t != VAL_INT && t != VAL_FLOAT) { all_num = 0; break; }
            }
            if (all_int) {
                int64_t *buf = malloc((size_t)n * sizeof(int64_t));
                if (buf) {
                    for (int i = 0; i < n; i++) buf[i] = (int64_t)av.arr->items[i].iv;
                    sub_fast_sort_i64(buf, (size_t)n);
                    for (int i = 0; i < n; i++) array_push(out.arr, make_int((long long)buf[i]));
                    free(buf);
                }
            } else if (all_num) {
                double *buf = malloc((size_t)n * sizeof(double));
                if (buf) {
                    for (int i = 0; i < n; i++) {
                        SubVal it = av.arr->items[i];
                        buf[i] = (it.type == VAL_FLOAT) ? it.fv : (double)it.iv;
                    }
                    sub_fast_sort_f64(buf, (size_t)n);
                    for (int i = 0; i < n; i++) array_push(out.arr, make_float(buf[i]));
                    free(buf);
                }
            } else {
                /* O(N log N) Rust/C11 string-key index sort */
                SubVal         *tmp_s   = malloc((size_t)n * sizeof(SubVal));
                const uint8_t **ptrs    = malloc((size_t)n * sizeof(const uint8_t *));
                size_t         *lens    = malloc((size_t)n * sizeof(size_t));
                size_t         *indices = malloc((size_t)n * sizeof(size_t));
                for (int i = 0; i < n; i++) {
                    tmp_s[i] = val_to_str(av.arr->items[i]);
                    const char *s = tmp_s[i].sv ? tmp_s[i].sv : "";
                    ptrs[i] = (const uint8_t *)s;
                    lens[i] = strlen(s);
                    indices[i] = (size_t)i;
                }
                sub_fast_sort_str_indices(ptrs, lens, (size_t)n, indices);
                for (int i = 0; i < n; i++) {
                    array_push(out.arr, val_copy(av.arr->items[indices[i]]));
                }
                for (int i = 0; i < n; i++) val_free(tmp_s[i]);
                free(tmp_s); free(ptrs); free(lens); free(indices);
            }
            val_free(av);
            return out;
        }

        if (fn && strcmp(fn, "ord") == 0) {
            if (node->child_count < 1) {
                runtime_error("ord needs a string");
                return NULL_VAL;
            }
            SubVal sv = eval(node->children[0], env);
            if (sv.type != VAL_STRING || !sv.sv || sv.sv[0] == '\0') {
                val_free(sv);
                runtime_error("ord expects a non-empty string");
                return NULL_VAL;
            }
            long long code = (long long)(unsigned char)sv.sv[0];
            val_free(sv);
            return make_int(code);
        }

        if (fn && strcmp(fn, "chr") == 0) {
            if (node->child_count < 1) {
                runtime_error("chr needs an integer byte value");
                return NULL_VAL;
            }
            SubVal cv = eval(node->children[0], env);
            long long code = val_as_int(cv);
            val_free(cv);
            if (code < 0 || code > 255) {
                runtime_error("chr(%lld) out of byte range [0, 255]", code);
                return NULL_VAL;
            }
            char buf[2] = {(char)(unsigned char)code, '\0'};
            return make_str(buf);
        }

        if (fn && (strcmp(fn, "object_keys") == 0 || strcmp(fn, "keys") == 0)) {
            if (node->child_count < 1) {
                runtime_error("%s needs an object", fn);
                return NULL_VAL;
            }
            SubVal ov = eval(node->children[0], env);
            SubVal result;
            if (ov.type != VAL_OBJECT || !ov.obj) {
                runtime_error("%s needs an object", fn);
                val_free(ov);
                return NULL_VAL;
            }
            result = make_array_val();
            for (int i = 0; i < ov.obj->count; i++)
                array_push(result.arr, make_str(ov.obj->keys[i]));
            val_free(ov);
            return result;
        }

        if (fn && strcmp(fn, "has_key") == 0) {
            if (node->child_count < 2) {
                runtime_error("has_key needs an object and a key");
                return NULL_VAL;
            }
            SubVal ov = eval(node->children[0], env);
            SubVal kv = eval(node->children[1], env);
            if (ov.type != VAL_OBJECT || !ov.obj) {
                val_free(ov);
                val_free(kv);
                runtime_error("has_key needs an object");
                return NULL_VAL;
            }
            SubVal ks = val_to_str(kv);
            val_free(kv);
            int found = object_has_key(ov.obj, ks.sv);
            val_free(ks);
            val_free(ov);
            return make_bool(found);
        }

        if (fn && strcmp(fn, "read_bytes") == 0) {
            if (node->child_count < 1) {
                runtime_error("read_bytes needs a path");
                return NULL_VAL;
            }
            SubVal pv = eval(node->children[0], env);
            const char *path = pv.type == VAL_STRING && pv.sv ? pv.sv : "";
            size_t len = 0;
            char *data = read_file_bytes(path, &len);
            val_free(pv);
            if (!data) return NULL_VAL;
            SubVal result = make_array_val();
            for (size_t i = 0; i < len; i++)
                array_push(result.arr, make_int((long long)(unsigned char)data[i]));
            free(data);
            return result;
        }

        if (fn && strcmp(fn, "write_bytes") == 0) {
            if (node->child_count < 2) {
                runtime_error("write_bytes needs a path and a byte array");
                return NULL_VAL;
            }
            SubVal pv = eval(node->children[0], env);
            SubVal av = eval(node->children[1], env);
            const char *path = pv.type == VAL_STRING && pv.sv ? pv.sv : "";
            if (av.type != VAL_ARRAY || !av.arr) {
                val_free(pv);
                val_free(av);
                runtime_error("write_bytes needs a byte array");
                return NULL_VAL;
            }
            size_t len = (size_t)av.arr->count;
            unsigned char *buf = len ? malloc(len) : NULL;
            if (len && !buf) {
                val_free(pv);
                val_free(av);
                runtime_error("write_bytes: out of memory");
                return NULL_VAL;
            }
            for (size_t i = 0; i < len; i++) {
                long long b = val_as_int(av.arr->items[i]);
                if (b < 0 || b > 255) {
                    free(buf);
                    val_free(pv);
                    val_free(av);
                    runtime_error("write_bytes: byte value %lld out of range [0, 255]", b);
                    return NULL_VAL;
                }
                buf[i] = (unsigned char)b;
            }
            FILE *f = fopen(path, "wb");
            if (!f) {
                free(buf);
                val_free(pv);
                val_free(av);
                runtime_error("write_bytes: cannot open '%s': %s", path, strerror(errno));
                return NULL_VAL;
            }
            size_t wrote = len ? fwrite(buf, 1, len, f) : 0;
            int failed = ferror(f);
            fclose(f);
            free(buf);
            val_free(pv);
            val_free(av);
            if (failed || wrote != len) {
                runtime_error("write_bytes: cannot write file");
                return NULL_VAL;
            }
            return make_int((long long)wrote);
        }

        if (fn && strcmp(fn, "chmod") == 0) {
            if (node->child_count < 2) {
                runtime_error("chmod needs a path and mode");
                return NULL_VAL;
            }
            SubVal pv = eval(node->children[0], env);
            SubVal mv = eval(node->children[1], env);
            const char *path = pv.type == VAL_STRING && pv.sv ? pv.sv : "";
            int mode = (int)val_as_int(mv);
            val_free(mv);
            if (chmod(path, mode) != 0) {
                runtime_error("chmod: cannot chmod '%s': %s", path, strerror(errno));
                val_free(pv);
                return NULL_VAL;
            }
            val_free(pv);
            return make_bool(1);
        }

        if (fn && strcmp(fn, "exit") == 0) {
            long long code = 0;
            if (node->child_count > 0) {
                SubVal cv = eval(node->children[0], env);
                code = val_as_int(cv);
                val_free(cv);
            }
            exit((int)code);
        }

        if (fn && strcmp(fn, "exec") == 0) {
            if (node->child_count < 1) runtime_error("exec needs a command");
            SubVal cv = eval(node->children[0], env);
            const char *command = cv.type == VAL_STRING && cv.sv ? cv.sv : "";
#ifdef _WIN32
            FILE *pipe = _popen(command, "r");
#else
            FILE *pipe = popen(command, "r");
#endif
            if (!pipe) {
                runtime_error("exec: cannot run command '%s': %s", command, strerror(errno));
                val_free(cv);
                return NULL_VAL;
            }
            val_free(cv);
            size_t cap = 4096, len = 0;
            char *out = malloc(cap);
            if (!out) runtime_error("exec: out of memory for command '%s'", command);
            char buf[1024];
            while (out && fgets(buf, sizeof(buf), pipe)) {
                size_t n = strlen(buf);
                if (n > SIZE_MAX - len - 1) {
                    free(out); out = NULL;
                    runtime_error("exec: output too large for command '%s'", command);
                    break;
                }
                while (len + n + 1 > cap) {
                    if (cap > SIZE_MAX / 2) { free(out); out = NULL; break; }
                    cap *= 2;
                    char *grown = realloc(out, cap);
                    if (!grown) { free(out); out = NULL; break; }
                    out = grown;
                }
                if (!out) break;
                memcpy(out + len, buf, n);
                len += n;
            }
#ifdef _WIN32
            int status = _pclose(pipe);
#else
            int status = pclose(pipe);
#endif
            if (!out) return NULL_VAL;
            out[len] = '\0';
            SubVal result = make_object_val();
            object_set(result.obj, "code", make_int(
#ifdef _WIN32
                status
#else
                WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status)
#endif
            ));
            object_set(result.obj, "out", (SubVal){VAL_STRING, {.sv = out}, NULL});
            return result;
        }

        if (fn && strcmp(fn, "exec_argv") == 0) {
            if (node->child_count < 1) {
                runtime_error("exec_argv needs an argv array");
                return NULL_VAL;
            }
            SubVal av = eval(node->children[0], env);
            if (av.type != VAL_ARRAY || !av.arr || av.arr->count < 1) {
                val_free(av);
                runtime_error("exec_argv requires a non-empty array of strings");
                return NULL_VAL;
            }
            SubVal res = sub_exec_argv(av.arr);
            val_free(av);
            return res;
        }

        /* net_fetch(url) -> response body (HTTP GET) */
        if (fn && strcmp(fn, "net_fetch") == 0) {
            if (node->child_count < 1)
                runtime_error("net_fetch needs a URL");
            SubVal uv = eval(node->children[0], env);
            const char *url = uv.type == VAL_STRING && uv.sv ? uv.sv : "";
            size_t blen = 0;
            char *body = net_http_request("GET", url, NULL, NULL, &blen);
            val_free(uv);
            if (!body) return NULL_VAL;
            SubVal r = {VAL_STRING, {.sv = body}, NULL};
            return r;
        }

        /* net_post(url, body) -> response body (HTTP POST) */
        if (fn && strcmp(fn, "net_post") == 0) {
            if (node->child_count < 2)
                runtime_error("net_post needs a URL and a body");
            SubVal uv = eval(node->children[0], env);
            SubVal bv = eval(node->children[1], env);
            const char *url = uv.type == VAL_STRING && uv.sv ? uv.sv : "";
            char *bstr = bv.type == VAL_STRING && bv.sv ? bv.sv : "";
            size_t blen = 0;
            char *resp = net_http_request("POST", url, bstr, NULL, &blen);
            val_free(uv);
            val_free(bv);
            if (!resp) return NULL_VAL;
            SubVal r = {VAL_STRING, {.sv = resp}, NULL};
            return r;
        }

        /* net_download(url, path) -> bytes written */
        if (fn && strcmp(fn, "net_download") == 0) {
            if (node->child_count < 2)
                runtime_error("net_download needs a URL and a file path");
            SubVal uv = eval(node->children[0], env);
            SubVal pv = eval(node->children[1], env);
            const char *url = uv.type == VAL_STRING && uv.sv ? uv.sv : "";
            const char *path = pv.type == VAL_STRING && pv.sv ? pv.sv : "";
            size_t blen = 0;
            char *body = net_http_request("GET", url, NULL, NULL, &blen);
            val_free(uv);
            if (!body) return NULL_VAL;
            FILE *f = fopen(path, "wb");
            if (!f) {
                free(body);
                runtime_error("net_download: cannot write '%s'", path);
                val_free(pv);
                return NULL_VAL;
            }
            size_t wrote = fwrite(body, 1, blen, f);
            fclose(f);
            free(body);
            val_free(pv);
            return make_int((long long)wrote);
        }

        /* ---- TCP Socket & HTTP Server Builtins ---- */

        if (fn && strcmp(fn, "tcp_listen") == 0) {
            if (node->child_count < 2) {
                runtime_error("tcp_listen needs (host, port)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            SubVal pv = eval(node->children[1], env);
            const char *host = (hv.type == VAL_STRING && hv.sv) ? hv.sv : "0.0.0.0";
            int port = (int)val_as_int(pv);
            long long fd = sub_tcp_listen(host, port);
            val_free(hv);
            val_free(pv);
            return make_int(fd);
        }

        if (fn && strcmp(fn, "tcp_accept") == 0) {
            if (node->child_count < 1) {
                runtime_error("tcp_accept needs (server_fd)");
                return NULL_VAL;
            }
            SubVal fv = eval(node->children[0], env);
            int sfd = (int)val_as_int(fv);
            val_free(fv);
            return make_int(sub_tcp_accept(sfd));
        }

        if (fn && strcmp(fn, "tcp_connect") == 0) {
            if (node->child_count < 2) {
                runtime_error("tcp_connect needs (host, port)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            SubVal pv = eval(node->children[1], env);
            const char *host = (hv.type == VAL_STRING && hv.sv) ? hv.sv : "127.0.0.1";
            int port = (int)val_as_int(pv);
            long long fd = sub_tcp_connect(host, port);
            val_free(hv);
            val_free(pv);
            return make_int(fd);
        }

        if (fn && strcmp(fn, "tcp_read") == 0) {
            if (node->child_count < 1) {
                runtime_error("tcp_read needs (fd [, max_bytes])");
                return NULL_VAL;
            }
            SubVal fv = eval(node->children[0], env);
            int fd = (int)val_as_int(fv);
            val_free(fv);
            long long max_bytes = 65536;
            if (node->child_count >= 2) {
                SubVal mv = eval(node->children[1], env);
                max_bytes = val_as_int(mv);
                val_free(mv);
            }
            size_t rlen = 0;
            char *buf = sub_tcp_read(fd, max_bytes, &rlen);
            if (!buf) return make_str("");
            SubVal r = {VAL_STRING, {.sv = buf}, NULL};
            return r;
        }

        if (fn && strcmp(fn, "tcp_write") == 0) {
            if (node->child_count < 2) {
                runtime_error("tcp_write needs (fd, data)");
                return NULL_VAL;
            }
            SubVal fv = eval(node->children[0], env);
            SubVal dv = eval(node->children[1], env);
            int fd = (int)val_as_int(fv);
            SubVal ds = (dv.type == VAL_STRING) ? dv : val_to_str(dv);
            if (dv.type != VAL_STRING) val_free(dv);
            const char *data = (ds.type == VAL_STRING && ds.sv) ? ds.sv : "";
            long long wrote = sub_tcp_write(fd, data, strlen(data));
            val_free(fv);
            val_free(ds);
            return make_int(wrote);
        }

        if (fn && strcmp(fn, "tcp_close") == 0) {
            if (node->child_count < 1) {
                runtime_error("tcp_close needs (fd)");
                return NULL_VAL;
            }
            SubVal fv = eval(node->children[0], env);
            int fd = (int)val_as_int(fv);
            val_free(fv);
            return make_bool(sub_tcp_close(fd));
        }

        if (fn && strcmp(fn, "tcp_peer") == 0) {
            if (node->child_count < 1) {
                runtime_error("tcp_peer needs (fd)");
                return NULL_VAL;
            }
            SubVal fv = eval(node->children[0], env);
            int fd = (int)val_as_int(fv);
            val_free(fv);
            char *p = sub_tcp_peer(fd);
            SubVal r = {VAL_STRING, {.sv = p ? p : strdup("")}, NULL};
            return r;
        }

        if (fn && strcmp(fn, "tcp_port") == 0) {
            if (node->child_count < 1) {
                runtime_error("tcp_port needs (fd)");
                return NULL_VAL;
            }
            SubVal fv = eval(node->children[0], env);
            int fd = (int)val_as_int(fv);
            val_free(fv);
            return make_int(sub_tcp_port(fd));
        }

        if (fn && strcmp(fn, "http_read_request") == 0) {
            if (node->child_count < 1) {
                runtime_error("http_read_request needs (fd)");
                return NULL_VAL;
            }
            SubVal fv = eval(node->children[0], env);
            int fd = (int)val_as_int(fv);
            val_free(fv);
            return sub_http_read_request(fd);
        }

        if (fn && strcmp(fn, "http_send_response") == 0) {
            if (node->child_count < 4) {
                runtime_error("http_send_response needs (fd, status, content_type, body)");
                return NULL_VAL;
            }
            SubVal fv = eval(node->children[0], env);
            SubVal sv = eval(node->children[1], env);
            SubVal cv = eval(node->children[2], env);
            SubVal bv = eval(node->children[3], env);
            int fd = (int)val_as_int(fv);
            int status = (int)val_as_int(sv);
            const char *ctype = (cv.type == VAL_STRING && cv.sv) ? cv.sv : "text/plain";
            const char *body = (bv.type == VAL_STRING && bv.sv) ? bv.sv : "";
            long long wrote = sub_http_send_response(fd, status, ctype, body);
            val_free(fv); val_free(sv); val_free(cv); val_free(bv);
            return make_int(wrote);
        }

        if (fn && strcmp(fn, "http_respond") == 0) {
            if (node->child_count < 4) {
                runtime_error("http_respond needs (fd, status, headers, body)");
                return NULL_VAL;
            }
            SubVal fv = eval(node->children[0], env);
            SubVal sv = eval(node->children[1], env);
            SubVal hv = eval(node->children[2], env);
            SubVal bv = eval(node->children[3], env);
            int fd = (int)val_as_int(fv);
            int status = (int)val_as_int(sv);
            const char *body = (bv.type == VAL_STRING && bv.sv) ? bv.sv : "";
            long long wrote = -1;
            if (hv.type == VAL_STRING) {
                wrote = sub_http_send_response(fd, status, hv.sv ? hv.sv : "text/plain", body);
            } else {
                wrote = sub_http_respond(fd, status, hv.type == VAL_OBJECT ? hv.obj : NULL, body);
            }
            val_free(fv); val_free(sv); val_free(hv); val_free(bv);
            return make_int(wrote);
        }

        /* ---- TLS 1.2 / 1.3 & HTTPS Builtins ---- */

        if (fn && strcmp(fn, "tls_available") == 0) {
            return make_bool(sub_tls_available() != 0);
        }

        if (fn && strcmp(fn, "tls_version") == 0) {
            return make_str(sub_tls_version());
        }

        if (fn && strcmp(fn, "tls_last_error") == 0) {
            return make_str(sub_tls_last_error());
        }

        if (fn && strcmp(fn, "tls_listen") == 0) {
            if (node->child_count < 4) {
                runtime_error("tls_listen needs (host, port, cert_path, key_path [, client_ca_path])");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            SubVal pv = eval(node->children[1], env);
            SubVal cv = eval(node->children[2], env);
            SubVal kv = eval(node->children[3], env);
            SubVal cav = (node->child_count > 4) ? eval(node->children[4], env) : NULL_VAL;
            const char *host = (hv.type == VAL_STRING && hv.sv) ? hv.sv : "0.0.0.0";
            int port = (int)val_as_int(pv);
            const char *cert_path = (cv.type == VAL_STRING && cv.sv) ? cv.sv : "";
            const char *key_path = (kv.type == VAL_STRING && kv.sv) ? kv.sv : "";
            const char *ca_path = (cav.type == VAL_STRING && cav.sv && cav.sv[0]) ? cav.sv : NULL;
            int h = sub_tls_listen(host, port, cert_path, key_path, ca_path);
            val_free(hv); val_free(pv); val_free(cv); val_free(kv); val_free(cav);
            return make_int(h);
        }

        if (fn && strcmp(fn, "tls_accept") == 0) {
            if (node->child_count < 1) {
                runtime_error("tls_accept needs (server_handle)");
                return NULL_VAL;
            }
            SubVal sv = eval(node->children[0], env);
            int h = sub_tls_accept((int)val_as_int(sv));
            val_free(sv);
            return make_int(h);
        }

        if (fn && strcmp(fn, "tls_connect") == 0) {
            if (node->child_count < 2) {
                runtime_error("tls_connect needs (host, port [, verify [, ca_path]])");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            SubVal pv = eval(node->children[1], env);
            SubVal vv = (node->child_count > 2) ? eval(node->children[2], env) : make_bool(1);
            SubVal cav = (node->child_count > 3) ? eval(node->children[3], env) : NULL_VAL;
            const char *host = (hv.type == VAL_STRING && hv.sv) ? hv.sv : "";
            int port = (int)val_as_int(pv);
            int verify = (vv.type == VAL_NULL) ? 1 : (is_truthy(vv) ? 1 : 0);
            const char *ca_path = (cav.type == VAL_STRING && cav.sv && cav.sv[0]) ? cav.sv : NULL;
            int h = sub_tls_connect(host, port, verify, ca_path);
            val_free(hv); val_free(pv); val_free(vv); val_free(cav);
            return make_int(h);
        }

        if (fn && strcmp(fn, "tls_read") == 0) {
            if (node->child_count < 1) {
                runtime_error("tls_read needs (handle [, max_bytes])");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            long long maxb = 65536;
            if (node->child_count > 1) {
                SubVal mv = eval(node->children[1], env);
                maxb = val_as_int(mv);
                val_free(mv);
            }
            int handle = (int)val_as_int(hv);
            val_free(hv);
            if (maxb <= 0) return make_str("");
            if (maxb > 16 * 1024 * 1024) maxb = 16 * 1024 * 1024;
            char *buf = malloc((size_t)maxb + 1);
            if (!buf) return make_str("");
            long long n = sub_tls_read(handle, buf, (size_t)maxb);
            if (n <= 0) {
                free(buf);
                return make_str("");
            }
            buf[n] = '\0';
            return (SubVal){VAL_STRING, {.sv = buf}, NULL};
        }

        if (fn && strcmp(fn, "tls_write") == 0) {
            if (node->child_count < 2) {
                runtime_error("tls_write needs (handle, data)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            SubVal dv = eval(node->children[1], env);
            int handle = (int)val_as_int(hv);
            long long wrote = -1;
            if (dv.type == VAL_STRING) {
                const char *s = dv.sv ? dv.sv : "";
                wrote = sub_tls_write(handle, s, strlen(s));
            } else {
                SubVal sv = val_to_str(dv);
                const char *s = sv.sv ? sv.sv : "";
                wrote = sub_tls_write(handle, s, strlen(s));
                val_free(sv);
            }
            val_free(hv); val_free(dv);
            return make_int(wrote);
        }

        if (fn && strcmp(fn, "tls_close") == 0) {
            if (node->child_count < 1) {
                runtime_error("tls_close needs (handle)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            int ok = sub_tls_close((int)val_as_int(hv));
            val_free(hv);
            return make_bool(ok != 0);
        }

        if (fn && strcmp(fn, "tls_port") == 0) {
            if (node->child_count < 1) {
                runtime_error("tls_port needs (handle)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            int port = sub_tls_port((int)val_as_int(hv));
            val_free(hv);
            return make_int(port);
        }

        if (fn && strcmp(fn, "tls_peer") == 0) {
            if (node->child_count < 1) {
                runtime_error("tls_peer needs (handle)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            char peer[128] = "";
            sub_tls_peer((int)val_as_int(hv), peer, sizeof(peer));
            val_free(hv);
            return make_str(peer);
        }

        if (fn && strcmp(fn, "tls_info") == 0) {
            if (node->child_count < 1) {
                runtime_error("tls_info needs (handle)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            int handle = (int)val_as_int(hv);
            val_free(hv);
            char proto[64] = "", cipher[128] = "", peer[128] = "";
            sub_tls_info(handle, proto, sizeof(proto), cipher, sizeof(cipher));
            sub_tls_peer(handle, peer, sizeof(peer));
            SubVal obj = make_object_val();
            object_set(obj.obj, "protocol", make_str(proto));
            object_set(obj.obj, "cipher", make_str(cipher));
            object_set(obj.obj, "peer", make_str(peer));
            return obj;
        }

        if (fn && strcmp(fn, "https_read_request") == 0) {
            if (node->child_count < 1) {
                runtime_error("https_read_request needs (handle)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            int handle = (int)val_as_int(hv);
            val_free(hv);
            return sub_https_read_request(handle);
        }

        if (fn && strcmp(fn, "https_send_response") == 0) {
            if (node->child_count < 4) {
                runtime_error("https_send_response needs (handle, status, content_type, body)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            SubVal sv = eval(node->children[1], env);
            SubVal cv = eval(node->children[2], env);
            SubVal bv = eval(node->children[3], env);
            int handle = (int)val_as_int(hv);
            int status = (int)val_as_int(sv);
            const char *ctype = (cv.type == VAL_STRING && cv.sv) ? cv.sv : "text/plain; charset=utf-8";
            const char *body = (bv.type == VAL_STRING && bv.sv) ? bv.sv : "";
            long long wrote = sub_https_send_response(handle, status, ctype, body);
            val_free(hv); val_free(sv); val_free(cv); val_free(bv);
            return make_int(wrote);
        }

        if (fn && strcmp(fn, "https_respond") == 0) {
            if (node->child_count < 4) {
                runtime_error("https_respond needs (handle, status, headers, body)");
                return NULL_VAL;
            }
            SubVal fv = eval(node->children[0], env);
            SubVal sv = eval(node->children[1], env);
            SubVal hv = eval(node->children[2], env);
            SubVal bv = eval(node->children[3], env);
            int handle = (int)val_as_int(fv);
            int status = (int)val_as_int(sv);
            const char *body = (bv.type == VAL_STRING && bv.sv) ? bv.sv : "";
            long long wrote = -1;
            if (hv.type == VAL_STRING) {
                wrote = sub_https_send_response(handle, status, hv.sv ? hv.sv : "text/plain", body);
            } else {
                wrote = sub_https_respond(handle, status, hv.type == VAL_OBJECT ? hv.obj : NULL, body);
            }
            val_free(fv); val_free(sv); val_free(hv); val_free(bv);
            return make_int(wrote);
        }

        if (fn && strcmp(fn, "https_request") == 0) {
            if (node->child_count < 2) {
                runtime_error("https_request needs (method, url [, headers [, body [, verify [, ca_path]]]])");
                return NULL_VAL;
            }
            SubVal mv = eval(node->children[0], env);
            SubVal uv = eval(node->children[1], env);
            SubVal hv = (node->child_count > 2) ? eval(node->children[2], env) : NULL_VAL;
            SubVal bv = (node->child_count > 3) ? eval(node->children[3], env) : NULL_VAL;
            SubVal vv = (node->child_count > 4) ? eval(node->children[4], env) : make_bool(1);
            SubVal cav = (node->child_count > 5) ? eval(node->children[5], env) : NULL_VAL;
            const char *method = (mv.type == VAL_STRING && mv.sv && mv.sv[0]) ? mv.sv : "GET";
            const char *url = (uv.type == VAL_STRING && uv.sv) ? uv.sv : "";
            SubObject *hdrs = (hv.type == VAL_OBJECT) ? hv.obj : NULL;
            const char *body = (bv.type == VAL_STRING && bv.sv) ? bv.sv : "";
            int verify = (vv.type == VAL_NULL) ? 1 : (is_truthy(vv) ? 1 : 0);
            const char *ca_path = (cav.type == VAL_STRING && cav.sv && cav.sv[0]) ? cav.sv : NULL;
            SubVal res = sub_https_request(method, url, hdrs, body, verify, ca_path);
            val_free(mv); val_free(uv); val_free(hv); val_free(bv); val_free(vv); val_free(cav);
            return res;
        }

        if (fn && strcmp(fn, "https_download") == 0) {
            if (node->child_count < 2) {
                runtime_error("https_download needs (url, dest_path [, headers [, verify [, ca_path]]])");
                return NULL_VAL;
            }
            SubVal uv = eval(node->children[0], env);
            SubVal dv = eval(node->children[1], env);
            SubVal hv = (node->child_count > 2) ? eval(node->children[2], env) : NULL_VAL;
            SubVal vv = (node->child_count > 3) ? eval(node->children[3], env) : make_bool(1);
            SubVal cav = (node->child_count > 4) ? eval(node->children[4], env) : NULL_VAL;
            const char *url = (uv.type == VAL_STRING && uv.sv) ? uv.sv : "";
            const char *dest = (dv.type == VAL_STRING && dv.sv) ? dv.sv : "";
            SubObject *hdrs = (hv.type == VAL_OBJECT) ? hv.obj : NULL;
            int verify = (vv.type == VAL_NULL) ? 1 : (is_truthy(vv) ? 1 : 0);
            const char *ca_path = (cav.type == VAL_STRING && cav.sv && cav.sv[0]) ? cav.sv : NULL;
            SubVal res = sub_https_download(url, dest, hdrs, verify, ca_path);
            val_free(uv); val_free(dv); val_free(hv); val_free(vv); val_free(cav);
            return res;
        }

        /* ---- Database Builtins (SQLite3 + PostgreSQL Wire v3.0) ---- */

        if (fn && strcmp(fn, "db_sqlite_available") == 0) {
            return make_bool(sub_db_sqlite_available() != 0);
        }

        if (fn && strcmp(fn, "db_sqlite_version") == 0) {
            return make_str(sub_db_sqlite_version());
        }

        if (fn && strcmp(fn, "db_last_error") == 0) {
            return make_str(sub_db_last_error());
        }

        if (fn && strcmp(fn, "db_open") == 0) {
            SubVal uv = (node->child_count > 0) ? eval(node->children[0], env) : make_str(":memory:");
            const char *u = (uv.type == VAL_STRING && uv.sv) ? uv.sv : ":memory:";
            int h = sub_db_open(u);
            val_free(uv);
            return make_int(h);
        }

        if (fn && strcmp(fn, "sqlite_open") == 0) {
            SubVal pv = (node->child_count > 0) ? eval(node->children[0], env) : make_str(":memory:");
            const char *p = (pv.type == VAL_STRING && pv.sv) ? pv.sv : ":memory:";
            int h = sub_db_sqlite_open(p);
            val_free(pv);
            return make_int(h);
        }

        if (fn && strcmp(fn, "pg_connect") == 0) {
            if (node->child_count < 1) {
                runtime_error("pg_connect needs (conn_str)");
                return NULL_VAL;
            }
            SubVal cv = eval(node->children[0], env);
            const char *cs = (cv.type == VAL_STRING && cv.sv) ? cv.sv : "";
            int h = sub_db_pg_connect(cs);
            val_free(cv);
            return make_int(h);
        }

        if (fn && strcmp(fn, "db_close") == 0) {
            if (node->child_count < 1) {
                runtime_error("db_close needs (handle)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            int ok = sub_db_close((int)val_as_int(hv));
            val_free(hv);
            return make_bool(ok != 0);
        }

        if (fn && strcmp(fn, "db_driver") == 0) {
            if (node->child_count < 1) {
                runtime_error("db_driver needs (handle)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            const char *drv = sub_db_driver((int)val_as_int(hv));
            val_free(hv);
            return make_str(drv);
        }

        if (fn && (strcmp(fn, "db_exec") == 0 || strcmp(fn, "db_query") == 0)) {
            int is_query = (strcmp(fn, "db_query") == 0);
            if (node->child_count < 2) {
                runtime_error("%s needs (handle, sql [, params])", fn);
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            SubVal sv = eval(node->children[1], env);
            SubVal pv = (node->child_count > 2) ? eval(node->children[2], env) : NULL_VAL;
            int handle = (int)val_as_int(hv);
            const char *sql = (sv.type == VAL_STRING && sv.sv) ? sv.sv : "";

            SubDbVal *db_params = NULL;
            SubVal *tmp_strs = NULL;
            int pcount = 0;
            if (pv.type == VAL_ARRAY && pv.arr && pv.arr->count > 0) {
                pcount = pv.arr->count;
                db_params = (SubDbVal *)calloc((size_t)pcount, sizeof(SubDbVal));
                tmp_strs = (SubVal *)calloc((size_t)pcount, sizeof(SubVal));
                for (int i = 0; i < pcount; i++) {
                    SubVal item = pv.arr->items[i];
                    if (item.type == VAL_NULL) {
                        db_params[i].kind = SUB_DB_NULL;
                    } else if (item.type == VAL_INT) {
                        db_params[i].kind = SUB_DB_INT;
                        db_params[i].iv = item.iv;
                    } else if (item.type == VAL_FLOAT) {
                        db_params[i].kind = SUB_DB_FLOAT;
                        db_params[i].fv = item.fv;
                    } else if (item.type == VAL_BOOL) {
                        db_params[i].kind = SUB_DB_BOOL;
                        db_params[i].bv = item.bv ? 1 : 0;
                    } else if (item.type == VAL_STRING) {
                        db_params[i].kind = SUB_DB_STRING;
                        db_params[i].sv = item.sv ? item.sv : (char *)"";
                    } else {
                        tmp_strs[i] = val_to_str(item);
                        db_params[i].kind = SUB_DB_STRING;
                        db_params[i].sv = tmp_strs[i].sv ? tmp_strs[i].sv : (char *)"";
                    }
                }
            }

            SubVal result = NULL_VAL;
            if (is_query) {
                SubDbResult *res = sub_db_query(handle, sql, db_params, pcount);
                if (res) {
                    result = make_array_val();
                    for (int r = 0; r < res->row_count; r++) {
                        SubVal row = make_object_val();
                        for (int c = 0; c < res->col_count; c++) {
                            const char *cname = res->col_names[c] ? res->col_names[c] : "";
                            SubDbVal v = res->rows[r][c];
                            if (v.kind == SUB_DB_NULL) object_set(row.obj, cname, NULL_VAL);
                            else if (v.kind == SUB_DB_INT) object_set(row.obj, cname, make_int(v.iv));
                            else if (v.kind == SUB_DB_FLOAT) object_set(row.obj, cname, make_float(v.fv));
                            else if (v.kind == SUB_DB_BOOL) object_set(row.obj, cname, make_bool(v.bv));
                            else object_set(row.obj, cname, make_str(v.sv ? v.sv : ""));
                        }
                        array_push(result.arr, row);
                    }
                    sub_db_result_free(res);
                }
            } else {
                SubDbExecInfo info;
                sub_db_exec(handle, sql, db_params, pcount, &info);
                result = make_object_val();
                object_set(result.obj, "ok", make_bool(info.ok));
                object_set(result.obj, "rows_affected", make_int(info.rows_affected));
                object_set(result.obj, "last_insert_id", make_int(info.last_insert_id));
                object_set(result.obj, "error", make_str(info.error));
            }

            if (tmp_strs) {
                for (int i = 0; i < pcount; i++) val_free(tmp_strs[i]);
                free(tmp_strs);
            }
            free(db_params);
            val_free(hv); val_free(sv); val_free(pv);
            return result;
        }

        if (fn && strcmp(fn, "db_begin") == 0) {
            if (node->child_count < 1) {
                runtime_error("db_begin needs (handle)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            int ok = sub_db_begin((int)val_as_int(hv));
            val_free(hv);
            return make_bool(ok != 0);
        }

        if (fn && strcmp(fn, "db_commit") == 0) {
            if (node->child_count < 1) {
                runtime_error("db_commit needs (handle)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            int ok = sub_db_commit((int)val_as_int(hv));
            val_free(hv);
            return make_bool(ok != 0);
        }

        if (fn && strcmp(fn, "db_rollback") == 0) {
            if (node->child_count < 1) {
                runtime_error("db_rollback needs (handle)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            int ok = sub_db_rollback((int)val_as_int(hv));
            val_free(hv);
            return make_bool(ok != 0);
        }

        if (fn && strcmp(fn, "time_ms") == 0) {
            return make_int(sub_time_ms());
        }

        if (fn && strcmp(fn, "sleep_ms") == 0) {
            long long ms = 0;
            if (node->child_count > 0) {
                SubVal mv = eval(node->children[0], env);
                ms = val_as_int(mv);
                val_free(mv);
            }
            sub_sleep_ms(ms);
            return NULL_VAL;
        }

        /* ---- FFI Builtins ---- */

        if (fn && strcmp(fn, "ffi_open") == 0) {
            const char *path = NULL;
            SubVal pv = NULL_VAL;
            if (node->child_count > 0) {
                pv = eval(node->children[0], env);
                if (pv.type == VAL_STRING && pv.sv && pv.sv[0] != '\0')
                    path = pv.sv;
            }
            long long h = sub_ffi_open(path);
            val_free(pv);
            return make_int(h);
        }

        if (fn && strcmp(fn, "ffi_sym") == 0) {
            if (node->child_count < 2) {
                runtime_error("ffi_sym needs (lib, name)");
                return NULL_VAL;
            }
            SubVal lv = eval(node->children[0], env);
            SubVal nv = eval(node->children[1], env);
            long long lib_id = val_as_int(lv);
            const char *name = (nv.type == VAL_STRING && nv.sv) ? nv.sv : "";
            long long sym = sub_ffi_sym(lib_id, name);
            val_free(lv);
            val_free(nv);
            return make_int(sym);
        }

        if (fn && strcmp(fn, "ffi_close") == 0) {
            if (node->child_count < 1) {
                runtime_error("ffi_close needs (lib)");
                return NULL_VAL;
            }
            SubVal lv = eval(node->children[0], env);
            long long lib_id = val_as_int(lv);
            val_free(lv);
            return make_bool(sub_ffi_close(lib_id));
        }

        if (fn && strcmp(fn, "ffi_error") == 0) {
            return make_str(sub_ffi_last_error());
        }

        if (fn && (strcmp(fn, "ffi_call_int") == 0 ||
                   strcmp(fn, "ffi_call_float") == 0 ||
                   strcmp(fn, "ffi_call_str") == 0 ||
                   strcmp(fn, "ffi_call_void") == 0 ||
                   strcmp(fn, "ffi_call") == 0)) {
            int is_generic = (strcmp(fn, "ffi_call") == 0);
            int min_args = is_generic ? 2 : 1;
            if (node->child_count < min_args) {
                runtime_error("%s: missing arguments", fn);
                return NULL_VAL;
            }
            SubVal sv = eval(node->children[0], env);
            long long sym_id = val_as_int(sv);
            val_free(sv);

            DataType rtype = TYPE_INT;
            int args_idx = 1;
            if (is_generic) {
                SubVal rtv = eval(node->children[1], env);
                const char *rts = (rtv.type == VAL_STRING && rtv.sv) ? rtv.sv : "int";
                if (strcmp(rts, "float") == 0 || strcmp(rts, "double") == 0) rtype = TYPE_FLOAT;
                else if (strcmp(rts, "string") == 0 || strcmp(rts, "str") == 0) rtype = TYPE_STRING;
                else if (strcmp(rts, "bool") == 0) rtype = TYPE_BOOL;
                else if (strcmp(rts, "void") == 0) rtype = TYPE_VOID;
                else rtype = TYPE_INT;
                val_free(rtv);
                args_idx = 2;
            } else if (strcmp(fn, "ffi_call_float") == 0) rtype = TYPE_FLOAT;
            else if (strcmp(fn, "ffi_call_str") == 0) rtype = TYPE_STRING;
            else if (strcmp(fn, "ffi_call_void") == 0) rtype = TYPE_VOID;

            SubVal av = NULL_VAL;
            SubVal *call_args = NULL;
            int call_argc = 0;
            if (node->child_count > args_idx) {
                av = eval(node->children[args_idx], env);
                if (av.type == VAL_ARRAY && av.arr) {
                    call_args = av.arr->items;
                    call_argc = av.arr->count;
                } else {
                    runtime_error("%s: arguments must be passed as an array", fn);
                    val_free(av);
                    return NULL_VAL;
                }
            }
            SubVal res = sub_ffi_call_id(sym_id, rtype, call_args, call_argc);
            val_free(av);
            return res;
        }

        if (fn && strcmp(fn, "ffi_alloc") == 0) {
            long long sz = 0;
            if (node->child_count > 0) {
                SubVal sv = eval(node->children[0], env);
                sz = val_as_int(sv);
                val_free(sv);
            }
            if (sz <= 0) return make_int(0);
            void *p = calloc(1, (size_t)sz);
            return make_int((long long)(intptr_t)p);
        }

        if (fn && strcmp(fn, "ffi_free") == 0) {
            if (node->child_count > 0) {
                SubVal pv = eval(node->children[0], env);
                long long ptr = val_as_int(pv);
                val_free(pv);
                if (ptr != 0) free((void *)(intptr_t)ptr);
            }
            return NULL_VAL;
        }

        if (fn && strcmp(fn, "ffi_read_str") == 0) {
            if (node->child_count < 1) {
                runtime_error("ffi_read_str needs (ptr)");
                return NULL_VAL;
            }
            SubVal pv = eval(node->children[0], env);
            long long ptr = val_as_int(pv);
            val_free(pv);
            if (ptr == 0) return make_str("");
            return make_str((const char *)(intptr_t)ptr);
        }

        if (fn && strcmp(fn, "ffi_write_bytes") == 0) {
            if (node->child_count < 2) {
                runtime_error("ffi_write_bytes needs (ptr, data)");
                return NULL_VAL;
            }
            SubVal pv = eval(node->children[0], env);
            SubVal dv = eval(node->children[1], env);
            long long ptr = val_as_int(pv);
            val_free(pv);
            if (ptr == 0) {
                val_free(dv);
                return make_int(0);
            }
            unsigned char *dst = (unsigned char *)(intptr_t)ptr;
            long long wrote = 0;
            if (dv.type == VAL_STRING) {
                const char *s = dv.sv ? dv.sv : "";
                size_t len = strlen(s);
                memcpy(dst, s, len + 1);
                wrote = (long long)len;
            } else if (dv.type == VAL_ARRAY && dv.arr) {
                for (int i = 0; i < dv.arr->count; i++) {
                    dst[i] = (unsigned char)(val_as_int(dv.arr->items[i]) & 0xFF);
                }
                wrote = dv.arr->count;
            }
            val_free(dv);
            return make_int(wrote);
        }

        /* ---- Reversible & Self-Explaining State Builtins ---- */

        if (fn && strcmp(fn, "snapshot") == 0) {
            if (node->child_count < 1) {
                runtime_error("snapshot needs a value");
                return NULL_VAL;
            }
            SubVal v = eval(node->children[0], env);
            SubVal snap = snapshot_val(v);
            val_free(v);
            return snap;
        }

        if (fn && strcmp(fn, "restore") == 0) {
            if (node->child_count < 2) {
                runtime_error("restore needs a target and a snapshot");
                return NULL_VAL;
            }
            SubVal target = eval(node->children[0], env);
            SubVal snap   = eval(node->children[1], env);
            restore_in_place(target, snap, 0);
            val_free(snap);
            return target;
        }

        if (fn && strcmp(fn, "diff") == 0) {
            if (node->child_count < 2) {
                runtime_error("diff needs two values (before, after)");
                return NULL_VAL;
            }
            SubVal before = eval(node->children[0], env);
            SubVal after  = eval(node->children[1], env);
            SubVal res    = diff_values(before, after);
            val_free(before);
            val_free(after);
            return res;
        }

        if (fn && strcmp(fn, "fingerprint") == 0) {
            if (node->child_count < 1) {
                runtime_error("fingerprint needs a value");
                return NULL_VAL;
            }
            SubVal v   = eval(node->children[0], env);
            SubVal hex = fingerprint_val(v);
            val_free(v);
            return hex;
        }

        if (fn && strcmp(fn, "guard") == 0) {
            if (node->child_count < 3) {
                runtime_error("guard needs (obj, key, rule_or_fn)");
                return NULL_VAL;
            }
            SubVal ov   = eval(node->children[0], env);
            SubVal kv   = eval(node->children[1], env);
            SubVal rule = eval(node->children[2], env);
            if (ov.type != VAL_OBJECT || !ov.obj) {
                val_free(ov); val_free(kv); val_free(rule);
                runtime_error("guard() first argument must be an object");
                return NULL_VAL;
            }
            SubVal ks = val_to_str(kv);
            val_free(kv);
            Env *prev_env = g_active_env;
            g_active_env = env;
            guard_attach(ov.obj, ks.sv ? ks.sv : "", rule);
            g_active_env = prev_env;
            val_free(ks);
            val_free(rule);
            return ov;
        }

        if (fn && strcmp(fn, "guards") == 0) {
            if (node->child_count < 1) {
                runtime_error("guards needs an object");
                return NULL_VAL;
            }
            SubVal ov = eval(node->children[0], env);
            if (ov.type != VAL_OBJECT || !ov.obj) {
                val_free(ov);
                runtime_error("guards() requires an object");
                return NULL_VAL;
            }
            SubVal arr = make_array_val();
            for (SubGuard *g = ov.obj->guards; g; g = g->next) {
                int dup = 0;
                for (int i = 0; i < arr.arr->count; i++) {
                    if (arr.arr->items[i].type == VAL_STRING &&
                        strcmp(arr.arr->items[i].sv, g->key) == 0) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup) array_push(arr.arr, make_str(g->key));
            }
            val_free(ov);
            return arr;
        }

        if (fn && strcmp(fn, "freeze") == 0) {
            if (node->child_count < 1) {
                runtime_error("freeze needs a value");
                return NULL_VAL;
            }
            SubVal v = eval(node->children[0], env);
            SubVal res = freeze_val(v);
            val_free(v);
            return res;
        }

        if (fn && strcmp(fn, "is_frozen") == 0) {
            if (node->child_count < 1) {
                runtime_error("is_frozen needs a value");
                return NULL_VAL;
            }
            SubVal v = eval(node->children[0], env);
            int f = is_frozen_val(v);
            val_free(v);
            return make_bool(f);
        }

        if (fn && strcmp(fn, "timeline") == 0) {
            if (node->child_count < 1) {
                runtime_error("timeline needs an object");
                return NULL_VAL;
            }
            SubVal ov = eval(node->children[0], env);
            if (ov.type != VAL_OBJECT || !ov.obj) {
                val_free(ov);
                runtime_error("timeline() requires an object");
                return NULL_VAL;
            }
            timeline_enable(ov.obj);
            return ov;
        }

        if (fn && strcmp(fn, "undo") == 0) {
            if (node->child_count < 1) {
                runtime_error("undo needs an object");
                return NULL_VAL;
            }
            SubVal ov = eval(node->children[0], env);
            if (ov.type != VAL_OBJECT || !ov.obj) {
                val_free(ov);
                runtime_error("undo() requires an object");
                return NULL_VAL;
            }
            int ok = timeline_undo(ov.obj);
            val_free(ov);
            return make_bool(ok);
        }

        if (fn && strcmp(fn, "redo") == 0) {
            if (node->child_count < 1) {
                runtime_error("redo needs an object");
                return NULL_VAL;
            }
            SubVal ov = eval(node->children[0], env);
            if (ov.type != VAL_OBJECT || !ov.obj) {
                val_free(ov);
                runtime_error("redo() requires an object");
                return NULL_VAL;
            }
            int ok = timeline_redo(ov.obj);
            val_free(ov);
            return make_bool(ok);
        }

        if (fn && strcmp(fn, "history") == 0) {
            if (node->child_count < 1) {
                runtime_error("history needs an object");
                return NULL_VAL;
            }
            SubVal ov = eval(node->children[0], env);
            if (ov.type != VAL_OBJECT || !ov.obj) {
                val_free(ov);
                runtime_error("history() requires an object");
                return NULL_VAL;
            }
            SubVal res = timeline_history_val(ov.obj);
            val_free(ov);
            return res;
        }

        /* ---- Universal Polyglot Bridge Builtins ---- */

        if (fn && strcmp(fn, "foreign_import") == 0) {
            if (node->child_count < 2) {
                runtime_error("foreign_import needs (lang, spec)");
                return NULL_VAL;
            }
            SubVal lv = eval(node->children[0], env);
            SubVal sv = eval(node->children[1], env);
            SubVal ls = val_to_str(lv);
            SubVal ss = val_to_str(sv);
            val_free(lv);
            val_free(sv);
            SubVal res = foreign_import(ls.sv ? ls.sv : "", ss.sv ? ss.sv : "");
            val_free(ls);
            val_free(ss);
            return res;
        }

        if (fn && strcmp(fn, "foreign_install") == 0) {
            if (node->child_count < 2) {
                runtime_error("foreign_install needs (lang, package[, global])");
                return NULL_VAL;
            }
            SubVal lv = eval(node->children[0], env);
            SubVal pv = eval(node->children[1], env);
            int is_global = 0;
            if (node->child_count >= 3) {
                SubVal gv = eval(node->children[2], env);
                is_global = is_truthy(gv);
                val_free(gv);
            }
            SubVal ls = val_to_str(lv);
            SubVal ps = val_to_str(pv);
            val_free(lv);
            val_free(pv);
            int ok = foreign_install_pkg_ex(ls.sv ? ls.sv : "", ps.sv ? ps.sv : "", is_global);
            val_free(ls);
            val_free(ps);
            return make_bool(ok);
        }

        if (fn && strcmp(fn, "foreign_eval") == 0) {
            if (node->child_count < 2) {
                runtime_error("foreign_eval needs (lang, code)");
                return NULL_VAL;
            }
            SubVal lv = eval(node->children[0], env);
            SubVal cv = eval(node->children[1], env);
            SubVal ls = val_to_str(lv);
            SubVal cs = val_to_str(cv);
            val_free(lv);
            val_free(cv);
            SubVal res = foreign_eval_code(ls.sv ? ls.sv : "", cs.sv ? cs.sv : "");
            val_free(ls);
            val_free(cs);
            return res;
        }

        if (fn && strcmp(fn, "foreign_call") == 0) {
            if (node->child_count < 1) {
                runtime_error("foreign_call needs (handle[, args_array])");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            if (hv.type != VAL_FOREIGN || !hv.foreign) {
                val_free(hv);
                raise_state_error("foreign_call: first argument must be a foreign handle");
                return NULL_VAL;
            }
            SubVal res = NULL_VAL;
            if (node->child_count >= 2) {
                SubVal av = eval(node->children[1], env);
                if (av.type == VAL_ARRAY && av.arr) {
                    res = foreign_call_direct(hv.foreign, av.arr->items, av.arr->count);
                } else {
                    res = foreign_call_direct(hv.foreign, &av, 1);
                }
                val_free(av);
            } else {
                res = foreign_call_direct(hv.foreign, NULL, 0);
            }
            val_free(hv);
            return res;
        }

        if (fn && strcmp(fn, "foreign_new") == 0) {
            if (node->child_count < 1) {
                runtime_error("foreign_new needs (constructor_handle, ...args)");
                return NULL_VAL;
            }
            SubVal hv = eval(node->children[0], env);
            if (hv.type != VAL_FOREIGN || !hv.foreign) {
                val_free(hv);
                raise_state_error("foreign_new: first argument must be a foreign constructor handle");
                return NULL_VAL;
            }
            int argc = node->child_count - 1;
            SubVal *argv = argc > 0 ? malloc((size_t)argc * sizeof(SubVal)) : NULL;
            int evaluated = 0;
            for (int i = 0; i < argc; i++) {
                argv[i] = eval(node->children[i + 1], env);
                evaluated++;
                if (g_runtime_aborted || g_exception_thrown) break;
            }
            SubVal res = NULL_VAL;
            if (!g_runtime_aborted && !g_exception_thrown) {
                res = foreign_new_instance(hv.foreign, argv, argc);
            }
            for (int i = 0; i < evaluated; i++) val_free(argv[i]);
            free(argv);
            val_free(hv);
            return res;
        }

        if (fn && strcmp(fn, "foreign_bind") == 0) {
            if (node->child_count < 4) {
                runtime_error("foreign_bind needs (lib, symbol, ret_type, arg_types_array)");
                return NULL_VAL;
            }
            SubVal lv  = eval(node->children[0], env);
            SubVal sv  = eval(node->children[1], env);
            SubVal rtv = eval(node->children[2], env);
            SubVal atv = eval(node->children[3], env);
            if (lv.type != VAL_FOREIGN || !lv.foreign) {
                val_free(lv); val_free(sv); val_free(rtv); val_free(atv);
                raise_state_error("foreign_bind: first argument must be a native library handle");
                return make_bool(0);
            }
            SubVal ss  = val_to_str(sv);
            SubVal rts = val_to_str(rtv);
            val_free(sv); val_free(rtv);
            const char *arg_ts[6] = {NULL};
            int argc = 0;
            if (atv.type == VAL_ARRAY && atv.arr) {
                argc = atv.arr->count;
                if (argc > 6) argc = 6;
                for (int i = 0; i < argc; i++) {
                    arg_ts[i] = (atv.arr->items[i].type == VAL_STRING && atv.arr->items[i].sv)
                                ? atv.arr->items[i].sv : "i64";
                }
            }
            int ok = foreign_bind_c(lv.foreign, ss.sv ? ss.sv : "",
                                    rts.sv ? rts.sv : "void", arg_ts, argc);
            val_free(ss); val_free(rts); val_free(atv); val_free(lv);
            return make_bool(ok);
        }

        if (fn && strcmp(fn, "foreign_call_c") == 0) {
            if (node->child_count < 5) {
                runtime_error("foreign_call_c needs (lib, symbol, ret_type, arg_types, args)");
                return NULL_VAL;
            }
            SubVal lv   = eval(node->children[0], env);
            SubVal sv   = eval(node->children[1], env);
            SubVal rtv  = eval(node->children[2], env);
            SubVal atv  = eval(node->children[3], env);
            SubVal argv = eval(node->children[4], env);
            if (lv.type != VAL_FOREIGN || !lv.foreign) {
                val_free(lv); val_free(sv); val_free(rtv); val_free(atv); val_free(argv);
                raise_state_error("foreign_call_c: first argument must be a native library handle");
                return NULL_VAL;
            }
            SubVal ss  = val_to_str(sv);
            SubVal rts = val_to_str(rtv);
            val_free(sv); val_free(rtv);
            const char *arg_ts[6] = {NULL};
            int argc = 0;
            if (atv.type == VAL_ARRAY && atv.arr) {
                argc = atv.arr->count;
                if (argc > 6) argc = 6;
                for (int i = 0; i < argc; i++) {
                    arg_ts[i] = (atv.arr->items[i].type == VAL_STRING && atv.arr->items[i].sv)
                                ? atv.arr->items[i].sv : "i64";
                }
            }
            SubVal *args_ptr = (argv.type == VAL_ARRAY && argv.arr) ? argv.arr->items : NULL;
            int args_n = (argv.type == VAL_ARRAY && argv.arr) ? argv.arr->count : 0;
            if (args_n < argc) argc = args_n;
            SubVal res = foreign_call_c_oneshot(lv.foreign, ss.sv ? ss.sv : "",
                                                rts.sv ? rts.sv : "void",
                                                arg_ts, args_ptr, argc);
            val_free(ss); val_free(rts); val_free(atv); val_free(argv); val_free(lv);
            return res;
        }

        if (fn && strcmp(fn, "foreign_rust_crate") == 0) {
            if (node->child_count < 3) {
                runtime_error("foreign_rust_crate needs (name, deps_obj, rust_src)");
                return NULL_VAL;
            }
            SubVal nv = eval(node->children[0], env);
            SubVal dv = eval(node->children[1], env);
            SubVal sv = eval(node->children[2], env);
            SubVal ns = val_to_str(nv);
            SubVal ss = val_to_str(sv);
            val_free(nv); val_free(sv);
            SubVal res = foreign_build_rust_crate(ns.sv ? ns.sv : "sub_crate",
                                                  dv, ss.sv ? ss.sv : "");
            val_free(ns); val_free(dv); val_free(ss);
            return res;
        }

        if (fn && strcmp(fn, "foreign_type") == 0) {
            if (node->child_count < 1) {
                runtime_error("foreign_type needs a value");
                return make_str("");
            }
            SubVal v = eval(node->children[0], env);
            SubVal res = (v.type == VAL_FOREIGN && v.foreign && v.foreign->type_desc)
                       ? make_str(v.foreign->type_desc)
                       : make_str(type_name(v.type));
            val_free(v);
            return res;
        }

        if (fn && strcmp(fn, "kw") == 0) {
            if (node->child_count < 1) {
                runtime_error("kw needs an object");
                return NULL_VAL;
            }
            SubVal ov = eval(node->children[0], env);
            SubVal res = foreign_make_kwargs(ov);
            val_free(ov);
            return res;
        }

        /* ==== User-defined function or callable foreign handle ==== */
        if (fn) {
            SubVal fv = env_get_node(node, env, fn);
            if (fv.type == VAL_FOREIGN && fv.foreign) {
                return eval_foreign_direct_args(fv.foreign, node, 0, env);
            }
            if (fv.type == VAL_FUNC && fv.fn) {
                ASTNode *fn_decl = fv.fn;
                if (fn_decl->body == NULL) {
                    void *ffi_ptr = sub_ffi_lookup_decl(fn_decl);
                    if (ffi_ptr) {
                        int n = node->child_count;
                        if (n != fn_decl->child_count) {
                            runtime_error("ffi: '%s' expects %d argument(s), got %d",
                                          fn_decl->value ? fn_decl->value : "fn",
                                          fn_decl->child_count, n);
                            return NULL_VAL;
                        }
                        SubVal stack_args[16];
                        SubVal *fargs = n > 16 ? calloc((size_t)n, sizeof(SubVal)) : stack_args;
                        for (int i = 0; i < n; i++) {
                            SubVal av = eval(node->children[i], env);
                            DataType pt = (fn_decl->children && fn_decl->children[i])
                                          ? fn_decl->children[i]->data_type : TYPE_UNKNOWN;
                            if (pt == TYPE_FLOAT) {
                                if (av.type == VAL_INT) {
                                    av = make_float((double)av.iv);
                                } else if (av.type == VAL_BOOL) {
                                    av = make_float(av.bv ? 1.0 : 0.0);
                                }
                            } else if (pt == TYPE_INT) {
                                if (av.type == VAL_FLOAT) {
                                    av = make_int((long long)av.fv);
                                } else if (av.type == VAL_BOOL) {
                                    av = make_int(av.bv ? 1 : 0);
                                } else if (av.type == VAL_NULL) {
                                    av = make_int(0);
                                }
                            } else if (pt == TYPE_BOOL) {
                                bool b = is_truthy(av);
                                val_free(av);
                                av = make_bool(b);
                            } else if (pt == TYPE_STRING) {
                                if (av.type != VAL_STRING && av.type != VAL_NULL) {
                                    SubVal sv = val_to_str(av);
                                    val_free(av);
                                    av = sv;
                                }
                            }
                            fargs[i] = av;
                        }
                        SubVal res = sub_ffi_invoke(ffi_ptr, fn_decl->data_type, fargs, n);
                        for (int i = 0; i < n; i++) val_free(fargs[i]);
                        if (n > 16) free(fargs);
                        return res;
                    }
                }

                interp_check_stack();

                Env *fn_env = env_new(env);
                /* Bind parameters from function's children to call's children */
                if (fn_decl->children) {
                    for (int i = 0; i < fn_decl->child_count && i < node->child_count; i++) {
                        SubVal arg = eval(node->children[i], env);
                        env_define(fn_env, fn_decl->children[i]->value, arg);
                        val_free(arg);
                    }
                }
                Env *prev_active = g_active_env;
                g_active_env = fn_env;
                SubVal body_res = eval(fn_decl->body, fn_env);
                g_active_env = prev_active;
                val_free(body_res);
                SubVal ret = fn_env->returning ? fn_env->ret_val : NULL_VAL;
                if (g_provenance_enabled) {
                    char *call_text = ast_expression_text(node);
                    provenance_attach(&ret, node, call_text, ret.provenance, NULL, 0);
                    free(call_text);
                }
                env_free(fn_env);
                return ret;
            }
            runtime_error("'%s' is not a function (type: %s)",
                    fn, type_name(fv.type));
        } else if (node->left) {
            /* Chained call on an expression: e.g. torch.nn.Linear(4, 2)(x) */
            SubVal fv = eval(node->left, env);
            if (fv.type == VAL_FOREIGN && fv.foreign) {
                SubVal res = eval_foreign_direct_args(fv.foreign, node, 0, env);
                val_free(fv);
                return res;
            }
            if (fv.type == VAL_FUNC && fv.fn) {
                ASTNode *fn_decl = fv.fn;
                interp_check_stack();
                Env *fn_env = env_new(env);
                if (fn_decl->children) {
                    for (int i = 0; i < fn_decl->child_count && i < node->child_count; i++) {
                        SubVal arg = eval(node->children[i], env);
                        env_define(fn_env, fn_decl->children[i]->value, arg);
                        val_free(arg);
                    }
                }
                Env *prev_active = g_active_env;
                g_active_env = fn_env;
                SubVal body_res = eval(fn_decl->body, fn_env);
                g_active_env = prev_active;
                val_free(body_res);
                SubVal ret = fn_env->returning ? fn_env->ret_val : NULL_VAL;
                env_free(fn_env);
                val_free(fv);
                return ret;
            }
            runtime_error("expression of type %s is not callable", type_name(fv.type));
            val_free(fv);
        } else {
            runtime_error("call to unnamed expression");
        }
        return NULL_VAL;
    
}
/* ================================================================
   Main Evaluation Function
   ================================================================ */

SubVal eval(ASTNode *node, Env *env) {
    /* Early exit on any flow-control signal */
    if (!node || env->returning || env->breaking || env->continuing ||
        g_exception_thrown || g_runtime_aborted)
        return NULL_VAL;

    switch (node->type) {

    /* ============================================================
       Program / Block
       ============================================================ */
    case AST_PROGRAM:
    case AST_BLOCK:
        if (node->type == AST_PROGRAM)
            g_provenance_enabled = ast_contains_why(node);
        return eval_block(node, env);

    /* ============================================================
       Literals
       ============================================================ */
    case AST_LITERAL: {
        SubVal value;
        if (node->data_type == TYPE_NULL) value = NULL_VAL;
        else if (node->data_type == TYPE_STRING) value = make_str(node->value);
        else if (node->data_type == TYPE_BOOL)
            value = make_bool(node->value && strcmp(node->value, "true") == 0);
        else if (node->data_type == TYPE_FLOAT)
            value = make_float(atof(node->value ? node->value : "0"));
        else value = make_int(sub_parse_int_literal(node->value));
        provenance_attach(&value, node, NULL, NULL, NULL, 0);
        return value;
    }

    /* ============================================================
       Identifier
       ============================================================ */
    case AST_IDENTIFIER:
        return val_copy(env_get_node(node, env, node->value));

    /* ============================================================
       Variable / Constant Declaration
       ============================================================ */
    case AST_VAR_DECL:
    case AST_CONST_DECL: {
        SubVal val = node->right ? eval(node->right, env) : NULL_VAL;
        if (node->right && g_provenance_enabled) {
            char *text = ast_expression_text(node->right);
            size_t label_sz = strlen(node->value ? node->value : "value") +
                              strlen(text) + 4;
            char *label = malloc(label_sz);
            if (label) {
                snprintf(label, label_sz, "%s = %s",
                         node->value ? node->value : "value", text);
                provenance_attach(&val, node, label, val.provenance, NULL, 0);
                free(label);
            }
            free(text);
        }
        env_define(env, node->value, val);
        return val;
    }

    case AST_WHY_EXPR: {
        SubVal value = eval(node->right, env);
        SubVal res = make_why_value(value, node->right);
        val_free(value);
        return res;
    }

    /* ============================================================
       Assignment (= , += , -= , *= , /= , %= , **= , &= , |= , ^= , <<= , >>=)
       ============================================================ */
    case AST_ASSIGN_STMT: {
        const char *op = node->value;
        SubVal rhs = eval(node->right, env);

        /* Compound helper logic shared by identifiers, array slots, object keys,
           and member fields. Computes an owned `result` from borrowed `cur` + `rhs`. */
        #define APPLY_COMPOUND(CUR_VAL, OUT_RES) do { \
            SubVal _c = (CUR_VAL); \
            if (strcmp(op, "+=") == 0 && (_c.type == VAL_STRING || rhs.type == VAL_STRING)) { \
                SubVal _sa = val_to_str(_c), _sb = val_to_str(rhs); \
                size_t _la = strlen(_sa.sv), _lb = strlen(_sb.sv); \
                char *_buf = malloc(_la + _lb + 1); \
                memcpy(_buf, _sa.sv, _la); \
                memcpy(_buf + _la, _sb.sv, _lb + 1); \
                val_free(_sa); val_free(_sb); \
                (OUT_RES) = (SubVal){VAL_STRING, {.sv = _buf}, NULL}; \
                break; \
            } \
            long long _ia = _c.type == VAL_FLOAT ? (long long)_c.fv : _c.iv; \
            long long _ib = rhs.type == VAL_FLOAT ? (long long)rhs.fv : rhs.iv; \
            int _uf = (_c.type == VAL_FLOAT || rhs.type == VAL_FLOAT); \
            double _da = (_c.type == VAL_FLOAT) ? _c.fv : (double)_c.iv; \
            double _db = (rhs.type == VAL_FLOAT) ? rhs.fv : (double)rhs.iv; \
            if      (strcmp(op, "+=") == 0) (OUT_RES) = _uf ? make_float(_da + _db) : make_int(_ia + _ib); \
            else if (strcmp(op, "-=") == 0) (OUT_RES) = _uf ? make_float(_da - _db) : make_int(_ia - _ib); \
            else if (strcmp(op, "*=") == 0) (OUT_RES) = _uf ? make_float(_da * _db) : make_int(_ia * _ib); \
            else if (strcmp(op, "/=") == 0) { \
                if (_uf ? _db == 0.0 : _ib == 0) { runtime_error("division by zero"); (OUT_RES) = NULL_VAL; break; } \
                (OUT_RES) = _uf ? make_float(_da / _db) : make_int(_ia / _ib); \
            } else if (strcmp(op, "%=") == 0) { \
                if (_uf ? _db == 0.0 : _ib == 0) { runtime_error("modulo by zero"); (OUT_RES) = NULL_VAL; break; } \
                (OUT_RES) = _uf ? make_float(fmod(_da, _db)) : make_int(_ia % _ib); \
            } else if (strcmp(op, "**=") == 0) { \
                (OUT_RES) = _uf ? make_float(pow(_da, _db)) : make_int((long long)pow(_da, _db)); \
            } else if (strcmp(op, "&=") == 0)  (OUT_RES) = make_int(_ia & _ib); \
            else if (strcmp(op, "|=") == 0)  (OUT_RES) = make_int(_ia | _ib); \
            else if (strcmp(op, "^=") == 0)  (OUT_RES) = make_int(_ia ^ _ib); \
            else if (strcmp(op, "<<=") == 0) { \
                if (_ib < 0 || _ib >= 64) { runtime_error("left shift by %lld out of range", _ib); (OUT_RES) = NULL_VAL; break; } \
                (OUT_RES) = make_int(_ia << _ib); \
            } else if (strcmp(op, ">>=") == 0) { \
                if (_ib < 0 || _ib >= 64) { runtime_error("right shift by %lld out of range", _ib); (OUT_RES) = NULL_VAL; break; } \
                (OUT_RES) = make_int(_ia >> _ib); \
            } else { \
                runtime_error("unknown assignment operator '%s'", op); \
                (OUT_RES) = NULL_VAL; \
            } \
        } while (0)

        /* Assignment on identifier */
        if (node->left && node->left->type == AST_IDENTIFIER) {
            const char *name = node->left->value;

            if (op && strcmp(op, "=") == 0) {
                if (g_provenance_enabled) {
                    char *text = ast_expression_text(node->right);
                    size_t n = strlen(name ? name : "value") + strlen(text) + 4;
                    char *label = malloc(n);
                    if (label) {
                        snprintf(label, n, "%s = %s", name ? name : "value", text);
                        provenance_attach(&rhs, node, label, rhs.provenance, NULL, 0);
                        free(label);
                    }
                    free(text);
                }
                env_set_node(node->left, env, name, rhs);
                return rhs;
            }

            SubVal cur = env_get_node(node->left, env, name);
            SubVal result = NULL_VAL;
            APPLY_COMPOUND(cur, result);
            val_free(rhs);
            if (g_runtime_aborted) { val_free(result); return NULL_VAL; }
            env_set_node(node->left, env, name, result);
            return result;
        }

        /* Assignment through an index: arr[i] = v, obj["key"] = v, or compound */
        if (node->left && node->left->type == AST_ARRAY_ACCESS) {
            SubVal target;
            if (node->left->left->type == AST_IDENTIFIER) {
                target = env_get_node(node->left->left, env, node->left->left->value);
            } else {
                target = eval(node->left->left, env);
            }
            if (target.type == VAL_OBJECT && target.obj) {
                SubVal raw_k = eval(node->left->right, env);
                SubVal key_val = val_to_str(raw_k);
                val_free(raw_k);
                if (op && strcmp(op, "=") != 0) {
                    SubVal cur = object_get(target.obj, key_val.sv);
                    SubVal result = NULL_VAL;
                    if (!g_runtime_aborted) APPLY_COMPOUND(cur, result);
                    val_free(rhs);
                    if (!g_runtime_aborted)
                        object_set(target.obj, key_val.sv, val_copy(result));
                    val_free(key_val);
                    if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                    return result;
                }
                object_set(target.obj, key_val.sv, val_copy(rhs));
                val_free(key_val);
                if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                return rhs;
            }
            if (target.type == VAL_ARRAY && target.arr) {
                if (target.arr->frozen) {
                    val_free(rhs);
                    if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                    raise_state_error("cannot modify element of frozen array");
                    return NULL_VAL;
                }
                SubVal idx_val = eval(node->left->right, env);
                long long idx = val_as_int(idx_val);
                val_free(idx_val);
                if (idx < 0) idx += (long long)target.arr->count;
                if (idx < 0 || idx >= target.arr->count) {
                    int count = target.arr->count;   /* read before the free below */
                    val_free(rhs);
                    if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                    runtime_error("array index %lld out of bounds [0, %d)",
                                  idx, count);
                    return NULL_VAL;
                }
                if (op && strcmp(op, "=") != 0) {
                    SubVal *item = &target.arr->items[idx];
                    SubVal result = NULL_VAL;
                    APPLY_COMPOUND(*item, result);
                    val_free(rhs);
                    if (g_runtime_aborted) {
                        val_free(result);
                        if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                        return NULL_VAL;
                    }
                    val_free(*item);
                    *item = val_copy(result);
                    if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                    return result;
                }
                val_free(target.arr->items[idx]);
                target.arr->items[idx] = val_copy(rhs);
                if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                return rhs;
            }
            if (target.type == VAL_FOREIGN && target.foreign) {
                SubVal key_val = eval(node->left->right, env);
                if (op && strcmp(op, "=") != 0) {
                    SubVal cur = foreign_getitem(target.foreign, key_val);
                    SubVal result = NULL_VAL;
                    if (!g_runtime_aborted && !g_exception_thrown) APPLY_COMPOUND(cur, result);
                    val_free(cur);
                    val_free(rhs);
                    if (!g_runtime_aborted && !g_exception_thrown)
                        foreign_setitem(target.foreign, key_val, result);
                    val_free(key_val);
                    if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                    return result;
                }
                foreign_setitem(target.foreign, key_val, rhs);
                val_free(key_val);
                if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                return rhs;
            }
            val_free(rhs);
            if (node->left->left->type != AST_IDENTIFIER) val_free(target);
            runtime_error("cannot index-assign into %s", type_name(target.type));
            return NULL_VAL;
        }

        /* Member assignment: obj.field = value or compound (writes objects/classes/foreign) */
        if (node->left && node->left->type == AST_MEMBER_ACCESS) {
            const char *member = node->left->value;
            SubVal target;
            if (node->left->left->type == AST_IDENTIFIER) {
                target = env_get_node(node->left->left, env, node->left->left->value);
            } else {
                target = eval(node->left->left, env);
            }
            if (target.type == VAL_FOREIGN && target.foreign) {
                if (op && strcmp(op, "=") != 0) {
                    SubVal cur = foreign_getattr(target.foreign, member);
                    SubVal result = NULL_VAL;
                    if (!g_runtime_aborted && !g_exception_thrown) APPLY_COMPOUND(cur, result);
                    val_free(cur);
                    val_free(rhs);
                    if (!g_runtime_aborted && !g_exception_thrown)
                        foreign_setattr(target.foreign, member, result);
                    if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                    return result;
                }
                foreign_setattr(target.foreign, member, rhs);
                if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                return rhs;
            }
            if (member && strcmp(member, "length") == 0) {
                val_free(rhs);
                if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                runtime_error("cannot assign to read-only property 'length'");
                return NULL_VAL;
            }
            if (target.type != VAL_OBJECT || !target.obj) {
                val_free(rhs);
                if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                runtime_error("cannot set property '%s' on %s",
                        member ? member : "?", type_name(target.type));
                return NULL_VAL;
            }
            if (op && strcmp(op, "=") != 0) {
                SubVal cur = object_get(target.obj, member);
                SubVal result = NULL_VAL;
                if (!g_runtime_aborted) APPLY_COMPOUND(cur, result);
                val_free(rhs);
                if (!g_runtime_aborted)
                    object_set(target.obj, member, val_copy(result));
                if (node->left->left->type != AST_IDENTIFIER) val_free(target);
                return result;
            }
            object_set(target.obj, member, val_copy(rhs));
            if (node->left->left->type != AST_IDENTIFIER) val_free(target);
            return rhs;
        }
        #undef APPLY_COMPOUND

        /* Simple assignment fallback */
        env_set_node(node->left, env, node->left ? node->left->value : "", rhs);
        return rhs;
    }

    /* ============================================================
       Binary Expression
       ============================================================ */
    case AST_BINARY_EXPR: {
        SubVal result = eval_binary(node, env);
        if (g_provenance_enabled) {
            provenance_attach(&result, node, NULL, g_binary_left, g_binary_right, 0);
            provenance_release(g_binary_left);
            provenance_release(g_binary_right);
        }
        g_binary_left = NULL;
        g_binary_right = NULL;
        return result;
    }

    /* ============================================================
       Unary Expression (-, !, +, ~, ++, --)
       ============================================================ */
    case AST_UNARY_EXPR: {
        const char *op = node->value;

        if (op && (strcmp(op, "++") == 0 || strcmp(op, "--") == 0)) {
            int is_post = (node->left != NULL && node->right == NULL);
            ASTNode *target = is_post ? node->left : node->right;
            int delta = (op[0] == '+') ? 1 : -1;
            if (target && target->type == AST_IDENTIFIER) {
                const char *name = target->value;
                SubVal cur = env_get_node(target, env, name);
                SubVal nxt = (cur.type == VAL_FLOAT)
                    ? make_float(cur.fv + (double)delta)
                    : make_int(val_as_int(cur) + delta);
                env_set_node(target, env, name, nxt);
                if (is_post) { val_free(nxt); return cur; }
                val_free(cur);
                return nxt;
            }
            if (target && target->type == AST_ARRAY_ACCESS) {
                SubVal container = eval(target->left, env);
                SubVal idx = eval(target->right, env);
                if (container.type == VAL_ARRAY && container.arr) {
                    if (container.arr->frozen) {
                        val_free(idx);
                        val_free(container);
                        raise_state_error("cannot modify element of frozen array");
                        return NULL_VAL;
                    }
                    long long i = val_as_int(idx);
                    val_free(idx);
                    if (i < 0) i += (long long)container.arr->count;
                    if (i < 0 || i >= container.arr->count) {
                        int count = container.arr->count;   /* read before the free below */
                        val_free(container);
                        runtime_error("array index %lld out of bounds [0, %d)",
                                      i, count);
                        return NULL_VAL;
                    }
                    SubVal cur = val_copy(container.arr->items[i]);
                    SubVal nxt = (cur.type == VAL_FLOAT)
                        ? make_float(cur.fv + (double)delta)
                        : make_int(val_as_int(cur) + delta);
                    val_free(container.arr->items[i]);
                    container.arr->items[i] = val_copy(nxt);
                    val_free(container);
                    if (is_post) { val_free(nxt); return cur; }
                    val_free(cur);
                    return nxt;
                }
                if (container.type == VAL_OBJECT && container.obj) {
                    SubVal ks = val_to_str(idx);
                    val_free(idx);
                    const char *key = ks.sv ? ks.sv : "";
                    if (!object_has_key(container.obj, key)) {
                        val_free(ks); val_free(container);
                        runtime_error("object property read before assignment");
                        return NULL_VAL;
                    }
                    SubVal cur = object_get(container.obj, key);
                    SubVal nxt = (cur.type == VAL_FLOAT)
                        ? make_float(cur.fv + (double)delta)
                        : make_int(val_as_int(cur) + delta);
                    object_set(container.obj, key, nxt);
                    val_free(ks);
                    val_free(container);
                    if (is_post) { val_free(nxt); return cur; }
                    val_free(cur);
                    return nxt;
                }
                val_free(container);
                val_free(idx);
                runtime_error("increment/decrement target is not assignable");
                return NULL_VAL;
            }
            if (target && target->type == AST_MEMBER_ACCESS && target->value) {
                SubVal obj = eval(target->left, env);
                if (obj.type == VAL_OBJECT && obj.obj) {
                    const char *key = target->value;
                    if (!object_has_key(obj.obj, key)) {
                        val_free(obj);
                        runtime_error("object property read before assignment");
                        return NULL_VAL;
                    }
                    SubVal cur = object_get(obj.obj, key);
                    SubVal nxt = (cur.type == VAL_FLOAT)
                        ? make_float(cur.fv + (double)delta)
                        : make_int(val_as_int(cur) + delta);
                    object_set(obj.obj, key, nxt);
                    val_free(obj);
                    if (is_post) { val_free(nxt); return cur; }
                    val_free(cur);
                    return nxt;
                }
                val_free(obj);
                runtime_error("increment/decrement member target is not an object");
                return NULL_VAL;
            }
        }

        SubVal v = eval(node->right, env);

        /* Unary minus */
        if (op && strcmp(op, "-") == 0) {
            SubVal res = (v.type == VAL_FLOAT) ? make_float(-v.fv) : make_int(-v.iv);
            val_free(v);
            return res;
        }

        /* Unary plus */
        if (op && strcmp(op, "+") == 0) {
            SubVal res = to_number(v);
            val_free(v);
            return res;
        }

        /* Logical NOT */
        if (op && strcmp(op, "!") == 0) {
            int t = is_truthy(v);
            val_free(v);
            return make_bool(!t);
        }

        /* Bitwise NOT */
        if (op && strcmp(op, "~") == 0) {
            long long iv = (v.type == VAL_INT ? v.iv : (long long)v.fv);
            val_free(v);
            return make_int(~iv);
        }

        return v;
    }

    /* ============================================================
       If / Elif / Else
       ============================================================ */
    case AST_IF_STMT: {
        SubVal cond = eval(node->condition, env);
        int truthy = is_truthy(cond);
        val_free(cond);
        if (truthy)
            return eval(node->body, env);
        /* right is either another if (elif) or a block (else) */
        if (node->right)
            return eval(node->right, env);
        return NULL_VAL;
    }

    /* ============================================================
       While Loop
       ============================================================ */
    case AST_WHILE_STMT: {
        SubVal r = NULL_VAL;
        while (!env->returning && !g_exception_thrown && !g_runtime_aborted) {
            SubVal c = eval(node->condition, env);
            int truthy = is_truthy(c);
            val_free(c);
            if (!truthy) break;

            Env *loop = env_new(env);
            val_free(r);
            r = eval(node->body, loop);
            if (propagate_loop_control(loop, env)) {
                env_free(loop);
                break;
            }
            env_free(loop);
        }
        return r;
    }

    /* ============================================================
       For Loop (range, string, array iteration)
       ============================================================ */
    case AST_FOR_STMT: {
        if (!node->value) return NULL_VAL;

        SubVal r = NULL_VAL;
        ASTNode *range_node = (node->children && node->child_count > 0) ? node->children[0] : NULL;

        if (range_node && range_node->type == AST_RANGE_EXPR) {
            /* ---- Range iteration ---- */
            long long start = 0, end_v = 10;
            if (range_node->left && range_node->right) {
                start = val_as_int(eval(range_node->left, env));
                end_v = val_as_int(eval(range_node->right, env));
            } else if (range_node->left) {
                end_v = val_as_int(eval(range_node->left, env));
            }
            for (long long i = start; i < end_v && !env->returning && !g_exception_thrown && !g_runtime_aborted; i++) {
                Env *loop = env_new(env);
                env_define(loop, node->value, make_int(i));
                r = eval(node->body, loop);
                if (propagate_loop_control(loop, env)) {
                    env_free(loop);
                    break;
                }
                env_free(loop);
            }
        } else if (node->condition) {
            /* ---- Collection iteration ---- */
            SubVal collection = eval(node->condition, env);

            if (collection.type == VAL_STRING) {
                /* String iteration: each character */
                const char *str = collection.sv ? collection.sv : "";
                int slen = (int)strlen(str);
                for (int i = 0; i < slen && !env->returning && !g_exception_thrown && !g_runtime_aborted; i++) {
                    Env *loop = env_new(env);
                    char ch[2] = {str[i], '\0'};
                    env_define(loop, node->value, make_str(ch));
                    r = eval(node->body, loop);
                    if (propagate_loop_control(loop, env)) {
                        env_free(loop);
                        break;
                    }
                    env_free(loop);
                }
            } else if (collection.type == VAL_ARRAY && collection.arr) {
                /* Array iteration */
                for (int i = 0; i < collection.arr->count && !env->returning && !g_exception_thrown && !g_runtime_aborted; i++) {
                    Env *loop = env_new(env);
                    /* A copy: the loop scope owns what it is handed and frees
                       it at the end of the iteration, so binding the array's
                       own element freed the array out from under itself. An
                       array of numbers survived that because freeing a number
                       does nothing; an array of strings did not. */
                    env_define(loop, node->value, val_copy(collection.arr->items[i]));
                    r = eval(node->body, loop);
                    if (propagate_loop_control(loop, env)) {
                        env_free(loop);
                        break;
                    }
                    env_free(loop);
                }
            } else {
                runtime_error("cannot iterate over %s", type_name(collection.type));
            }
            val_free(collection);
        }
        return r;
    }

    /* ============================================================
       Do-While Loop
       ============================================================ */
    case AST_DO_WHILE_STMT: {
        SubVal r = NULL_VAL;
        for (;;) {
            Env *loop = env_new(env);
            val_free(r);
            r = eval(node->body, loop);
            if (propagate_loop_control(loop, env)) {
                env_free(loop);
                break;
            }
            env_free(loop);
            if (env->returning || g_exception_thrown || g_runtime_aborted) break;
            SubVal cond = eval(node->condition, env);
            int again = is_truthy(cond);
            val_free(cond);
            if (!again) break;
        }
        return r;
    }

    /* ============================================================
       Function Declaration
       ============================================================ */
    case AST_FUNCTION_DECL:
    case AST_ARROW_FUNCTION: {
        SubVal fv = {VAL_FUNC, .fn = node};
        if (node->value)
            env_define(env, node->value, fv);
        return fv;
    }

    /* ============================================================
       Return Statement
       ============================================================ */
    case AST_RETURN_STMT: {
        SubVal rv = node->right ? eval(node->right, env) : NULL_VAL;
        env->returning = 1;
        env->ret_val   = val_copy(rv);
        return rv;
    }

    /* ============================================================
       Break Statement
       ============================================================ */
    case AST_BREAK_STMT:
        env->breaking = 1;
        return NULL_VAL;

    /* ============================================================
       Continue Statement
       ============================================================ */
    case AST_CONTINUE_STMT:
        env->continuing = 1;
        return NULL_VAL;

    /* ============================================================
       Try / Catch / Throw / Atomic Transactions (tx)
       ============================================================ */
    case AST_TRY_STMT: {
        /* Save and reset exception state */
        int prev_thrown = g_exception_thrown;
        g_exception_thrown = 0;
        SubVal prev_exception = g_exception;
        g_exception = NULL_VAL;

        /* Execute try body (guard/freeze violations inside try become catchable) */
        g_try_depth++;
        SubVal try_res = eval(node->body, env);
        g_try_depth--;
        val_free(try_res);

        if (g_exception_thrown) {
            /* Exception was thrown - handle catch */
            g_exception_thrown = 0;
            SubVal thrown_val = g_exception;
            g_exception = prev_exception;

            if (node->right && node->right->type == AST_CATCH_CLAUSE) {
                ASTNode *catch_clause = node->right;
                Env *catch_env = env_new(env);
                /* Bind exception to the variable named in catch clause */
                const char *ex_var = catch_clause->value ? catch_clause->value : "e";
                env_define(catch_env, ex_var, thrown_val);
                val_free(thrown_val);
                /* Execute catch handler body */
                Env *prev_active = g_active_env;
                g_active_env = catch_env;
                SubVal catch_res = eval(catch_clause->body, catch_env);
                g_active_env = prev_active;
                val_free(catch_res);
                if (catch_env->returning) {
                    env->returning = 1;
                    env->ret_val = catch_env->ret_val;
                    catch_env->ret_val = NULL_VAL;
                }
                if (catch_env->breaking)   env->breaking = 1;
                if (catch_env->continuing) env->continuing = 1;
                env_free(catch_env);
            } else {
                val_free(thrown_val);
            }
        } else {
            g_exception = prev_exception;
        }

        /* Execute finally clause (stored in next chain) */
        for (ASTNode *n = node->next; n; n = n->next) {
            if (n->type == AST_FINALLY_CLAUSE && n->body) {
                SubVal fin_res = eval(n->body, env);
                val_free(fin_res);
                break;
            }
        }

        /* Restore exception state only if catch/finally did not throw a new exception */
        if (!g_exception_thrown) {
            g_exception_thrown = prev_thrown;
        }
        return NULL_VAL;
    }

    case AST_TX_STMT: {
        int n = node->child_count;
        SubVal       *targets   = n > 0 ? calloc((size_t)n, sizeof(SubVal))       : NULL;
        SubVal       *snaps     = n > 0 ? calloc((size_t)n, sizeof(SubVal))       : NULL;
        SubTimeline **saved_tls = n > 0 ? calloc((size_t)n, sizeof(SubTimeline*)) : NULL;

        for (int i = 0; i < n; i++) {
            targets[i] = eval(node->children[i], env);
            if (g_exception_thrown || g_runtime_aborted) {
                for (int j = 0; j <= i; j++) {
                    val_free(targets[j]);
                    val_free(snaps[j]);
                    timeline_free_internal(saved_tls[j], 0);
                }
                free(targets); free(snaps); free(saved_tls);
                return NULL_VAL;
            }
            if ((targets[i].type != VAL_OBJECT || !targets[i].obj) &&
                (targets[i].type != VAL_ARRAY  || !targets[i].arr)) {
                for (int j = 0; j <= i; j++) {
                    val_free(targets[j]);
                    val_free(snaps[j]);
                    timeline_free_internal(saved_tls[j], 0);
                }
                free(targets); free(snaps); free(saved_tls);
                raise_state_error("tx target must be an object or array");
                return NULL_VAL;
            }
            snaps[i] = snapshot_val(targets[i]);
            if (targets[i].type == VAL_OBJECT && targets[i].obj && targets[i].obj->timeline) {
                saved_tls[i] = timeline_clone(targets[i].obj->timeline);
            }
        }

        int    prev_thrown    = g_exception_thrown;
        SubVal prev_exception = g_exception;
        g_exception_thrown = 0;
        g_exception        = NULL_VAL;

        Env *tx_env = env_new(env);
        Env *prev_active = g_active_env;
        g_active_env = tx_env;
        g_try_depth++;
        SubVal body_res = eval(node->body, tx_env);
        g_try_depth--;
        g_active_env = prev_active;
        val_free(body_res);

        if (g_exception_thrown || g_runtime_aborted) {
            /* Atomic rollback in reverse order */
            for (int i = n - 1; i >= 0; i--) {
                restore_in_place(targets[i], snaps[i], 1);
                if (targets[i].type == VAL_OBJECT && targets[i].obj) {
                    if (saved_tls[i] || targets[i].obj->timeline) {
                        timeline_free_internal(targets[i].obj->timeline, 0);
                        targets[i].obj->timeline = saved_tls[i];
                        saved_tls[i] = NULL;
                    }
                }
            }
            val_free(prev_exception);
            env_free(tx_env);
        } else {
            /* Commit: propagate return/break/continue and discard snapshots */
            if (tx_env->returning) {
                env->returning = 1;
                env->ret_val = tx_env->ret_val;
                tx_env->ret_val = NULL_VAL;
            }
            if (tx_env->breaking)   env->breaking = 1;
            if (tx_env->continuing) env->continuing = 1;
            env_free(tx_env);
            g_exception_thrown = prev_thrown;
            g_exception        = prev_exception;
        }

        for (int i = 0; i < n; i++) {
            val_free(targets[i]);
            val_free(snaps[i]);
            timeline_free_internal(saved_tls[i], 0);
        }
        free(targets);
        free(snaps);
        free(saved_tls);
        return NULL_VAL;
    }

    case AST_THROW_STMT: {
        SubVal thrown = node->right ? eval(node->right, env) : NULL_VAL;
        g_exception = thrown;
        g_exception_thrown = 1;
        return NULL_VAL;
    }

    /* ============================================================
       Array Literal [1, 2, 3]
       ============================================================ */
    case AST_ARRAY_LITERAL: {
        SubVal arr = make_array_val();
        for (int i = 0; i < node->child_count; i++)
            array_push(arr.arr, eval(node->children[i], env));
        return arr;
    }

    /* ============================================================
       Class Declaration
       ------------------------------------------------------------
       `class Point { let x = 0 }` evaluates to a constructor: the class
       name is bound to the decl's AST node, and `Point.new` builds an
       object by evaluating each field declaration in a fresh scope. A
       class body holding only field declarations is what the parser
       produces today; a method (fn) inside the body is refused with a
       clear error rather than being silently dropped.
       ============================================================ */
    case AST_CLASS_DECL: {
        if (!node->value) return NULL_VAL;
        for (ASTNode *stmt = stmt_first(node->body ? node->body : node); stmt; stmt = stmt->next) {
            if (stmt->type != AST_VAR_DECL && stmt->type != AST_CONST_DECL) {
                runtime_error("class %s: only field declarations are supported "
                              "in the interpreter so far (line %d)",
                              node->value, stmt->line);
                return NULL_VAL;
            }
        }
        SubVal ctor = {VAL_FUNC, {.fn = node}, NULL};
        env_define(env, node->value, ctor);
        /* env_define stores a copy of the value, and a VAL_FUNC "copy" is
           the same node pointer, so the definition outlives this eval. */
        return NULL_VAL;
    }

    case AST_FFI_DECL:
        sub_ffi_bind_decl(node, env);
        return NULL_VAL;

    /* ============================================================
       Object Literal { key: value, ... }
       ============================================================ */
    case AST_OBJECT_LITERAL: {
        SubVal obj = make_object_val();
        for (int i = 0; i < node->child_count; i++) {
            ASTNode *child = node->children[i];
            if (!child) continue;

            /* Parser stores pairs as AST_VAR_DECL: value=key, right=expr */
            if (child->type == AST_VAR_DECL && child->value) {
                SubVal val = child->right ? eval(child->right, env) : NULL_VAL;
                object_set(obj.obj, child->value, val);
            }
            /* Also support AST_BINARY_EXPR with ":" operator */
            else if (child->type == AST_BINARY_EXPR &&
                     child->value && strcmp(child->value, ":") == 0 &&
                     child->left && child->left->type == AST_IDENTIFIER) {
                SubVal val = eval(child->right, env);
                object_set(obj.obj, child->left->value, val);
            }
            /* Fallback: evaluate key expression as string */
            else if (child->left) {
                SubVal raw_k = eval(child->left, env);
                SubVal key = val_to_str(raw_k);
                val_free(raw_k);
                SubVal val = eval(child->right, env);
                object_set(obj.obj, key.sv, val);
                val_free(key);
            }
        }
        return obj;
    }

    /* ============================================================
       Member Access (obj.prop, obj.method())
       Handles property reads for string/array .length
       ============================================================ */
    case AST_MEMBER_ACCESS: {
        const char *member = node->value;
        if (!member) return NULL_VAL;
        SubVal obj = eval(node->left, env);

        /* String property */
        if (obj.type == VAL_STRING) {
            if (strcmp(member, "length") == 0) {
                SubVal result = make_int((long long)strlen(obj.sv ? obj.sv : ""));
                val_free(obj);
                return result;
            }
        }

        /* Array property */
        if (obj.type == VAL_ARRAY && obj.arr) {
            if (strcmp(member, "length") == 0) {
                SubVal result = make_int((long long)obj.arr->count);
                val_free(obj);
                return result;
            }
        }

        /* Object property: .length is the property count, as len() is */
        if (obj.type == VAL_OBJECT && obj.obj) {
            if (strcmp(member, "length") == 0) {
                SubVal result = make_int((long long)obj.obj->count);
                val_free(obj);
                return result;
            }
            SubVal result = val_copy(object_get(obj.obj, member));
            val_free(obj);
            return result;
        }

        /* Class constructor: `Point.new` evaluates the class's field
           declarations into a fresh object. Anything else named `.new` on
           a non-object is a runtime error below. */
        if (obj.type == VAL_FUNC && obj.fn &&
            obj.fn->type == AST_CLASS_DECL && strcmp(member, "new") == 0) {
            SubVal inst = make_object_val();
            Env *ctor_env = env_new(env);
            for (ASTNode *stmt = stmt_first(obj.fn->body ? obj.fn->body : obj.fn); stmt; stmt = stmt->next) {
                if (!stmt->value) continue;
                SubVal field = stmt->right ? eval(stmt->right, ctor_env) : NULL_VAL;
                /* object_set stores the value without copying, so hand it
                   a copy; the evaluated field value is freed below. */
                object_set(inst.obj, stmt->value, val_copy(field));
                /* object_set copies, so the evaluated value is ours. */
                val_free(field);
            }
            env_free(ctor_env);
            val_free(obj);
            return inst;
        }

        /* Foreign object/module attribute access (e.g. tensor.shape, math.pi) */
        if (obj.type == VAL_FOREIGN && obj.foreign) {
            SubVal result = foreign_getattr(obj.foreign, member);
            val_free(obj);
            return result;
        }

        val_free(obj);
        runtime_error("cannot access property '%s' on %s",
                member, type_name(obj.type));
        return NULL_VAL;
    }

    /* ============================================================
       Array Index Access (arr[i], str[i])
       ============================================================ */
    case AST_ARRAY_ACCESS: {
        SubVal container = eval(node->left, env);
        SubVal idx       = eval(node->right, env);
        long long i = val_as_int(idx);

        if (container.type == VAL_ARRAY && container.arr) {
            if (i < 0) i += (long long)container.arr->count;
            if (i < 0 || i >= container.arr->count) {
                /* Capture the count before freeing: the error message reads
                   it, and val_free(container) releases the array it lives in. */
                int count = container.arr->count;
                val_free(container);
                val_free(idx);
                runtime_error("array index %lld out of bounds [0, %d)",
                        i, count);
                return NULL_VAL;
            }
            SubVal result = val_copy(container.arr->items[i]);
            val_free(container);
            val_free(idx);
            return result;
        }

        if (container.type == VAL_STRING) {
            const char *str = container.sv ? container.sv : "";
            long long slen = (long long)strlen(str);
            if (i < 0) i += slen;
            if (i < 0 || i >= slen) {
                val_free(container);
                val_free(idx);
                runtime_error("string index %lld out of bounds", i);
                return NULL_VAL;
            }
            char ch[2] = {str[i], '\0'};
            SubVal result = make_str(ch);
            val_free(container);
            val_free(idx);
            return result;
        }

        /* Object property access: obj["key"] */
        if (container.type == VAL_OBJECT && container.obj) {
            SubVal key_val = val_to_str(idx);
            SubVal result = val_copy(object_get(container.obj, key_val.sv));
            val_free(key_val);
            val_free(container);
            val_free(idx);
            return result;
        }

        /* Foreign container indexing: tensor[0], pydict["k"], js_arr[i] */
        if (container.type == VAL_FOREIGN && container.foreign) {
            SubVal result = foreign_getitem(container.foreign, idx);
            val_free(container);
            val_free(idx);
            return result;
        }

        val_free(container);
        val_free(idx);
        runtime_error("cannot index into %s", type_name(container.type));
        return NULL_VAL;
    }

    /* ============================================================
       Ternary Expression (cond ? then : else)
       ============================================================ */
    case AST_TERNARY_EXPR: {
        SubVal cond = eval(node->condition, env);
        if (is_truthy(cond))
            return node->left  ? eval(node->left, env) : NULL_VAL;
        return node->right ? eval(node->right, env) : NULL_VAL;
    }

    /* ============================================================
       Function Call (builtins + user functions + member methods)
       ============================================================ */
    case AST_CALL_EXPR:
        return eval_call_expr(node, env);

    /* ============================================================
       Catch / Finally clauses (handled by AST_TRY_STMT)
       ============================================================ */
    case AST_CATCH_CLAUSE:
    case AST_FINALLY_CLAUSE:
        /* These are handled internally by AST_TRY_STMT; if reached
           directly, just evaluate the body as a block. */
        return node->body ? eval(node->body, env) : NULL_VAL;

    /* ============================================================
       Range Expression (only valid inside for-loop; evaluate as 0)
       ============================================================ */
    case AST_RANGE_EXPR:
        return NULL_VAL;

    /* ============================================================
       Switch / Match Statement
       ============================================================ */
    case AST_SWITCH_STMT: {
        if (!node->children) return NULL_VAL;
        SubVal scrutinee = node->condition ? eval(node->condition, env) : NULL_VAL;
        ASTNode *default_clause = NULL;
        ASTNode *chosen = NULL;

        /* Find the clause to run before running anything: a case body is a
           statement list and may have side effects, so it must not be
           evaluated while still deciding which case matched. */
        for (int i = 0; i < node->child_count && !chosen; i++) {
            ASTNode *clause = node->children[i];
            if (!clause) continue;
            if (clause->type == AST_DEFAULT_CLAUSE) {
                default_clause = clause;
                continue;
            }
            if (clause->type != AST_CASE_CLAUSE) continue;
            for (int j = 0; j < clause->child_count; j++) {
                /* Not freed: env_get hands out the live value rather than a
                   copy, so a scrutinee or case value that is just a variable
                   is the environment's own, and releasing it here left the
                   environment holding a dangling pointer. */
                SubVal cv = eval(clause->children[j], env);
                if (values_equal(scrutinee, cv)) { chosen = clause; break; }
            }
        }
        if (!chosen) chosen = default_clause;

        if (chosen && chosen->body) {
            /* Cases do not fall through, so `break` here means "leave the
               switch" and must not reach an enclosing loop. `continue` and
               `return` still belong to whatever encloses the switch. */
            Env *scope = env_new(env);
            eval(chosen->body, scope);
            if (scope->returning) {
                env->returning = 1;
                env->ret_val   = scope->ret_val;
            } else if (scope->continuing) {
                env->continuing = 1;
            }
            env_free(scope);
        }
        return NULL_VAL;
    }

    /* ============================================================
       Unhandled / Pass-through
       ============================================================ */
    default:
        return NULL_VAL;
    }
}

/* ================================================================
   Networking: net_fetch / net_post / net_download
   --------------------------------------------------------------
   Minimal HTTP/1.1 over POSIX sockets: no dependency on curl or any
   other tool, matching the zero-dependency story of the rest of the
   toolchain. http://host[:port]/path only; https needs TLS and reports
   a clear error instead of silently returning nothing.
   ================================================================ */

#if SUB_NET_POSIX

typedef struct {
    char host[256];
    int  port;
    const char *path;      /* points into the original url */
} NetUrl;

/* Parse "http://host[:port]/path". Returns 0 on success. */
static int net_parse_url(const char *url, NetUrl *out) {
    if (!url || strncmp(url, "http://", 7) != 0) {
        if (url && strncmp(url, "https://", 8) == 0)
            runtime_error("https is not supported by net_fetch "
                          "(no TLS in the builtin HTTP client)");
        else
            runtime_error("net_fetch needs an http:// URL");
        return -1;
    }
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    size_t hostlen = slash ? (size_t)(slash - p) : strlen(p);
    if (hostlen == 0 || hostlen >= sizeof(out->host)) {
        runtime_error("net_fetch: invalid host in URL");
        return -1;
    }
    /* IPv6 literals are out of scope for this client; brackets keep the
       parse from misreading a colon inside an address as the port. */
    if (memchr(p, ':', hostlen)) {
        char *colon = NULL;
        /* [::1]:8080 style */
        if (p[0] == '[') {
            const char *close = memchr(p, ']', hostlen);
            if (!close) { runtime_error("net_fetch: malformed IPv6 host"); return -1; }
            size_t inner = (size_t)(close - p - 1);
            if (inner >= sizeof(out->host)) { runtime_error("net_fetch: host too long"); return -1; }
            memcpy(out->host, p + 1, inner);
            out->host[inner] = 0;
            if (close + 1 < p + hostlen && *(close + 1) == ':') {
                out->port = atoi(close + 2);
                if (out->port <= 0) out->port = 80;
            } else out->port = 80;
        } else {
            char hostbuf[256];
            if (hostlen >= sizeof(hostbuf)) { runtime_error("net_fetch: host too long"); return -1; }
            memcpy(hostbuf, p, hostlen);
            hostbuf[hostlen] = 0;
            colon = strchr(hostbuf, ':');
            *colon = 0;
            snprintf(out->host, sizeof(out->host), "%s", hostbuf);
            out->port = atoi(colon + 1);
            if (out->port <= 0) out->port = 80;
        }
    } else {
        memcpy(out->host, p, hostlen);
        out->host[hostlen] = 0;
        out->port = 80;
    }
    out->path = slash ? slash : "/";
    return 0;
}

/* One send() loop over a whole buffer. */
static int net_send_all(int fd, const char *buf, size_t len) {
    while (len > 0) {
        ssize_t n = send(fd, buf, len, 0);
        if (n <= 0) return -1;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Read until EOF or the connection closes. Returns a malloc'd body. */
static char *net_read_all(int fd, size_t *out_len) {
    size_t cap = 65536, len = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        if (len == cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        ssize_t n = recv(fd, buf + len, cap - len, 0);
        if (n == 0) break;                    /* orderly close */
        if (n < 0) { free(buf); return NULL; } /* error */
        len += (size_t)n;
    }
    *out_len = len;
    return buf;
}

/* Perform one HTTP request. method is "GET" or "POST"; body may be NULL.
   Returns the response body, malloc'd and NUL-terminated, with headers
   stripped; a Content-Length is honoured, and a chunked body is
   de-chunked. status_out (may be NULL) receives the status code.
   body_len_out (may be NULL) receives the number of body bytes. */
static char *net_http_request(const char *method, const char *url,
                              const char *body, int *status_out,
                              size_t *body_len_out) {
    NetUrl u;
    if (net_parse_url(url, &u) != 0) return NULL;

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int rc = getaddrinfo(u.host, NULL, &hints, &res);
    if (rc != 0) {
        runtime_error("net_fetch: cannot resolve host '%s' (%s)",
                      u.host, gai_strerror(rc));
        return NULL;
    }
    /* port into a sockaddr */
    struct sockaddr_storage ss;
    memcpy(&ss, res->ai_addr, res->ai_addrlen);
    if (ss.ss_family == AF_INET)
        ((struct sockaddr_in*)&ss)->sin_port = htons((uint16_t)u.port);
    else
        ((struct sockaddr_in6*)&ss)->sin6_port = htons((uint16_t)u.port);

    int fd = socket(res->ai_family, SOCK_STREAM, 0);
    freeaddrinfo(res);
    if (fd < 0) { runtime_error("net_fetch: cannot create socket"); return NULL; }

    if (connect(fd, (struct sockaddr*)&ss, sizeof ss) != 0) {
        close(fd);
        runtime_error("net_fetch: cannot connect to %s:%d", u.host, u.port);
        return NULL;
    }

    char req[4096];
    int n = snprintf(req, sizeof req,
                     "%s %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Connection: close\r\n"
                     "User-Agent: SUB-lang/1.0\r\n",
                     method, u.path, u.host);
    if (body && strcmp(method, "POST") == 0) {
        size_t blen = strlen(body);
        n += snprintf(req + n, sizeof(req) - (size_t)n,
                      "Content-Type: text/plain\r\n"
                      "Content-Length: %zu\r\n", blen);
    }
    n += snprintf(req + n, sizeof(req) - (size_t)n, "\r\n");
    if (n <= 0 || (size_t)n >= sizeof(req)) {
        close(fd);
        runtime_error("net_fetch: request too long");
        return NULL;
    }
    if (net_send_all(fd, req, (size_t)n) != 0) {
        close(fd);
        runtime_error("net_fetch: send failed");
        return NULL;
    }
    if (body && strcmp(method, "POST") == 0 &&
        net_send_all(fd, body, strlen(body)) != 0) {
        close(fd);
        runtime_error("net_fetch: send failed");
        return NULL;
    }

    size_t rawlen = 0;
    char *raw = net_read_all(fd, &rawlen);
    close(fd);
    if (!raw) { runtime_error("net_fetch: read failed"); return NULL; }

    /* headers end at \r\n\r\n */
    char *body_start = NULL;
    char *chunked = NULL;
    long long content_len = -1;
    int status = 0;
    {
        /* NUL-terminate so strstr is safe; rawlen bytes may be binary,
           but HTTP headers are text and the body offset is what matters. */
        char *nul = realloc(raw, rawlen + 1);
        if (!nul) { free(raw); return NULL; }
        raw = nul;
        raw[rawlen] = '\0';
        char *hdr_end = strstr(raw, "\r\n\r\n");
        if (!hdr_end) {
            free(raw);
            runtime_error("net_fetch: malformed HTTP response");
            return NULL;
        }
        *hdr_end = '\0';
        body_start = hdr_end + 4;

        /* status line: HTTP/1.1 200 OK */
        if (sscanf(raw, "HTTP/%*d.%*d %d", &status) != 1) status = 0;

        /* scan headers */
        char *line = raw;
        while ((line = strstr(line, "\r\n")) != NULL) {
            line += 2;
            if (strncasecmp(line, "Content-Length:", 15) == 0)
                content_len = strtoll(line + 15, NULL, 10);
            else if (strncasecmp(line, "Transfer-Encoding:", 18) == 0 &&
                     strcasestr(line, "chunked"))
                chunked = body_start;
        }
        (void)chunked;
    }

    /* Body length: Content-Length when given, else up to the NUL we
       appended (the body may itself contain NULs, but for a text
       protocol the length header is the norm; without it we take
       everything to the end of the stream, minus our sentinel). */
    size_t body_len;
    if (content_len >= 0 && (size_t)content_len <= rawlen - (size_t)(body_start - raw))
        body_len = (size_t)content_len;
    else
        body_len = rawlen - (size_t)(body_start - raw);

    /* De-chunk when the server said so. */
    char *out_body = NULL;
    size_t out_len = 0;
    if (chunked) {
        size_t cap = body_len ? body_len : 1;
        out_body = malloc(cap + 1);
        if (!out_body) { free(raw); return NULL; }
        char *rp = body_start;
        while (rp < raw + rawlen) {
            long long chunk = strtoll(rp, NULL, 16);
            if (chunk <= 0) break;
            rp = strstr(rp, "\r\n");
            if (!rp) break;
            rp += 2;
            if (rp + (size_t)chunk > raw + rawlen) break;
            if (out_len + (size_t)chunk > cap) {
                cap = (out_len + (size_t)chunk) * 2;
                char *nb = realloc(out_body, cap + 1);
                if (!nb) { free(out_body); free(raw); return NULL; }
                out_body = nb;
            }
            memcpy(out_body + out_len, rp, (size_t)chunk);
            out_len += (size_t)chunk;
            rp += chunk + 2;                  /* data + CRLF */
        }
        out_body[out_len] = '\0';
    } else {
        out_body = malloc(body_len + 1);
        if (!out_body) { free(raw); return NULL; }
        memcpy(out_body, body_start, body_len);
        out_body[body_len] = '\0';
        out_len = body_len;
    }
    free(raw);
    if (status_out) *status_out = status;
    if (body_len_out) *body_len_out = out_len;
    return out_body;
}

#else  /* !_WIN32: stubs with the same errors */

static char *net_http_request(const char *method, const char *url,
                              const char *body, int *status_out,
                              size_t *body_len_out) {
    (void)method; (void)url; (void)body;
    if (status_out) *status_out = 0;
    if (body_len_out) *body_len_out = 0;
    runtime_error("net_fetch is not supported on this platform");
    return NULL;
}

#endif

/* ================================================================
   TCP Socket Listener / Client, HTTP Server & Time Helpers
   ================================================================ */

#if SUB_NET_POSIX

static void net_ignore_sigpipe_once(void) {
    static int done = 0;
    if (!done) {
        done = 1;
        signal(SIGPIPE, SIG_IGN);
    }
}

static int net_resolve_ipv4_or_any(const char *host, int port,
                                   struct sockaddr_in *out, int for_bind) {
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons((uint16_t)port);
    if (!host || host[0] == '\0' || strcmp(host, "0.0.0.0") == 0) {
        out->sin_addr.s_addr = for_bind ? htonl(INADDR_ANY) : htonl(INADDR_LOOPBACK);
        return 0;
    }
    if (strcmp(host, "localhost") == 0) {
        out->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return 0;
    }
    if (inet_pton(AF_INET, host, &out->sin_addr) == 1) {
        return 0;
    }
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
        return -1;
    }
    struct sockaddr_in *sa = (struct sockaddr_in *)res->ai_addr;
    out->sin_addr = sa->sin_addr;
    freeaddrinfo(res);
    return 0;
}

static long long sub_tcp_listen(const char *host, int port) {
    if (port < 0 || port > 65535) return -1;
    net_ignore_sigpipe_once();
    struct sockaddr_in addr;
    if (net_resolve_ipv4_or_any(host, port, &addr, 1) != 0) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 128) != 0) {
        close(fd);
        return -1;
    }
    return (long long)fd;
}

static long long sub_tcp_accept(int server_fd) {
    if (server_fd < 0) return -1;
    for (;;) {
        int cfd = accept(server_fd, NULL, NULL);
        if (cfd >= 0) return (long long)cfd;
        if (errno == EINTR) continue;
        return -1;
    }
}

static long long sub_tcp_connect(const char *host, int port) {
    if (port <= 0 || port > 65535) return -1;
    net_ignore_sigpipe_once();
    struct sockaddr_in addr;
    if (net_resolve_ipv4_or_any(host, port, &addr, 0) != 0) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    for (;;) {
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0)
            return (long long)fd;
        if (errno == EINTR) continue;
        close(fd);
        return -1;
    }
}

static char *sub_tcp_read(int fd, long long max_bytes, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (fd < 0 || max_bytes <= 0) return strdup("");
    if (max_bytes > 16 * 1024 * 1024) max_bytes = 16 * 1024 * 1024;
    char *buf = malloc((size_t)max_bytes + 1);
    if (!buf) return strdup("");
    ssize_t n;
    for (;;) {
        n = recv(fd, buf, (size_t)max_bytes, 0);
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    if (n <= 0) {
        free(buf);
        return strdup("");
    }
    buf[n] = '\0';
    if (out_len) *out_len = (size_t)n;
    return buf;
}

static long long sub_tcp_write(int fd, const char *data, size_t len) {
    if (fd < 0) return -1;
    if (!data || len == 0) return 0;
    net_ignore_sigpipe_once();
    size_t sent = 0;
    while (sent < len) {
#ifdef MSG_NOSIGNAL
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, data + sent, len - sent, 0);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return (long long)sent;
}

static int sub_tcp_close(int fd) {
    if (fd < 0) return 0;
    return close(fd) == 0 ? 1 : 0;
}

static char *sub_tcp_peer(int fd) {
    if (fd < 0) return strdup("");
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    if (getpeername(fd, (struct sockaddr *)&addr, &alen) != 0) return strdup("");
    char ip[64] = "";
    if (!inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip))) return strdup("");
    char out[96];
    snprintf(out, sizeof(out), "%s:%d", ip, (int)ntohs(addr.sin_port));
    return strdup(out);
}

static long long sub_tcp_port(int fd) {
    if (fd < 0) return -1;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) != 0) return -1;
    return (long long)ntohs(addr.sin_port);
}

static const char *http_status_reason(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        default:  return (status >= 200 && status < 300) ? "OK" : "Error";
    }
}

static SubVal sub_http_read_request(int fd) {
    if (fd < 0) return NULL_VAL;
    size_t cap = 8192, len = 0;
    char *buf = malloc(cap + 1);
    if (!buf) return NULL_VAL;

    size_t hdr_end_off = 0;
    size_t sep_len = 0;
    int found_hdr = 0;

    while (!found_hdr) {
        if (len + 2048 > cap) {
            if (cap >= 65536) { free(buf); return NULL_VAL; }
            cap *= 2;
            char *nb = realloc(buf, cap + 1);
            if (!nb) { free(buf); return NULL_VAL; }
            buf = nb;
        }
        ssize_t n;
        for (;;) {
            n = recv(fd, buf + len, cap - len, 0);
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        if (n <= 0) break;
        len += (size_t)n;
        buf[len] = '\0';
        char *p = strstr(buf, "\r\n\r\n");
        if (p) {
            hdr_end_off = (size_t)(p - buf);
            sep_len = 4;
            found_hdr = 1;
        } else {
            char *p2 = strstr(buf, "\n\n");
            if (p2) {
                hdr_end_off = (size_t)(p2 - buf);
                sep_len = 2;
                found_hdr = 1;
            }
        }
    }

    if (!found_hdr || len == 0) {
        free(buf);
        return NULL_VAL;
    }

    size_t body_off = hdr_end_off + sep_len;
    buf[hdr_end_off] = '\0';

    /* Parse request line (handles both \r\n and \n, even when mixed) */
    char *line_end = strchr(buf, '\n');
    char *hdrs_start = line_end ? (line_end + 1) : (buf + hdr_end_off);
    if (line_end) {
        if (line_end > buf && line_end[-1] == '\r') line_end[-1] = '\0';
        *line_end = '\0';
    }

    char *sp1 = strchr(buf, ' ');
    if (!sp1) {
        free(buf);
        return NULL_VAL;
    }
    *sp1 = '\0';
    const char *method = buf;
    char *target = sp1 + 1;
    while (*target == ' ') target++;
    char *sp2 = strchr(target, ' ');
    const char *version = "HTTP/1.1";
    if (sp2) {
        *sp2 = '\0';
        version = sp2 + 1;
        while (*version == ' ') version++;
    }

    /* Split raw_path into path and query */
    char *raw_path = strdup(target);
    char *qmark = strchr(target, '?');
    const char *query = "";
    if (qmark) {
        *qmark = '\0';
        query = qmark + 1;
    }

    /* Parse headers */
    SubVal headers_val = make_object_val();
    long long content_len = 0;
    char *cur = hdrs_start;
    while (cur < buf + hdr_end_off && *cur) {
        char *nl = strchr(cur, '\n');
        char *next_cur = nl ? (nl + 1) : (buf + hdr_end_off);
        if (nl) {
            if (nl > cur && nl[-1] == '\r') nl[-1] = '\0';
            *nl = '\0';
        }
        char *colon = strchr(cur, ':');
        if (colon) {
            *colon = '\0';
            char *k = cur;
            while (*k == ' ' || *k == '\t') k++;
            size_t kl = strlen(k);
            while (kl > 0 && (k[kl - 1] == ' ' || k[kl - 1] == '\t')) k[--kl] = '\0';
            for (size_t i = 0; i < kl; i++) k[i] = (char)tolower((unsigned char)k[i]);

            char *v = colon + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t vl = strlen(v);
            while (vl > 0 && (v[vl - 1] == ' ' || v[vl - 1] == '\t' || v[vl - 1] == '\r'))
                v[--vl] = '\0';

            object_set(headers_val.obj, k, make_str(v));
            if (strcmp(k, "content-length") == 0) {
                content_len = strtoll(v, NULL, 10);
                if (content_len < 0) content_len = 0;
                if (content_len > 16 * 1024 * 1024) content_len = 16 * 1024 * 1024;
            }
        }
        if (!nl) break;
        cur = next_cur;
    }

    /* Read remaining body bytes if Content-Length > what we already buffered */
    size_t need_total = body_off + (size_t)content_len;
    if (need_total > cap) {
        char *nb = realloc(buf, need_total + 1);
        if (!nb) {
            free(raw_path);
            free(buf);
            val_free(headers_val);
            return NULL_VAL;
        }
        buf = nb;
        cap = need_total;
    }
    while (len < need_total) {
        ssize_t n;
        for (;;) {
            n = recv(fd, buf + len, need_total - len, 0);
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        if (n <= 0) break;
        len += (size_t)n;
    }
    size_t have_body = (len > body_off) ? (len - body_off) : 0;
    if (have_body > (size_t)content_len) have_body = (size_t)content_len;
    char *body = malloc(have_body + 1);
    if (!body) {
        free(raw_path);
        free(buf);
        val_free(headers_val);
        return NULL_VAL;
    }
    if (have_body > 0) memcpy(body, buf + body_off, have_body);
    body[have_body] = '\0';

    SubVal req = make_object_val();
    object_set(req.obj, "method", make_str(method));
    object_set(req.obj, "path", make_str(target));
    object_set(req.obj, "raw_path", make_str(raw_path));
    object_set(req.obj, "query", make_str(query));
    object_set(req.obj, "version", make_str(version));
    object_set(req.obj, "headers", headers_val);
    object_set(req.obj, "body", (SubVal){VAL_STRING, {.sv = body}, NULL});

    free(raw_path);
    free(buf);
    return req;
}

static long long sub_http_send_response(int fd, int status, const char *ctype, const char *body) {
    if (fd < 0) return -1;
    if (!ctype || !*ctype) ctype = "text/plain; charset=utf-8";
    if (!body) body = "";
    size_t blen = strlen(body);
    const char *reason = http_status_reason(status);
    char stack_hdr[1024];
    char *hdr = stack_hdr;
    int hlen = snprintf(hdr, sizeof(stack_hdr),
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        status, reason, ctype, blen);
    if (hlen < 0) return -1;
    if ((size_t)hlen >= sizeof(stack_hdr)) {
        hdr = malloc((size_t)hlen + 1);
        if (!hdr) return -1;
        snprintf(hdr, (size_t)hlen + 1,
                 "HTTP/1.1 %d %s\r\n"
                 "Content-Type: %s\r\n"
                 "Content-Length: %zu\r\n"
                 "Connection: close\r\n"
                 "\r\n",
                 status, reason, ctype, blen);
    }
    long long w1 = sub_tcp_write(fd, hdr, (size_t)hlen);
    if (hdr != stack_hdr) free(hdr);
    if (w1 < 0) return -1;
    long long w2 = blen > 0 ? sub_tcp_write(fd, body, blen) : 0;
    if (w2 < 0) return -1;
    return w1 + w2;
}

static long long sub_http_respond(int fd, int status, SubObject *headers, const char *body) {
    if (fd < 0) return -1;
    if (!body) body = "";
    size_t blen = strlen(body);
    const char *reason = http_status_reason(status);

    size_t cap = 1024, len = 0;
    char *hdr = malloc(cap);
    if (!hdr) return -1;
    int n = snprintf(hdr, cap, "HTTP/1.1 %d %s\r\n", status, reason);
    if (n < 0) { free(hdr); return -1; }
    len = (size_t)n;

    int has_cl = 0, has_conn = 0;
    if (headers) {
        for (int i = 0; i < headers->count; i++) {
            const char *k = headers->keys[i];
            if (!k) continue;
            if (strcasecmp(k, "Content-Length") == 0) has_cl = 1;
            if (strcasecmp(k, "Connection") == 0) has_conn = 1;
            SubVal vs = val_to_str(headers->values[i]);
            const char *v = vs.sv ? vs.sv : "";
            size_t need = strlen(k) + strlen(v) + 8;
            while (len + need + 128 > cap) {
                cap *= 2;
                char *nb = realloc(hdr, cap);
                if (!nb) { val_free(vs); free(hdr); return -1; }
                hdr = nb;
            }
            len += (size_t)snprintf(hdr + len, cap - len, "%s: %s\r\n", k, v);
            val_free(vs);
        }
    }
    if (len + 128 > cap) {
        cap += 256;
        char *nb = realloc(hdr, cap);
        if (!nb) { free(hdr); return -1; }
        hdr = nb;
    }
    if (!has_cl) {
        len += (size_t)snprintf(hdr + len, cap - len, "Content-Length: %zu\r\n", blen);
    }
    if (!has_conn) {
        len += (size_t)snprintf(hdr + len, cap - len, "Connection: close\r\n");
    }
    len += (size_t)snprintf(hdr + len, cap - len, "\r\n");

    long long w1 = sub_tcp_write(fd, hdr, len);
    free(hdr);
    if (w1 < 0) return -1;
    long long w2 = blen > 0 ? sub_tcp_write(fd, body, blen) : 0;
    if (w2 < 0) return -1;
    return w1 + w2;
}

static long long sub_time_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000LL);
}

static void sub_sleep_ms(long long ms) {
    if (ms <= 0) return;
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000LL);
    ts.tv_nsec = (long)((ms % 1000LL) * 1000000LL);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

#else /* _WIN32 stubs for sockets; time_ms/sleep_ms work */

static long long sub_tcp_listen(const char *host, int port) {
    (void)host; (void)port;
    runtime_error("tcp_listen is not supported on this platform");
    return -1;
}
static long long sub_tcp_accept(int server_fd) {
    (void)server_fd;
    runtime_error("tcp_accept is not supported on this platform");
    return -1;
}
static long long sub_tcp_connect(const char *host, int port) {
    (void)host; (void)port;
    runtime_error("tcp_connect is not supported on this platform");
    return -1;
}
static char *sub_tcp_read(int fd, long long max_bytes, size_t *out_len) {
    (void)fd; (void)max_bytes;
    if (out_len) *out_len = 0;
    runtime_error("tcp_read is not supported on this platform");
    return strdup("");
}
static long long sub_tcp_write(int fd, const char *data, size_t len) {
    (void)fd; (void)data; (void)len;
    runtime_error("tcp_write is not supported on this platform");
    return -1;
}
static int sub_tcp_close(int fd) {
    (void)fd;
    return 0;
}
static char *sub_tcp_peer(int fd) {
    (void)fd;
    return strdup("");
}
static long long sub_tcp_port(int fd) {
    (void)fd;
    return -1;
}
static SubVal sub_http_read_request(int fd) {
    (void)fd;
    runtime_error("http_read_request is not supported on this platform");
    return NULL_VAL;
}
static long long sub_http_send_response(int fd, int status, const char *ctype, const char *body) {
    (void)fd; (void)status; (void)ctype; (void)body;
    runtime_error("http_send_response is not supported on this platform");
    return -1;
}
static long long sub_http_respond(int fd, int status, SubObject *headers, const char *body) {
    (void)fd; (void)status; (void)headers; (void)body;
    runtime_error("http_respond is not supported on this platform");
    return -1;
}
static long long sub_time_ms(void) {
    return (long long)time(NULL) * 1000LL;
}
static void sub_sleep_ms(long long ms) {
    if (ms > 0) Sleep((unsigned int)ms);
}

#endif

/* ================================================================
   HTTPS Server & Client Runtime over sub_tls (TLS 1.2 / 1.3)
   ================================================================ */

static const char *https_status_reason(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        default:  return (status >= 200 && status < 300) ? "OK" : "Error";
    }
}

static SubVal sub_https_read_request(int handle) {
    if (handle < 1) return NULL_VAL;
    size_t cap = 8192, len = 0;
    char *buf = malloc(cap + 1);
    if (!buf) return NULL_VAL;

    size_t hdr_end_off = 0, sep_len = 0;
    int found_hdr = 0;
    while (!found_hdr) {
        if (len + 2048 > cap) {
            if (cap >= 65536) { free(buf); return NULL_VAL; }
            cap *= 2;
            char *nb = realloc(buf, cap + 1);
            if (!nb) { free(buf); return NULL_VAL; }
            buf = nb;
        }
        long long n = sub_tls_read(handle, buf + len, cap - len);
        if (n <= 0) break;
        len += (size_t)n;
        buf[len] = '\0';
        char *p = strstr(buf, "\r\n\r\n");
        if (p) {
            hdr_end_off = (size_t)(p - buf);
            sep_len = 4;
            found_hdr = 1;
        } else {
            char *p2 = strstr(buf, "\n\n");
            if (p2) {
                hdr_end_off = (size_t)(p2 - buf);
                sep_len = 2;
                found_hdr = 1;
            }
        }
    }
    if (!found_hdr || len == 0) {
        free(buf);
        return NULL_VAL;
    }

    size_t body_off = hdr_end_off + sep_len;
    buf[hdr_end_off] = '\0';

    char *line_end = strchr(buf, '\n');
    char *hdrs_start = line_end ? (line_end + 1) : (buf + hdr_end_off);
    if (line_end) {
        if (line_end > buf && line_end[-1] == '\r') line_end[-1] = '\0';
        *line_end = '\0';
    }

    char *sp1 = strchr(buf, ' ');
    if (!sp1) { free(buf); return NULL_VAL; }
    *sp1 = '\0';
    const char *method = buf;
    char *target = sp1 + 1;
    while (*target == ' ') target++;
    char *sp2 = strchr(target, ' ');
    const char *version = "HTTP/1.1";
    if (sp2) {
        *sp2 = '\0';
        version = sp2 + 1;
        while (*version == ' ') version++;
    }

    char *raw_path = strdup(target);
    char *qmark = strchr(target, '?');
    const char *query = "";
    if (qmark) {
        *qmark = '\0';
        query = qmark + 1;
    }

    SubVal headers_val = make_object_val();
    long long content_len = 0;
    int seen_cl = 0;
    char *cur = hdrs_start;
    while (cur < buf + hdr_end_off && *cur) {
        char *nl = strchr(cur, '\n');
        char *next_cur = nl ? (nl + 1) : (buf + hdr_end_off);
        if (nl) {
            if (nl > cur && nl[-1] == '\r') nl[-1] = '\0';
            *nl = '\0';
        }
        char *colon = strchr(cur, ':');
        if (colon) {
            *colon = '\0';
            char *k = cur;
            while (*k == ' ' || *k == '\t') k++;
            size_t kl = strlen(k);
            while (kl > 0 && (k[kl - 1] == ' ' || k[kl - 1] == '\t')) k[--kl] = '\0';
            for (size_t i = 0; i < kl; i++) k[i] = (char)tolower((unsigned char)k[i]);

            char *v = colon + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t vl = strlen(v);
            while (vl > 0 && (v[vl - 1] == ' ' || v[vl - 1] == '\t' || v[vl - 1] == '\r'))
                v[--vl] = '\0';

            if (strcmp(k, "content-length") == 0) {
                char *ep = NULL;
                long long parsed_cl = strtoll(v, &ep, 10);
                if (!ep || *ep != '\0' || parsed_cl < 0 || parsed_cl > 16 * 1024 * 1024) {
                    free(raw_path); free(buf); val_free(headers_val);
                    return NULL_VAL;
                }
                /* Reject smuggled duplicate conflicting Content-Length headers */
                if (seen_cl && parsed_cl != content_len) {
                    free(raw_path); free(buf); val_free(headers_val);
                    return NULL_VAL;
                }
                seen_cl = 1;
                content_len = parsed_cl;
            }
            object_set(headers_val.obj, k, make_str(v));
        }
        if (!nl) break;
        cur = next_cur;
    }

    char *method_s = strdup(method);
    char *path_s = strdup(target);
    char *query_s = strdup(query);
    char *version_s = strdup(version);
    if (!method_s || !path_s || !query_s || !version_s) {
        free(method_s); free(path_s); free(query_s); free(version_s);
        free(raw_path); free(buf); val_free(headers_val);
        return NULL_VAL;
    }

    size_t need_total = body_off + (size_t)content_len;
    if (need_total > cap) {
        char *nb = realloc(buf, need_total + 1);
        if (!nb) {
            free(method_s); free(path_s); free(query_s); free(version_s);
            free(raw_path); free(buf); val_free(headers_val);
            return NULL_VAL;
        }
        buf = nb;
        cap = need_total;
    }
    while (len < need_total) {
        long long n = sub_tls_read(handle, buf + len, need_total - len);
        if (n <= 0) break;
        len += (size_t)n;
    }
    size_t have_body = (len > body_off) ? (len - body_off) : 0;
    if (have_body > (size_t)content_len) have_body = (size_t)content_len;
    char *body = malloc(have_body + 1);
    if (!body) {
        free(method_s); free(path_s); free(query_s); free(version_s);
        free(raw_path); free(buf); val_free(headers_val);
        return NULL_VAL;
    }
    if (have_body > 0) memcpy(body, buf + body_off, have_body);
    body[have_body] = '\0';

    char proto[64] = "", cipher[128] = "", peer[128] = "";
    sub_tls_info(handle, proto, sizeof(proto), cipher, sizeof(cipher));
    sub_tls_peer(handle, peer, sizeof(peer));

    SubVal req = make_object_val();
    object_set(req.obj, "method", (SubVal){VAL_STRING, {.sv = method_s}, NULL});
    object_set(req.obj, "path", (SubVal){VAL_STRING, {.sv = path_s}, NULL});
    object_set(req.obj, "raw_path", (SubVal){VAL_STRING, {.sv = raw_path}, NULL});
    object_set(req.obj, "query", (SubVal){VAL_STRING, {.sv = query_s}, NULL});
    object_set(req.obj, "version", (SubVal){VAL_STRING, {.sv = version_s}, NULL});
    object_set(req.obj, "headers", headers_val);
    object_set(req.obj, "body", (SubVal){VAL_STRING, {.sv = body}, NULL});
    object_set(req.obj, "tls_protocol", make_str(proto));
    object_set(req.obj, "tls_cipher", make_str(cipher));
    object_set(req.obj, "peer", make_str(peer));

    free(buf);
    return req;
}

static long long sub_https_send_response(int handle, int status, const char *ctype, const char *body) {
    if (handle < 1) return -1;
    if (!ctype || !*ctype) ctype = "text/plain; charset=utf-8";
    if (!body) body = "";
    char safe_ctype[512];
    sub_tls_sanitize_header_str(ctype, safe_ctype, sizeof(safe_ctype));
    if (!safe_ctype[0]) snprintf(safe_ctype, sizeof(safe_ctype), "text/plain; charset=utf-8");

    size_t blen = strlen(body);
    const char *reason = https_status_reason(status);
    char hdr[1024];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        status, reason, safe_ctype, blen);
    if (hlen < 0 || (size_t)hlen >= sizeof(hdr)) return -1;
    long long w1 = sub_tls_write(handle, hdr, (size_t)hlen);
    if (w1 < 0) return -1;
    long long w2 = blen > 0 ? sub_tls_write(handle, body, blen) : 0;
    if (w2 < 0) return -1;
    return w1 + w2;
}

static long long sub_https_respond(int handle, int status, SubObject *headers, const char *body) {
    if (handle < 1) return -1;
    if (!body) body = "";
    size_t blen = strlen(body);
    const char *reason = https_status_reason(status);

    size_t cap = 1024, len = 0;
    char *hdr = malloc(cap);
    if (!hdr) return -1;
    int n = snprintf(hdr, cap, "HTTP/1.1 %d %s\r\n", status, reason);
    if (n < 0) { free(hdr); return -1; }
    len = (size_t)n;

    int has_cl = 0, has_conn = 0;
    if (headers) {
        for (int i = 0; i < headers->count; i++) {
            const char *k = headers->keys[i];
            if (!k || !*k) continue;
            char sk[256];
            sub_tls_sanitize_header_str(k, sk, sizeof(sk));
            if (!sk[0] || strchr(sk, ':')) continue;
            if (strcasecmp(sk, "Content-Length") == 0) has_cl = 1;
            if (strcasecmp(sk, "Connection") == 0) has_conn = 1;
            SubVal vs = val_to_str(headers->values[i]);
            const char *raw_v = vs.sv ? vs.sv : "";
            size_t vlen = strlen(raw_v);
            char *sv = malloc(vlen + 1);
            if (!sv) { val_free(vs); free(hdr); return -1; }
            sub_tls_sanitize_header_str(raw_v, sv, vlen + 1);
            val_free(vs);

            size_t need = strlen(sk) + strlen(sv) + 8;
            while (len + need + 128 > cap) {
                cap *= 2;
                char *nb = realloc(hdr, cap);
                if (!nb) { free(sv); free(hdr); return -1; }
                hdr = nb;
            }
            len += (size_t)snprintf(hdr + len, cap - len, "%s: %s\r\n", sk, sv);
            free(sv);
        }
    }
    if (len + 128 > cap) {
        cap += 256;
        char *nb = realloc(hdr, cap);
        if (!nb) { free(hdr); return -1; }
        hdr = nb;
    }
    if (!has_cl) len += (size_t)snprintf(hdr + len, cap - len, "Content-Length: %zu\r\n", blen);
    if (!has_conn) len += (size_t)snprintf(hdr + len, cap - len, "Connection: close\r\n");
    len += (size_t)snprintf(hdr + len, cap - len, "\r\n");

    long long w1 = sub_tls_write(handle, hdr, len);
    free(hdr);
    if (w1 < 0) return -1;
    long long w2 = blen > 0 ? sub_tls_write(handle, body, blen) : 0;
    if (w2 < 0) return -1;
    return w1 + w2;
}

static char *https_decode_chunked(const char *src, size_t src_len, size_t *out_len) {
    char *out = malloc(src_len + 1);
    if (!out) { if (out_len) *out_len = 0; return strdup(""); }
    size_t pos = 0, w = 0;
    while (pos < src_len) {
        const char *line_end = memchr(src + pos, '\n', src_len - pos);
        if (!line_end) break;
        size_t llen = (size_t)(line_end - (src + pos));
        char size_buf[32];
        size_t cl = llen < sizeof(size_buf) - 1 ? llen : sizeof(size_buf) - 1;
        memcpy(size_buf, src + pos, cl);
        size_buf[cl] = '\0';
        char *semi = strchr(size_buf, ';');
        if (semi) *semi = '\0';
        unsigned long chunk_sz = strtoul(size_buf, NULL, 16);
        pos += llen + 1;
        if (chunk_sz == 0) break;
        if (pos + chunk_sz > src_len) chunk_sz = (unsigned long)(src_len - pos);
        memcpy(out + w, src + pos, chunk_sz);
        w += chunk_sz;
        pos += chunk_sz;
        if (pos < src_len && src[pos] == '\r') pos++;
        if (pos < src_len && src[pos] == '\n') pos++;
    }
    out[w] = '\0';
    if (out_len) *out_len = w;
    return out;
}

static SubVal sub_exec_argv(SubArray *argv_arr) {
    int argc = argv_arr ? argv_arr->count : 0;
    if (argc < 1) {
        runtime_error("exec_argv requires a non-empty array");
        return NULL_VAL;
    }
    char **c_argv = calloc((size_t)argc + 1, sizeof(char *));
    if (!c_argv) {
        runtime_error("exec_argv: out of memory");
        return NULL_VAL;
    }
    for (int i = 0; i < argc; i++) {
        SubVal sv = val_to_str(argv_arr->items[i]);
        c_argv[i] = strdup(sv.sv ? sv.sv : "");
        val_free(sv);
        if (!c_argv[i]) {
            for (int j = 0; j < i; j++) free(c_argv[j]);
            free(c_argv);
            runtime_error("exec_argv: out of memory");
            return NULL_VAL;
        }
    }
    c_argv[argc] = NULL;
    if (!c_argv[0][0]) {
        for (int i = 0; i < argc; i++) free(c_argv[i]);
        free(c_argv);
        runtime_error("exec_argv: empty executable name");
        return NULL_VAL;
    }

#ifdef _WIN32
    intptr_t rc = _spawnvp(_P_WAIT, c_argv[0], (const char *const *)c_argv);
    int code = (rc < 0) ? 127 : (int)rc;
    char *out_buf = strdup("");
    char *err_buf = strdup(rc < 0 ? strerror(errno) : "");
#else
    int out_p[2] = {-1, -1}, err_p[2] = {-1, -1};
    if (pipe(out_p) != 0 || pipe(err_p) != 0) {
        if (out_p[0] >= 0) close(out_p[0]);
        if (out_p[1] >= 0) close(out_p[1]);
        if (err_p[0] >= 0) close(err_p[0]);
        if (err_p[1] >= 0) close(err_p[1]);
        for (int i = 0; i < argc; i++) free(c_argv[i]);
        free(c_argv);
        runtime_error("exec_argv: pipe failed: %s", strerror(errno));
        return NULL_VAL;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        for (int i = 0; i < argc; i++) free(c_argv[i]);
        free(c_argv);
        runtime_error("exec_argv: fork failed: %s", strerror(errno));
        return NULL_VAL;
    }
    if (pid == 0) {
        dup2(out_p[1], STDOUT_FILENO);
        dup2(err_p[1], STDERR_FILENO);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        execvp(c_argv[0], c_argv);
        const char *msg = strerror(errno);
        if (msg) {
            ssize_t u1 = write(STDERR_FILENO, msg, strlen(msg));
            ssize_t u2 = write(STDERR_FILENO, "\n", 1);
            (void)u1; (void)u2;
        }
        _exit(127);
    }
    close(out_p[1]);
    close(err_p[1]);

    size_t ocap = 4096, olen = 0, ecap = 4096, elen = 0;
    const size_t max_cap = 16 * 1024 * 1024;
    char *out_buf = malloc(ocap);
    char *err_buf = malloc(ecap);
    int ofd = out_p[0], efd = err_p[0];
    while ((ofd >= 0 || efd >= 0) && out_buf && err_buf) {
        fd_set rfds;
        FD_ZERO(&rfds);
        int maxfd = -1;
        if (ofd >= 0) { FD_SET(ofd, &rfds); if (ofd > maxfd) maxfd = ofd; }
        if (efd >= 0) { FD_SET(efd, &rfds); if (efd > maxfd) maxfd = efd; }
        int rv = select(maxfd + 1, &rfds, NULL, NULL, NULL);
        if (rv < 0) {
            if (errno == EINTR) continue;
            break;
        }
        char tmp[4096];
        if (ofd >= 0 && FD_ISSET(ofd, &rfds)) {
            ssize_t n = read(ofd, tmp, sizeof(tmp));
            if (n <= 0) { close(ofd); ofd = -1; }
            else if (olen < max_cap) {
                size_t take = (size_t)n;
                if (olen + take > max_cap) take = max_cap - olen;
                while (olen + take + 1 > ocap) {
                    ocap *= 2;
                    char *nb = realloc(out_buf, ocap);
                    if (!nb) { free(out_buf); out_buf = NULL; break; }
                    out_buf = nb;
                }
                if (out_buf) { memcpy(out_buf + olen, tmp, take); olen += take; }
            }
        }
        if (efd >= 0 && FD_ISSET(efd, &rfds)) {
            ssize_t n = read(efd, tmp, sizeof(tmp));
            if (n <= 0) { close(efd); efd = -1; }
            else if (elen < max_cap) {
                size_t take = (size_t)n;
                if (elen + take > max_cap) take = max_cap - elen;
                while (elen + take + 1 > ecap) {
                    ecap *= 2;
                    char *nb = realloc(err_buf, ecap);
                    if (!nb) { free(err_buf); err_buf = NULL; break; }
                    err_buf = nb;
                }
                if (err_buf) { memcpy(err_buf + elen, tmp, take); elen += take; }
            }
        }
    }
    if (ofd >= 0) close(ofd);
    if (efd >= 0) close(efd);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : (WIFSIGNALED(st) ? 128 + WTERMSIG(st) : st);
    if (out_buf) out_buf[olen] = '\0'; else out_buf = strdup("");
    if (err_buf) err_buf[elen] = '\0'; else err_buf = strdup("");
#endif

    for (int i = 0; i < argc; i++) free(c_argv[i]);
    free(c_argv);

    SubVal result = make_object_val();
    object_set(result.obj, "code", make_int(code));
    object_set(result.obj, "out", (SubVal){VAL_STRING, {.sv = out_buf}, NULL});
    object_set(result.obj, "err", (SubVal){VAL_STRING, {.sv = err_buf}, NULL});
    object_set(result.obj, "ok", make_bool(code == 0));
    return result;
}

static int https_parse_url_parts(const char *url, int *is_https_out,
                                 char *host_out, size_t host_cap,
                                 int *port_out, char *path_out, size_t path_cap) {
    if (!url || !*url) return 0;
    int is_https = 0;
    const char *rest = NULL;
    if (strncmp(url, "https://", 8) == 0) { is_https = 1; rest = url + 8; }
    else if (strncmp(url, "http://", 7) == 0) { is_https = 0; rest = url + 7; }
    else return 0;

    const char *slash = strchr(rest, '/');
    const char *qmark = strchr(rest, '?');
    const char *hp_end = rest + strlen(rest);
    if (slash && slash < hp_end) hp_end = slash;
    if (qmark && qmark < hp_end) hp_end = qmark;
    size_t hp_len = (size_t)(hp_end - rest);
    if (hp_len == 0 || hp_len >= host_cap) return 0;

    char hostport[256];
    if (hp_len >= sizeof(hostport)) return 0;
    memcpy(hostport, rest, hp_len);
    hostport[hp_len] = '\0';

    int port = is_https ? 443 : 80;
    char *colon = strrchr(hostport, ':');
    if (colon) {
        *colon = '\0';
        port = atoi(colon + 1);
    }
    if (!hostport[0] || port <= 0 || port > 65535) return 0;
    snprintf(host_out, host_cap, "%s", hostport);
    *is_https_out = is_https;
    *port_out = port;
    if (*hp_end == '/') {
        snprintf(path_out, path_cap, "%s", hp_end);
    } else if (*hp_end == '?') {
        snprintf(path_out, path_cap, "/%s", hp_end);
    } else {
        snprintf(path_out, path_cap, "/");
    }
    return 1;
}

static int https_resolve_redirect(const char *cur_url, const char *location,
                                  char *out_url, size_t out_cap, int *cross_origin_out) {
    if (!cur_url || !location || !*location || !out_url || out_cap < 16) return 0;
    for (const char *p = location; *p; p++) {
        if (*p == '\r' || *p == '\n') return 0;
    }
    int cur_https = 0, cur_port = 0;
    char cur_host[256], cur_path[2048];
    if (!https_parse_url_parts(cur_url, &cur_https, cur_host, sizeof(cur_host),
                               &cur_port, cur_path, sizeof(cur_path))) return 0;

    if (strncmp(location, "https://", 8) == 0 || strncmp(location, "http://", 7) == 0) {
        if (strlen(location) >= out_cap) return 0;
        snprintf(out_url, out_cap, "%s", location);
    } else if (strncmp(location, "//", 2) == 0) {
        int n = snprintf(out_url, out_cap, "%s:%s", cur_https ? "https" : "http", location);
        if (n <= 0 || (size_t)n >= out_cap) return 0;
    } else if (location[0] == '/') {
        int defp = cur_https ? 443 : 80;
        int n = (cur_port == defp)
            ? snprintf(out_url, out_cap, "%s://%s%s", cur_https ? "https" : "http", cur_host, location)
            : snprintf(out_url, out_cap, "%s://%s:%d%s", cur_https ? "https" : "http", cur_host, cur_port, location);
        if (n <= 0 || (size_t)n >= out_cap) return 0;
    } else {
        /* Reject non-http(s) schemes like file://, javascript:, ftp:// */
        const char *col = strchr(location, ':');
        const char *sl = strchr(location, '/');
        if (col && (!sl || col < sl)) return 0;
        char dir[2048];
        snprintf(dir, sizeof(dir), "%s", cur_path);
        char *last_sl = strrchr(dir, '/');
        if (last_sl) last_sl[1] = '\0';
        else snprintf(dir, sizeof(dir), "/");
        int defp = cur_https ? 443 : 80;
        int n = (cur_port == defp)
            ? snprintf(out_url, out_cap, "%s://%s%s%s", cur_https ? "https" : "http", cur_host, dir, location)
            : snprintf(out_url, out_cap, "%s://%s:%d%s%s", cur_https ? "https" : "http", cur_host, cur_port, dir, location);
        if (n <= 0 || (size_t)n >= out_cap) return 0;
    }

    int new_https = 0, new_port = 0;
    char new_host[256], new_path[2048];
    if (!https_parse_url_parts(out_url, &new_https, new_host, sizeof(new_host),
                               &new_port, new_path, sizeof(new_path))) return 0;
    if (cross_origin_out) {
        *cross_origin_out = (new_https != cur_https || new_port != cur_port ||
                             strcasecmp(new_host, cur_host) != 0) ? 1 : 0;
    }
    return 1;
}

static size_t https_find_header_end(const char *buf, size_t len, size_t *sep_out) {
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            *sep_out = 4;
            return i;
        }
    }
    for (size_t i = 0; i + 1 < len; i++) {
        if (buf[i] == '\n' && buf[i + 1] == '\n') {
            *sep_out = 2;
            return i;
        }
    }
    *sep_out = 0;
    return SIZE_MAX;
}

static SubVal sub_https_request(const char *method, const char *url, SubObject *headers,
                                const char *body, int verify, const char *ca_path) {
    if (!method || !*method || !url || !*url) return NULL_VAL;
    char cur_url[4096];
    snprintf(cur_url, sizeof(cur_url), "%s", url);
    char cur_method[32];
    sub_tls_sanitize_header_str(method, cur_method, sizeof(cur_method));
    if (!cur_method[0]) snprintf(cur_method, sizeof(cur_method), "GET");
    const char *cur_body = body ? body : "";
    int strip_auth = 0;

    for (int hop = 0; hop <= 5; hop++) {
        int is_https = 0, port = 0;
        char host[256], path[2048];
        if (!https_parse_url_parts(cur_url, &is_https, host, sizeof(host),
                                   &port, path, sizeof(path))) return NULL_VAL;

        char safe_path[2048];
        sub_tls_sanitize_header_str(path, safe_path, sizeof(safe_path));

        int conn = is_https ? sub_tls_connect(host, port, verify, ca_path)
                            : (int)sub_tcp_connect(host, port);
        if (conn < (is_https ? 1 : 0)) return NULL_VAL;

        size_t blen = strlen(cur_body);
        size_t rcap = 1024, rlen = 0;
        char *req_buf = malloc(rcap);
        if (!req_buf) {
            if (is_https) sub_tls_close(conn); else sub_tcp_close(conn);
            return NULL_VAL;
        }
        int default_port = is_https ? 443 : 80;
        if (port == default_port) {
            rlen = (size_t)snprintf(req_buf, rcap, "%s %s HTTP/1.1\r\nHost: %s\r\n", cur_method, safe_path, host);
        } else {
            rlen = (size_t)snprintf(req_buf, rcap, "%s %s HTTP/1.1\r\nHost: %s:%d\r\n", cur_method, safe_path, host, port);
        }

        int has_ua = 0, has_conn = 0, has_cl = 0;
        if (headers) {
            for (int i = 0; i < headers->count; i++) {
                const char *k = headers->keys[i];
                if (!k || !*k) continue;
                char sk[256];
                sub_tls_sanitize_header_str(k, sk, sizeof(sk));
                if (!sk[0] || strchr(sk, ':') || strcasecmp(sk, "Host") == 0) continue;
                if (strip_auth && (strcasecmp(sk, "Authorization") == 0 ||
                                   strcasecmp(sk, "Proxy-Authorization") == 0 ||
                                   strcasecmp(sk, "Cookie") == 0)) continue;
                if (strcasecmp(sk, "User-Agent") == 0) has_ua = 1;
                if (strcasecmp(sk, "Connection") == 0) has_conn = 1;
                if (strcasecmp(sk, "Content-Length") == 0) has_cl = 1;
                SubVal vs = val_to_str(headers->values[i]);
                const char *raw_v = vs.sv ? vs.sv : "";
                size_t vl = strlen(raw_v);
                char *sv = malloc(vl + 1);
                if (!sv) { val_free(vs); free(req_buf); if (is_https) sub_tls_close(conn); else sub_tcp_close(conn); return NULL_VAL; }
                sub_tls_sanitize_header_str(raw_v, sv, vl + 1);
                val_free(vs);
                size_t need = strlen(sk) + strlen(sv) + 8;
                while (rlen + need + 128 > rcap) {
                    rcap *= 2;
                    char *nb = realloc(req_buf, rcap);
                    if (!nb) { free(sv); free(req_buf); if (is_https) sub_tls_close(conn); else sub_tcp_close(conn); return NULL_VAL; }
                    req_buf = nb;
                }
                rlen += (size_t)snprintf(req_buf + rlen, rcap - rlen, "%s: %s\r\n", sk, sv);
                free(sv);
            }
        }
        if (rlen + 160 > rcap) {
            rcap += 256;
            char *nb = realloc(req_buf, rcap);
            if (!nb) { free(req_buf); if (is_https) sub_tls_close(conn); else sub_tcp_close(conn); return NULL_VAL; }
            req_buf = nb;
        }
        if (!has_ua) rlen += (size_t)snprintf(req_buf + rlen, rcap - rlen, "User-Agent: SUB-HTTPS/1.0\r\n");
        if (!has_conn) rlen += (size_t)snprintf(req_buf + rlen, rcap - rlen, "Connection: close\r\n");
        if (!has_cl && blen > 0) rlen += (size_t)snprintf(req_buf + rlen, rcap - rlen, "Content-Length: %zu\r\n", blen);
        rlen += (size_t)snprintf(req_buf + rlen, rcap - rlen, "\r\n");

        long long w1 = is_https ? sub_tls_write(conn, req_buf, rlen) : sub_tcp_write(conn, req_buf, rlen);
        free(req_buf);
        long long w2 = (w1 >= 0 && blen > 0)
            ? (is_https ? sub_tls_write(conn, cur_body, blen) : sub_tcp_write(conn, cur_body, blen))
            : 0;
        if (w1 < 0 || w2 < 0) {
            if (is_https) sub_tls_close(conn); else sub_tcp_close(conn);
            return NULL_VAL;
        }

        char proto[64] = "", cipher[128] = "";
        if (is_https) sub_tls_info(conn, proto, sizeof(proto), cipher, sizeof(cipher));

        size_t cap = 8192, len = 0;
        char *resp = malloc(cap + 1);
        if (!resp) {
            if (is_https) sub_tls_close(conn); else sub_tcp_close(conn);
            return NULL_VAL;
        }
        for (;;) {
            if (len + 4096 > cap) {
                if (cap >= 16 * 1024 * 1024) break;
                cap *= 2;
                char *nb = realloc(resp, cap + 1);
                if (!nb) break;
                resp = nb;
            }
            long long n = 0;
            if (is_https) {
                n = sub_tls_read(conn, resp + len, cap - len);
            } else {
                size_t got = 0;
                char *chunk = sub_tcp_read(conn, (long long)(cap - len), &got);
                if (got > 0) memcpy(resp + len, chunk, got);
                free(chunk);
                n = (long long)got;
            }
            if (n <= 0) break;
            len += (size_t)n;
        }
        resp[len] = '\0';
        if (is_https) sub_tls_close(conn); else sub_tcp_close(conn);
        if (len == 0) { free(resp); return NULL_VAL; }

        size_t sep = 0;
        size_t hdr_end = https_find_header_end(resp, len, &sep);
        if (hdr_end == SIZE_MAX) { free(resp); return NULL_VAL; }

        size_t body_off = hdr_end + sep;
        resp[hdr_end] = '\0';

        char *line_end = strchr(resp, '\n');
        char *hdrs_start = line_end ? (line_end + 1) : (resp + hdr_end);
        if (line_end) {
            if (line_end > resp && line_end[-1] == '\r') line_end[-1] = '\0';
            *line_end = '\0';
        }
        int status = 0;
        char *sp = strchr(resp, ' ');
        if (sp) status = atoi(sp + 1);

        SubVal resp_hdrs = make_object_val();
        int is_chunked = 0;
        long long clen = -1;
        char location[2048] = "";
        char *cur = hdrs_start;
        while (cur < resp + hdr_end && *cur) {
            char *nl = strchr(cur, '\n');
            char *next_cur = nl ? (nl + 1) : (resp + hdr_end);
            if (nl) {
                if (nl > cur && nl[-1] == '\r') nl[-1] = '\0';
                *nl = '\0';
            }
            char *col = strchr(cur, ':');
            if (col) {
                *col = '\0';
                char *k = cur;
                while (*k == ' ' || *k == '\t') k++;
                size_t kl = strlen(k);
                while (kl > 0 && (k[kl - 1] == ' ' || k[kl - 1] == '\t')) k[--kl] = '\0';
                for (size_t i = 0; i < kl; i++) k[i] = (char)tolower((unsigned char)k[i]);
                char *v = col + 1;
                while (*v == ' ' || *v == '\t') v++;
                size_t vl = strlen(v);
                while (vl > 0 && (v[vl - 1] == ' ' || v[vl - 1] == '\t' || v[vl - 1] == '\r')) v[--vl] = '\0';
                object_set(resp_hdrs.obj, k, make_str(v));
                if (strcmp(k, "transfer-encoding") == 0 && strstr(v, "chunked")) is_chunked = 1;
                if (strcmp(k, "content-length") == 0) clen = strtoll(v, NULL, 10);
                if (strcmp(k, "location") == 0) snprintf(location, sizeof(location), "%s", v);
            }
            if (!nl) break;
            cur = next_cur;
        }

        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) &&
            location[0] && hop < 5) {
            char next_url[4096];
            int cross_origin = 0;
            if (https_resolve_redirect(cur_url, location, next_url, sizeof(next_url), &cross_origin)) {
                if (cross_origin) strip_auth = 1;
                if (status == 303 || ((status == 301 || status == 302) && strcasecmp(cur_method, "POST") == 0)) {
                    snprintf(cur_method, sizeof(cur_method), "GET");
                    cur_body = "";
                }
                snprintf(cur_url, sizeof(cur_url), "%s", next_url);
                val_free(resp_hdrs);
                free(resp);
                continue;
            }
        }

        size_t raw_blen = (len > body_off) ? (len - body_off) : 0;
        char *resp_body = NULL;
        if (is_chunked) {
            resp_body = https_decode_chunked(resp + body_off, raw_blen, NULL);
        } else {
            if (clen >= 0 && (size_t)clen < raw_blen) raw_blen = (size_t)clen;
            resp_body = malloc(raw_blen + 1);
            if (resp_body) {
                if (raw_blen > 0) memcpy(resp_body, resp + body_off, raw_blen);
                resp_body[raw_blen] = '\0';
            } else {
                resp_body = strdup("");
            }
        }
        free(resp);

        SubVal out = make_object_val();
        object_set(out.obj, "status", make_int(status));
        object_set(out.obj, "ok", make_bool(status >= 200 && status < 300));
        object_set(out.obj, "headers", resp_hdrs);
        object_set(out.obj, "body", (SubVal){VAL_STRING, {.sv = resp_body}, NULL});
        object_set(out.obj, "protocol", make_str(proto));
        object_set(out.obj, "cipher", make_str(cipher));
        return out;
    }
    return NULL_VAL;
}

static SubVal make_download_result(int ok, int status, long long bytes,
                                   const char *sha256_hex, const char *err_msg) {
    SubVal out = make_object_val();
    object_set(out.obj, "ok", make_bool(ok));
    object_set(out.obj, "status", make_int(status));
    object_set(out.obj, "bytes", make_int(bytes));
    object_set(out.obj, "sha256", make_str(sha256_hex ? sha256_hex : ""));
    object_set(out.obj, "error", make_str(err_msg ? err_msg : ""));
    return out;
}

static SubVal sub_https_download(const char *url, const char *dest_path, SubObject *headers,
                                 int verify, const char *ca_path) {
    if (!url || !*url) return make_download_result(0, 0, 0, "", "empty URL");
    if (!dest_path || !*dest_path) return make_download_result(0, 0, 0, "", "empty destination path");

    char cur_url[4096];
    snprintf(cur_url, sizeof(cur_url), "%s", url);
    int strip_auth = 0;

    for (int hop = 0; hop <= 5; hop++) {
        int is_https = 0, port = 0;
        char host[256], path[2048];
        if (!https_parse_url_parts(cur_url, &is_https, host, sizeof(host),
                                   &port, path, sizeof(path))) {
            return make_download_result(0, 0, 0, "", "invalid http/https URL");
        }
        char safe_path[2048];
        sub_tls_sanitize_header_str(path, safe_path, sizeof(safe_path));

        int conn = is_https ? sub_tls_connect(host, port, verify, ca_path)
                            : (int)sub_tcp_connect(host, port);
        if (conn < (is_https ? 1 : 0)) {
            const char *e = is_https ? sub_tls_last_error() : "TCP connect failed";
            return make_download_result(0, 0, 0, "", (e && *e) ? e : "connect failed");
        }

        size_t rcap = 1024, rlen = 0;
        char *req_buf = malloc(rcap);
        if (!req_buf) {
            if (is_https) sub_tls_close(conn); else sub_tcp_close(conn);
            return make_download_result(0, 0, 0, "", "out of memory");
        }
        int default_port = is_https ? 443 : 80;
        if (port == default_port) {
            rlen = (size_t)snprintf(req_buf, rcap, "GET %s HTTP/1.1\r\nHost: %s\r\n", safe_path, host);
        } else {
            rlen = (size_t)snprintf(req_buf, rcap, "GET %s HTTP/1.1\r\nHost: %s:%d\r\n", safe_path, host, port);
        }

        int has_ua = 0, has_conn = 0;
        if (headers) {
            for (int i = 0; i < headers->count; i++) {
                const char *k = headers->keys[i];
                if (!k || !*k) continue;
                char sk[256];
                sub_tls_sanitize_header_str(k, sk, sizeof(sk));
                if (!sk[0] || strchr(sk, ':') || strcasecmp(sk, "Host") == 0) continue;
                if (strip_auth && (strcasecmp(sk, "Authorization") == 0 ||
                                   strcasecmp(sk, "Proxy-Authorization") == 0 ||
                                   strcasecmp(sk, "Cookie") == 0)) continue;
                if (strcasecmp(sk, "User-Agent") == 0) has_ua = 1;
                if (strcasecmp(sk, "Connection") == 0) has_conn = 1;
                SubVal vs = val_to_str(headers->values[i]);
                const char *raw_v = vs.sv ? vs.sv : "";
                size_t vl = strlen(raw_v);
                char *sv = malloc(vl + 1);
                if (!sv) { val_free(vs); free(req_buf); if (is_https) sub_tls_close(conn); else sub_tcp_close(conn); return make_download_result(0, 0, 0, "", "out of memory"); }
                sub_tls_sanitize_header_str(raw_v, sv, vl + 1);
                val_free(vs);
                size_t need = strlen(sk) + strlen(sv) + 8;
                while (rlen + need + 128 > rcap) {
                    rcap *= 2;
                    char *nb = realloc(req_buf, rcap);
                    if (!nb) { free(sv); free(req_buf); if (is_https) sub_tls_close(conn); else sub_tcp_close(conn); return make_download_result(0, 0, 0, "", "out of memory"); }
                    req_buf = nb;
                }
                rlen += (size_t)snprintf(req_buf + rlen, rcap - rlen, "%s: %s\r\n", sk, sv);
                free(sv);
            }
        }
        if (rlen + 128 > rcap) {
            rcap += 256;
            char *nb = realloc(req_buf, rcap);
            if (!nb) { free(req_buf); if (is_https) sub_tls_close(conn); else sub_tcp_close(conn); return make_download_result(0, 0, 0, "", "out of memory"); }
            req_buf = nb;
        }
        if (!has_ua) rlen += (size_t)snprintf(req_buf + rlen, rcap - rlen, "User-Agent: SUB-HTTPS/1.0\r\n");
        if (!has_conn) rlen += (size_t)snprintf(req_buf + rlen, rcap - rlen, "Connection: close\r\n");
        rlen += (size_t)snprintf(req_buf + rlen, rcap - rlen, "\r\n");

        long long w1 = is_https ? sub_tls_write(conn, req_buf, rlen) : sub_tcp_write(conn, req_buf, rlen);
        free(req_buf);
        if (w1 < 0) {
            if (is_https) sub_tls_close(conn); else sub_tcp_close(conn);
            return make_download_result(0, 0, 0, "", "request send failed");
        }

        size_t cap = 16384, len = 0;
        const size_t max_dl = 64 * 1024 * 1024;
        char *resp = malloc(cap + 1);
        if (!resp) {
            if (is_https) sub_tls_close(conn); else sub_tcp_close(conn);
            return make_download_result(0, 0, 0, "", "out of memory");
        }
        for (;;) {
            if (len + 8192 > cap) {
                if (cap >= max_dl) break;
                size_t ncap = cap * 2;
                if (ncap > max_dl) ncap = max_dl;
                char *nb = realloc(resp, ncap + 1);
                if (!nb) break;
                resp = nb;
                cap = ncap;
            }
            long long n = 0;
            if (is_https) {
                n = sub_tls_read(conn, resp + len, cap - len);
            } else {
                size_t got = 0;
                char *chunk = sub_tcp_read(conn, (long long)(cap - len), &got);
                if (got > 0) memcpy(resp + len, chunk, got);
                free(chunk);
                n = (long long)got;
            }
            if (n <= 0) break;
            len += (size_t)n;
        }
        resp[len] = '\0';
        if (is_https) sub_tls_close(conn); else sub_tcp_close(conn);
        if (len == 0) { free(resp); return make_download_result(0, 0, 0, "", "empty response"); }

        size_t sep = 0;
        size_t hdr_end = https_find_header_end(resp, len, &sep);
        if (hdr_end == SIZE_MAX) { free(resp); return make_download_result(0, 0, 0, "", "malformed HTTP response"); }

        size_t body_off = hdr_end + sep;
        resp[hdr_end] = '\0';

        char *line_end = strchr(resp, '\n');
        char *hdrs_start = line_end ? (line_end + 1) : (resp + hdr_end);
        if (line_end) {
            if (line_end > resp && line_end[-1] == '\r') line_end[-1] = '\0';
            *line_end = '\0';
        }
        int status = 0;
        char *sp = strchr(resp, ' ');
        if (sp) status = atoi(sp + 1);

        int is_chunked = 0;
        long long clen = -1;
        char location[2048] = "";
        char *cur = hdrs_start;
        while (cur < resp + hdr_end && *cur) {
            char *nl = strchr(cur, '\n');
            char *next_cur = nl ? (nl + 1) : (resp + hdr_end);
            if (nl) {
                if (nl > cur && nl[-1] == '\r') nl[-1] = '\0';
                *nl = '\0';
            }
            char *col = strchr(cur, ':');
            if (col) {
                *col = '\0';
                char *k = cur;
                while (*k == ' ' || *k == '\t') k++;
                size_t kl = strlen(k);
                while (kl > 0 && (k[kl - 1] == ' ' || k[kl - 1] == '\t')) k[--kl] = '\0';
                for (size_t i = 0; i < kl; i++) k[i] = (char)tolower((unsigned char)k[i]);
                char *v = col + 1;
                while (*v == ' ' || *v == '\t') v++;
                size_t vl = strlen(v);
                while (vl > 0 && (v[vl - 1] == ' ' || v[vl - 1] == '\t' || v[vl - 1] == '\r')) v[--vl] = '\0';
                if (strcmp(k, "transfer-encoding") == 0 && strstr(v, "chunked")) is_chunked = 1;
                if (strcmp(k, "content-length") == 0) clen = strtoll(v, NULL, 10);
                if (strcmp(k, "location") == 0) snprintf(location, sizeof(location), "%s", v);
            }
            if (!nl) break;
            cur = next_cur;
        }

        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) &&
            location[0] && hop < 5) {
            char next_url[4096];
            int cross_origin = 0;
            if (https_resolve_redirect(cur_url, location, next_url, sizeof(next_url), &cross_origin)) {
                if (cross_origin) strip_auth = 1;
                snprintf(cur_url, sizeof(cur_url), "%s", next_url);
                free(resp);
                continue;
            }
        }

        if (status < 200 || status >= 300) {
            free(resp);
            char emsg[64];
            snprintf(emsg, sizeof(emsg), "HTTP status %d", status);
            return make_download_result(0, status, 0, "", emsg);
        }

        size_t raw_blen = (len > body_off) ? (len - body_off) : 0;
        const char *write_ptr = resp + body_off;
        size_t write_len = raw_blen;
        char *decoded = NULL;
        if (is_chunked) {
            decoded = https_decode_chunked(resp + body_off, raw_blen, &write_len);
            write_ptr = decoded;
        } else if (clen >= 0 && (size_t)clen < write_len) {
            write_len = (size_t)clen;
        }

        FILE *fp = fopen(dest_path, "wb");
        if (!fp) {
            free(decoded);
            free(resp);
            return make_download_result(0, status, 0, "", strerror(errno));
        }
        size_t wrote = write_len > 0 ? fwrite(write_ptr, 1, write_len, fp) : 0;
        int cerr = fclose(fp);
        if (wrote != write_len || cerr != 0) {
            free(decoded);
            free(resp);
            return make_download_result(0, status, 0, "", "file write failed");
        }

        char hex[65];
        memset(hex, 0, sizeof(hex));
        sub_fast_sha256_hex((const uint8_t *)(write_len > 0 ? write_ptr : ""), write_len, hex);
        free(decoded);
        free(resp);
        return make_download_result(1, status, (long long)write_len, hex, "");
    }
    return make_download_result(0, 0, 0, "", "too many redirects");
}

/* ================================================================
   Foreign Function Interface (FFI) via dlopen / dlsym (or LoadLibraryA)
   ================================================================ */

typedef struct {
    void *handle;
    int   open;
    int   is_self;
} SubFfiLib;

typedef struct {
    void *ptr;
} SubFfiSym;

typedef struct {
    ASTNode *decl;
    void    *ptr;
} SubFfiBinding;

static SubFfiLib *g_ffi_libs = NULL;
static int        g_ffi_lib_count = 0, g_ffi_lib_cap = 0;
static SubFfiSym *g_ffi_syms = NULL;
static int        g_ffi_sym_count = 0, g_ffi_sym_cap = 0;
static SubFfiBinding *g_ffi_bindings = NULL;
static int        g_ffi_bind_count = 0, g_ffi_bind_cap = 0;
static char       g_ffi_err[512] = "";

static void ffi_set_err(const char *msg) {
    snprintf(g_ffi_err, sizeof(g_ffi_err), "%s", msg ? msg : "");
}

static const char *sub_ffi_last_error(void) {
    return g_ffi_err;
}

static long long sub_ffi_open(const char *path) {
    void *h = NULL;
#ifndef _WIN32
    dlerror();
    h = dlopen(path, RTLD_LAZY);
    if (!h) {
        const char *e = dlerror();
        ffi_set_err(e ? e : "dlopen failed");
        return -1;
    }
#else
    if (!path || !*path) {
        ffi_set_err("ffi_open(null) not supported on Windows");
        return -1;
    }
    h = LoadLibraryA(path);
    if (!h) {
        ffi_set_err("LoadLibraryA failed");
        return -1;
    }
#endif
    ffi_set_err("");
    if (g_ffi_lib_count >= g_ffi_lib_cap) {
        int ncap = g_ffi_lib_cap ? g_ffi_lib_cap * 2 : 16;
        g_ffi_libs = realloc(g_ffi_libs, (size_t)ncap * sizeof(SubFfiLib));
        g_ffi_lib_cap = ncap;
    }
    int idx = g_ffi_lib_count++;
    g_ffi_libs[idx].handle = h;
    g_ffi_libs[idx].open = 1;
    g_ffi_libs[idx].is_self = (path == NULL || path[0] == '\0') ? 1 : 0;
    return (long long)idx;
}

static long long sub_ffi_sym(long long lib_id, const char *name) {
    if (lib_id < 0 || lib_id >= g_ffi_lib_count || !g_ffi_libs[lib_id].open) {
        ffi_set_err("invalid library handle");
        return -1;
    }
    if (!name || !*name) {
        ffi_set_err("empty symbol name");
        return -1;
    }
    void *p = NULL;
#ifndef _WIN32
    dlerror();
    p = dlsym(g_ffi_libs[lib_id].handle, name);
    const char *e = dlerror();
    if (e != NULL) {
        ffi_set_err(e);
        return -1;
    }
#else
    p = GetProcAddress(g_ffi_libs[lib_id].handle, name);
    if (!p) {
        ffi_set_err("GetProcAddress failed");
        return -1;
    }
#endif
    ffi_set_err("");
    if (g_ffi_sym_count >= g_ffi_sym_cap) {
        int ncap = g_ffi_sym_cap ? g_ffi_sym_cap * 2 : 32;
        g_ffi_syms = realloc(g_ffi_syms, (size_t)ncap * sizeof(SubFfiSym));
        g_ffi_sym_cap = ncap;
    }
    int idx = g_ffi_sym_count++;
    g_ffi_syms[idx].ptr = p;
    return (long long)idx;
}

static int sub_ffi_close(long long lib_id) {
    if (lib_id < 0 || lib_id >= g_ffi_lib_count || !g_ffi_libs[lib_id].open)
        return 0;
    if (!g_ffi_libs[lib_id].is_self && g_ffi_libs[lib_id].handle) {
#ifndef _WIN32
        dlclose(g_ffi_libs[lib_id].handle);
#else
        FreeLibrary(g_ffi_libs[lib_id].handle);
#endif
    }
    g_ffi_libs[lib_id].open = 0;
    g_ffi_libs[lib_id].handle = NULL;
    return 1;
}

static intptr_t ffi_arg_as_intptr(SubVal v) {
    switch (v.type) {
        case VAL_INT:    return (intptr_t)v.iv;
        case VAL_BOOL:   return (intptr_t)(v.bv ? 1 : 0);
        case VAL_STRING: return (intptr_t)(v.sv ? v.sv : "");
        case VAL_FLOAT:  return (intptr_t)(long long)v.fv;
        default:         return 0;
    }
}

static double ffi_arg_as_double(SubVal v) {
    switch (v.type) {
        case VAL_FLOAT: return v.fv;
        case VAL_INT:   return (double)v.iv;
        case VAL_BOOL:  return v.bv ? 1.0 : 0.0;
        default:        return 0.0;
    }
}

/* Dispatch a C function pointer with mixed int/ptr and double arguments.
   Supports up to 4 arguments with arbitrary int/float combinations, and up to
   8 integer/pointer/string arguments cleanly across System V, ARM64, and Win64 ABIs. */
static SubVal sub_ffi_invoke(void *fn, DataType ret_type, SubVal *args, int argc) {
    if (!fn) {
        runtime_error("ffi: null symbol");
        return NULL_VAL;
    }
    if (argc < 0) argc = 0;
    if (argc > 8) {
        runtime_error("ffi: at most 8 arguments supported (got %d)", argc);
        return NULL_VAL;
    }

    int has_float = 0;
    int fmask = 0;
    intptr_t ia[8] = {0};
    double da[8] = {0.0};
    for (int i = 0; i < argc; i++) {
        if (args[i].type == VAL_FLOAT) {
            has_float = 1;
            fmask |= (1 << i);
        }
        ia[i] = ffi_arg_as_intptr(args[i]);
        da[i] = ffi_arg_as_double(args[i]);
    }

    if (has_float && argc > 4) {
        runtime_error("ffi: float arguments are supported up to 4 parameters");
        return NULL_VAL;
    }

    intptr_t r_int = 0;
    double r_flt = 0.0;

#define FFI_DISPATCH_RET(PROTO_INT, PROTO_FLT, CALL_EXPR) do { \
    if (ret_type == TYPE_FLOAT) {                              \
        PROTO_FLT _fp;                                         \
        memcpy(&_fp, &fn, sizeof(_fp));                        \
        r_flt = _fp CALL_EXPR;                                 \
    } else {                                                   \
        PROTO_INT _fp;                                         \
        memcpy(&_fp, &fn, sizeof(_fp));                        \
        r_int = _fp CALL_EXPR;                                 \
    }                                                          \
} while (0)

    if (!has_float) {
        typedef intptr_t (*fi8_t)(intptr_t, intptr_t, intptr_t, intptr_t,
                                  intptr_t, intptr_t, intptr_t, intptr_t);
        typedef double   (*ff8_t)(intptr_t, intptr_t, intptr_t, intptr_t,
                                  intptr_t, intptr_t, intptr_t, intptr_t);
        FFI_DISPATCH_RET(fi8_t, ff8_t, (ia[0], ia[1], ia[2], ia[3], ia[4], ia[5], ia[6], ia[7]));
    } else {
        switch (fmask & 0xF) {
            case 0x1: { typedef intptr_t (*i_t)(double, intptr_t, intptr_t, intptr_t); typedef double (*f_t)(double, intptr_t, intptr_t, intptr_t); FFI_DISPATCH_RET(i_t, f_t, (da[0], ia[1], ia[2], ia[3])); break; }
            case 0x2: { typedef intptr_t (*i_t)(intptr_t, double, intptr_t, intptr_t); typedef double (*f_t)(intptr_t, double, intptr_t, intptr_t); FFI_DISPATCH_RET(i_t, f_t, (ia[0], da[1], ia[2], ia[3])); break; }
            case 0x3: { typedef intptr_t (*i_t)(double, double, intptr_t, intptr_t);   typedef double (*f_t)(double, double, intptr_t, intptr_t);   FFI_DISPATCH_RET(i_t, f_t, (da[0], da[1], ia[2], ia[3])); break; }
            case 0x4: { typedef intptr_t (*i_t)(intptr_t, intptr_t, double, intptr_t); typedef double (*f_t)(intptr_t, intptr_t, double, intptr_t); FFI_DISPATCH_RET(i_t, f_t, (ia[0], ia[1], da[2], ia[3])); break; }
            case 0x5: { typedef intptr_t (*i_t)(double, intptr_t, double, intptr_t);   typedef double (*f_t)(double, intptr_t, double, intptr_t);   FFI_DISPATCH_RET(i_t, f_t, (da[0], ia[1], da[2], ia[3])); break; }
            case 0x6: { typedef intptr_t (*i_t)(intptr_t, double, double, intptr_t);   typedef double (*f_t)(intptr_t, double, double, intptr_t);   FFI_DISPATCH_RET(i_t, f_t, (ia[0], da[1], da[2], ia[3])); break; }
            case 0x7: { typedef intptr_t (*i_t)(double, double, double, intptr_t);     typedef double (*f_t)(double, double, double, intptr_t);     FFI_DISPATCH_RET(i_t, f_t, (da[0], da[1], da[2], ia[3])); break; }
            case 0x8: { typedef intptr_t (*i_t)(intptr_t, intptr_t, intptr_t, double); typedef double (*f_t)(intptr_t, intptr_t, intptr_t, double); FFI_DISPATCH_RET(i_t, f_t, (ia[0], ia[1], ia[2], da[3])); break; }
            case 0x9: { typedef intptr_t (*i_t)(double, intptr_t, intptr_t, double);   typedef double (*f_t)(double, intptr_t, intptr_t, double);   FFI_DISPATCH_RET(i_t, f_t, (da[0], ia[1], ia[2], da[3])); break; }
            case 0xA: { typedef intptr_t (*i_t)(intptr_t, double, intptr_t, double);   typedef double (*f_t)(intptr_t, double, intptr_t, double);   FFI_DISPATCH_RET(i_t, f_t, (ia[0], da[1], ia[2], da[3])); break; }
            case 0xB: { typedef intptr_t (*i_t)(double, double, intptr_t, double);     typedef double (*f_t)(double, double, intptr_t, double);     FFI_DISPATCH_RET(i_t, f_t, (da[0], da[1], ia[2], da[3])); break; }
            case 0xC: { typedef intptr_t (*i_t)(intptr_t, intptr_t, double, double);   typedef double (*f_t)(intptr_t, intptr_t, double, double);   FFI_DISPATCH_RET(i_t, f_t, (ia[0], ia[1], da[2], da[3])); break; }
            case 0xD: { typedef intptr_t (*i_t)(double, intptr_t, double, double);     typedef double (*f_t)(double, intptr_t, double, double);     FFI_DISPATCH_RET(i_t, f_t, (da[0], ia[1], da[2], da[3])); break; }
            case 0xE: { typedef intptr_t (*i_t)(intptr_t, double, double, double);     typedef double (*f_t)(intptr_t, double, double, double);     FFI_DISPATCH_RET(i_t, f_t, (ia[0], da[1], da[2], da[3])); break; }
            default:  { typedef intptr_t (*i_t)(double, double, double, double);       typedef double (*f_t)(double, double, double, double);       FFI_DISPATCH_RET(i_t, f_t, (da[0], da[1], da[2], da[3])); break; }
        }
    }
#undef FFI_DISPATCH_RET

    if (ret_type == TYPE_VOID)   return NULL_VAL;
    if (ret_type == TYPE_FLOAT)  return make_float(r_flt);
    if (ret_type == TYPE_BOOL)   return make_bool(r_int != 0);
    if (ret_type == TYPE_STRING) return make_str(r_int ? (const char *)r_int : "");
    return make_int((long long)r_int);
}

static SubVal sub_ffi_call_id(long long sym_id, DataType ret_type, SubVal *args, int argc) {
    if (sym_id < 0 || sym_id >= g_ffi_sym_count || !g_ffi_syms[sym_id].ptr) {
        runtime_error("ffi: invalid symbol handle %lld", sym_id);
        return NULL_VAL;
    }
    return sub_ffi_invoke(g_ffi_syms[sym_id].ptr, ret_type, args, argc);
}

static void *sub_ffi_lookup_decl(ASTNode *fn_decl) {
    for (int i = g_ffi_bind_count - 1; i >= 0; i--) {
        if (g_ffi_bindings[i].decl == fn_decl) return g_ffi_bindings[i].ptr;
    }
    return NULL;
}

static void sub_ffi_bind_decl(ASTNode *ffi_node, Env *env) {
    if (!ffi_node) return;
    const char *lib_path = (ffi_node->value && ffi_node->value[0] != '\0') ? ffi_node->value : NULL;
    long long lib_id = sub_ffi_open(lib_path);
    if (lib_id < 0) {
        runtime_error("ffi: cannot open library '%s': %s",
                      lib_path ? lib_path : "(self)", sub_ffi_last_error());
        return;
    }
    for (int i = 0; i < ffi_node->child_count; i++) {
        ASTNode *fn = ffi_node->children[i];
        if (!fn || fn->type != AST_FUNCTION_DECL || !fn->value) continue;
        long long sym_id = sub_ffi_sym(lib_id, fn->value);
        if (sym_id < 0) {
            runtime_error("ffi: symbol '%s' not found in '%s': %s",
                          fn->value, lib_path ? lib_path : "(self)", sub_ffi_last_error());
            return;
        }
        if (g_ffi_bind_count >= g_ffi_bind_cap) {
            int ncap = g_ffi_bind_cap ? g_ffi_bind_cap * 2 : 16;
            g_ffi_bindings = realloc(g_ffi_bindings, (size_t)ncap * sizeof(SubFfiBinding));
            g_ffi_bind_cap = ncap;
        }
        g_ffi_bindings[g_ffi_bind_count].decl = fn;
        g_ffi_bindings[g_ffi_bind_count].ptr  = g_ffi_syms[sym_id].ptr;
        g_ffi_bind_count++;
        SubVal fv = {VAL_FUNC, {.fn = fn}, NULL};
        env_define(env, fn->value, fv);
    }
}

/* ================================================================
   Interpret a Source File
   ================================================================ */

int interpret_source(const char *source, Env *env) {
    if (!source || !env) return 1;

    interp_stack_guard_init();
    interp_clear_abort();

    int ntok;
    Token *toks = lexer_tokenize(source, &ntok);
    if (!toks) return 1;

    ASTNode *ast = parser_parse(toks, ntok);
    if (!ast) {
        lexer_free_tokens(toks, ntok);
        return 1;
    }

    /* Soft semantic check — warnings only for the interpreter */
    if (ast && !semantic_analyze(ast)) {
        fprintf(stderr, "Warning: semantic analysis reported issues (continuing)\n");
    }

    g_provenance_enabled = ast_contains_why(ast);
    Env *prev_active = g_active_env;
    g_active_env = env;
    SubVal top = eval(ast, env);
    g_active_env = prev_active;
    g_provenance_enabled = 0;
    val_free(top);
    int aborted = g_runtime_aborted;
    if (g_exception_thrown) {
        SubVal msg = val_to_str(g_exception);
        fprintf(stderr, "Uncaught exception: %s\n", msg.sv ? msg.sv : "");
        val_free(msg);
        val_free(g_exception);
        g_exception = NULL_VAL;
        g_exception_thrown = 0;
        aborted = 1;
    }

    parser_free_ast(ast);
    lexer_free_tokens(toks, ntok);
    return aborted ? 1 : 0;
}

#if SUB_NET_POSIX
#include <pthread.h>
#endif

/* Run f(arg) on a thread with a large stack. A tree-walking interpreter
   burns kilobytes of C stack per SUB-level recursion, and the main thread
   inherits the process's 8 MiB default - so `fib(30)`-style recursion that
   the compiled backends handle with room to spare died at ~1200 frames.
   A dedicated 256 MiB stack puts the interpreter comfortably past the
   compiled backends' practical limits while the stack guard still reports
   a clean error if something truly unbounded runs. */
int interp_run_on_big_stack(void *(*fn)(void *), void *arg) {
#if SUB_NET_POSIX
    pthread_attr_t attr;
    pthread_t th;
    g_thread_stack_size = (size_t)256 << 20;  /* before create: the worker
                                                 may guard_init immediately */
    if (pthread_attr_init(&attr) == 0 &&
        pthread_attr_setstacksize(&attr, (size_t)256 << 20) == 0 &&
        pthread_create(&th, &attr, fn, arg) == 0) {
        void *ret = NULL;
        pthread_join(th, &ret);
        return ret ? *(int *)ret : 0;
    } else {
        g_thread_stack_size = 0;  /* fell back: budget from RLIMIT_STACK */
    }
    /* fall back to the calling thread if the thread cannot be made */
#endif
    {
        void *ret = fn(arg);
        return ret ? *(int *)ret : 0;
    }
}

int interpret_file(const char *path) {
    interp_stack_guard_init();

    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Error: cannot open file '%s'\n", path);
        return 1;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 1; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return 1; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return 1; }

    char *src = malloc((size_t)sz + 1);
    if (!src) { fclose(f); return 1; }
    size_t read_sz = fread(src, 1, (size_t)sz, f);
    fclose(f);
    if ((long)read_sz != sz) { free(src); return 1; }
    src[read_sz] = '\0';

    int ntok;
    Token *toks = lexer_tokenize(src, &ntok);

    /* Imports in this file resolve relative to it. */
    module_reset();
    module_set_source(path);
    ASTNode *ast = parser_parse(toks, ntok);
    module_set_source(NULL);
    if (!ast) {
        fprintf(stderr, "Error: parsing failed\n");
        free(src); lexer_free_tokens(toks, ntok);
        return 1;
    }

    /* Run semantic analysis as a soft check (warnings only).
       The interpreter performs its own runtime checks, so semantic
       errors (e.g. unknown builtins not registered in the static
       symbol table) should not prevent execution. */
    if (ast && !semantic_analyze(ast)) {
        fprintf(stderr, "Warning: semantic analysis reported issues (continuing)\n");
    }

    int vm_rc = 0;
    if (!vm_try_execute(ast, &vm_rc)) {
        Env *global = env_new(NULL);
        Env *prev_active = g_active_env;
        g_active_env = global;
        SubVal top = eval(ast, global);
        g_active_env = prev_active;
        val_free(top);
        env_free(global);
        if (g_exception_thrown) {
            SubVal msg = val_to_str(g_exception);
            fprintf(stderr, "Uncaught exception: %s\n", msg.sv ? msg.sv : "");
            val_free(msg);
            val_free(g_exception);
            g_exception = NULL_VAL;
            g_exception_thrown = 0;
            vm_rc = 1;
        } else {
            vm_rc = g_runtime_aborted ? 1 : 0;
        }
    }

    /* Reclaim any remaining cyclic container graphs cleanly before exit,
       and shut down any persistent polyglot worker processes. */
    gc_collect_internal();
    foreign_shutdown();

    parser_free_ast(ast);
    lexer_free_tokens(toks, ntok);
    free(src);
    return vm_rc;
}

/* ================================================================
   Bytecode VM Runtime Bridge
   ================================================================ */

void   interp_val_free(SubVal v)                          { val_free(v); }
SubVal interp_val_copy(SubVal v)                          { return val_copy(v); }
SubVal interp_make_array(void)                            { return make_array_val(); }
SubVal interp_make_object(void)                           { return make_object_val(); }
void   interp_array_push(SubArray *arr, SubVal item)      { array_push(arr, item); }
SubVal interp_array_pop(SubArray *arr)                    { return array_pop(arr); }
void   interp_object_set(SubObject *obj, const char *k, SubVal v) { object_set(obj, k, v); }
SubVal interp_object_get(SubObject *obj, const char *k)   { return object_get(obj, k); }
int    interp_object_find(const SubObject *obj, const char *k) { return object_find_index(obj, k); }
SubVal interp_val_to_str(SubVal v)                        { return val_to_str(v); }
void   interp_print_val(SubVal v)                         { print_val(v); }
int    interp_is_truthy(SubVal v)                         { return is_truthy(v); }
int    interp_values_equal(SubVal a, SubVal b)            { return values_equal(a, b); }
SubVal interp_to_number(SubVal v)                         { return to_number(v); }
void   interp_runtime_error_msg(const char *msg)          { runtime_error("%s", msg ? msg : "runtime error"); }

SubVal interp_call_builtin_vals(const char *name, SubVal *args, int argc) {
    Env *env = env_new(NULL);
    ASTNode call;
    memset(&call, 0, sizeof(call));
    call.type = AST_CALL_EXPR;
    call.value = (char *)name;
    call.child_count = argc;

    ASTNode arg_nodes[16];
    ASTNode *arg_ptrs[16];
    ASTNode *dyn_nodes = NULL;
    ASTNode **dyn_ptrs = NULL;
    char names_buf[16][16];

    ASTNode *nodes = arg_nodes;
    ASTNode **ptrs = arg_ptrs;
    if (argc > 16) {
        dyn_nodes = calloc((size_t)argc, sizeof(ASTNode));
        dyn_ptrs  = malloc((size_t)argc * sizeof(ASTNode *));
        nodes = dyn_nodes;
        ptrs  = dyn_ptrs;
    }

    for (int i = 0; i < argc; i++) {
        char nm[24];
        snprintf(nm, sizeof(nm), "__a%d", i);
        env_define(env, nm, args[i]);
        memset(&nodes[i], 0, sizeof(ASTNode));
        nodes[i].type = AST_IDENTIFIER;
        nodes[i].resolved_slot = -1;
        if (argc <= 16) {
            memcpy(names_buf[i], nm, strlen(nm) + 1);
            nodes[i].value = names_buf[i];
        } else {
            nodes[i].value = strdup(nm);
        }
        ptrs[i] = &nodes[i];
    }
    call.children = ptrs;

    SubVal res = eval_call_expr(&call, env);

    if (argc > 16) {
        for (int i = 0; i < argc; i++) free(dyn_nodes[i].value);
        free(dyn_nodes);
        free(dyn_ptrs);
    }
    env_free(env);
    return res;
}

SubVal interp_call_method_vals(SubVal receiver, const char *method,
                               SubVal *args, int argc) {
    Env *env = env_new(NULL);
    ASTNode call;
    memset(&call, 0, sizeof(call));
    call.type = AST_CALL_EXPR;
    call.child_count = argc;

    ASTNode arg_nodes[16];
    ASTNode *arg_ptrs[16];
    ASTNode *dyn_nodes = NULL;
    ASTNode **dyn_ptrs = NULL;
    char names_buf[16][16];

    ASTNode *nodes = arg_nodes;
    ASTNode **ptrs = arg_ptrs;
    if (argc > 16) {
        dyn_nodes = calloc((size_t)argc, sizeof(ASTNode));
        dyn_ptrs  = malloc((size_t)argc * sizeof(ASTNode *));
        nodes = dyn_nodes;
        ptrs  = dyn_ptrs;
    }

    for (int i = 0; i < argc; i++) {
        char nm[24];
        snprintf(nm, sizeof(nm), "__a%d", i);
        env_define(env, nm, args[i]);
        memset(&nodes[i], 0, sizeof(ASTNode));
        nodes[i].type = AST_IDENTIFIER;
        nodes[i].resolved_slot = -1;
        if (argc <= 16) {
            memcpy(names_buf[i], nm, strlen(nm) + 1);
            nodes[i].value = names_buf[i];
        } else {
            nodes[i].value = strdup(nm);
        }
        ptrs[i] = &nodes[i];
    }
    call.children = ptrs;

    SubVal res = NULL_VAL;
    if (receiver.type == VAL_STRING) {
        res = eval_string_method(receiver.sv, method, &call, env);
    } else if (receiver.type == VAL_ARRAY && receiver.arr) {
        res = eval_array_method(receiver.arr, method, &call, env);
    } else {
        runtime_error("cannot call method '%s' on %s",
                      method ? method : "(null)", type_name(receiver.type));
    }

    if (argc > 16) {
        for (int i = 0; i < argc; i++) free(dyn_nodes[i].value);
        free(dyn_nodes);
        free(dyn_ptrs);
    }
    env_free(env);
    return res;
}

