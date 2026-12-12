/* ========================================
   SUB Language Code Generator - REAL IMPLEMENTATION
   Actually processes AST and generates working code
   File: codegen.c
   ======================================== */

#define _GNU_SOURCE
#include "sub_compiler.h"
#include "codegen_infer.h"
#include "codegen_globals.h"
#include "codegen_db.h"
#include "codegen_json.h"
#include "windows_compat.h"
#include <stdarg.h>

/* Optimization Context */
typedef struct {
    bool has_main;
    int function_count;
    bool optimized;
} OptimizationContext;

/* String Builder for code generation */
typedef struct {
    char *buffer;
    size_t size;
    size_t capacity;
} StringBuilder;

static StringBuilder* sb_create(void) {
    StringBuilder *sb = malloc(sizeof(StringBuilder));
    if (!sb) return NULL;
    sb->capacity = 4096;
    sb->size = 0;
    sb->buffer = malloc(sb->capacity);
    if (!sb->buffer) {
        free(sb);
        return NULL;
    }
    sb->buffer[0] = '\0';
    return sb;
}

static void sb_append(StringBuilder *sb, const char *fmt, ...) {
    if (!sb || !fmt) return;
    va_list args;
    va_start(args, fmt);
    size_t avail = sb->capacity - sb->size;
    va_list args_copy;
    va_copy(args_copy, args);
    int needed = vsnprintf(sb->buffer + sb->size, avail, fmt, args_copy);
    va_end(args_copy);
    if (needed < 0) { va_end(args); return; }
    if ((size_t)needed < avail) {
        sb->size += (size_t)needed;
        va_end(args);
        return;
    }
    while (sb->size + (size_t)needed + 1 > sb->capacity) {
        size_t new_cap = sb->capacity * 2;
        if (new_cap <= sb->capacity) { va_end(args); return; }
        sb->capacity = new_cap;
        char *new_buffer = realloc(sb->buffer, sb->capacity);
        if (!new_buffer) { va_end(args); return; }
        sb->buffer = new_buffer;
    }
    vsnprintf(sb->buffer + sb->size, (size_t)needed + 1, fmt, args);
    sb->size += (size_t)needed;
    va_end(args);
}

static void sb_append_raw(void *ctx, const char *s) {
    StringBuilder *sb = (StringBuilder *)ctx;
    if (!sb || !s) return;
    size_t len = strlen(s);
    if (len == 0) return;
    while (sb->size + len + 1 > sb->capacity) {
        size_t new_cap = sb->capacity * 2;
        if (new_cap <= sb->capacity) return;
        char *nb = realloc(sb->buffer, new_cap);
        if (!nb) return;
        sb->buffer = nb;
        sb->capacity = new_cap;
    }
    memcpy(sb->buffer + sb->size, s, len);
    sb->size += len;
    sb->buffer[sb->size] = '\0';
}

static char* sb_to_string(StringBuilder *sb) {
    if (!sb) return NULL;
    char *result = sb->buffer;
    free(sb);
    return result;
}

/* Escape a string literal for safe inclusion in generated C code */
static char* escape_c_string_literal(const char *raw) {
    if (!raw) return strdup("");
    size_t len = strlen(raw);
    /* Worst case: every char needs escaping (\xNN) = 4 bytes per char + 1 null */
    char *escaped = malloc(len * 4 + 1);
    if (!escaped) return strdup("");
    size_t out = 0;
    for (size_t i = 0; i < len && out < len * 4; i++) {
        switch ((unsigned char)raw[i]) {
            case '\n': escaped[out++] = '\\'; escaped[out++] = 'n'; break;
            case '\t': escaped[out++] = '\\'; escaped[out++] = 't'; break;
            case '\r': escaped[out++] = '\\'; escaped[out++] = 'r'; break;
            case '\\': escaped[out++] = '\\'; escaped[out++] = '\\'; break;
            case '"':  escaped[out++] = '\\'; escaped[out++] = '"';  break;
            case '\0': escaped[out++] = '\\'; escaped[out++] = '0';  break;
            default:
                /* Pass through printable ASCII and common UTF-8 continuation bytes */
                if ((unsigned char)raw[i] >= 32 && (unsigned char)raw[i] < 127) {
                    escaped[out++] = raw[i];
                } else if ((unsigned char)raw[i] >= 0x80) {
                    /* Pass through UTF-8 bytes as-is */
                    escaped[out++] = raw[i];
                } else {
                    /* Escape other control characters */
                    snprintf(escaped + out, 5, "\\x%02x", (unsigned char)raw[i]);
                    out += 4;
                }
                break;
        }
    }
    escaped[out] = '\0';
    return escaped;
}

/* Forward declarations */
static void generate_node(StringBuilder *sb, ASTNode *node, int indent);
static void generate_expression(StringBuilder *sb, ASTNode *node);
static int join_elem_kind(ASTNode *arr);
static void optimize_remove_dead_code(ASTNode *node);
static bool is_node_pure(ASTNode *node);
static void optimize_constant_folding(ASTNode *node);

static ASTNode *g_program_ast = NULL;
static int g_loop_seq = 0;

static ASTNode **g_fn_hash = NULL;
static int g_fn_hash_cap = 0;

static unsigned fn_hash_str(const char *s) {
    unsigned h = 2166136261U;
    while (*s) h = (h ^ (unsigned char)*s++) * 16777619U;
    return h;
}

static ASTNode **g_ffi_fn_decls = NULL;
static int g_ffi_fn_decl_count = 0;

static int is_ffi_fn_decl(ASTNode *fn) {
    if (!fn) return 0;
    for (int i = 0; i < g_ffi_fn_decl_count; i++) {
        if (g_ffi_fn_decls[i] == fn) return 1;
    }
    return 0;
}

static void fn_hash_rebuild(ASTNode *ast) {
    free(g_fn_hash);
    g_fn_hash = NULL;
    g_fn_hash_cap = 0;
    free(g_ffi_fn_decls);
    g_ffi_fn_decls = NULL;
    g_ffi_fn_decl_count = 0;
    if (!ast) return;
    ASTNode *first = ast->body ? ast->body
                   : (ast->children && ast->child_count > 0 ? ast->children[0] : ast->left);
    int count = 0;
    int ffi_count = 0;
    for (ASTNode *s = first; s; s = s->next) {
        if (s->type == AST_FUNCTION_DECL && s->value) count++;
        else if (s->type == AST_FFI_DECL) {
            for (int i = 0; i < s->child_count; i++)
                if (s->children[i] && s->children[i]->type == AST_FUNCTION_DECL && s->children[i]->value) {
                    count++;
                    ffi_count++;
                }
        }
    }
    if (ffi_count > 0) {
        g_ffi_fn_decls = malloc((size_t)ffi_count * sizeof(ASTNode *));
    }
    if (count == 0) return;
    int cap = 16;
    while (cap < count * 2) cap *= 2;
    g_fn_hash = calloc((size_t)cap, sizeof(ASTNode *));
    if (!g_fn_hash) return;
    g_fn_hash_cap = cap;
    for (ASTNode *s = first; s; s = s->next) {
        if (s->type == AST_FUNCTION_DECL && s->value) {
            unsigned h = fn_hash_str(s->value) & (unsigned)(cap - 1);
            while (g_fn_hash[h]) {
                if (strcmp(g_fn_hash[h]->value, s->value) == 0) break;
                h = (h + 1) & (unsigned)(cap - 1);
            }
            g_fn_hash[h] = s;
        } else if (s->type == AST_FFI_DECL) {
            for (int i = 0; i < s->child_count; i++) {
                ASTNode *fc = s->children[i];
                if (!fc || fc->type != AST_FUNCTION_DECL || !fc->value) continue;
                if (g_ffi_fn_decls && g_ffi_fn_decl_count < ffi_count) {
                    g_ffi_fn_decls[g_ffi_fn_decl_count++] = fc;
                }
                unsigned h = fn_hash_str(fc->value) & (unsigned)(cap - 1);
                while (g_fn_hash[h]) {
                    if (strcmp(g_fn_hash[h]->value, fc->value) == 0) break;
                    h = (h + 1) & (unsigned)(cap - 1);
                }
                g_fn_hash[h] = fc;
            }
        }
    }
}

static ASTNode *find_fn_decl(const char *name) {
    if (!name) return NULL;
    if (g_fn_hash && g_fn_hash_cap > 0) {
        unsigned h = fn_hash_str(name) & (unsigned)(g_fn_hash_cap - 1);
        while (g_fn_hash[h]) {
            if (strcmp(g_fn_hash[h]->value, name) == 0) return g_fn_hash[h];
            h = (h + 1) & (unsigned)(g_fn_hash_cap - 1);
        }
        return NULL;
    }
    if (!g_program_ast) return NULL;
    for (ASTNode *s = g_program_ast->body ? g_program_ast->body
                      : (g_program_ast->children && g_program_ast->child_count > 0
                         ? g_program_ast->children[0] : g_program_ast->left);
         s; s = s->next) {
        if (s->type == AST_FUNCTION_DECL && s->value && strcmp(s->value, name) == 0)
            return s;
        if (s->type == AST_FFI_DECL) {
            for (int i = 0; i < s->child_count; i++) {
                ASTNode *fc = s->children[i];
                if (fc && fc->type == AST_FUNCTION_DECL && fc->value && strcmp(fc->value, name) == 0)
                    return fc;
            }
        }
    }
    return NULL;
}

static int is_obj_slot_expr(ASTNode *e) {
    if (!e || !e->left) return 0;
    if (e->type != AST_MEMBER_ACCESS && e->type != AST_ARRAY_ACCESS) return 0;
    if (infer_expr_type(e->left) != TYPE_OBJECT) return 0;
    return infer_expr_type(e) == TYPE_GENERIC;
}

static int is_arr_slot_expr(ASTNode *e) {
    if (!e || e->type != AST_ARRAY_ACCESS || !e->left) return 0;
    if (infer_expr_type(e->left) != TYPE_ARRAY) return 0;
    DataType et = infer_elem_type_strict(e->left);
    return et == TYPE_UNKNOWN || et == TYPE_AUTO || et == TYPE_GENERIC;
}

static int is_any_obj_slot_expr(ASTNode *e) {
    if (!e || !e->left) return 0;
    if (infer_expr_type(e->left) != TYPE_OBJECT) return 0;
    if (e->type == AST_ARRAY_ACCESS) return 1;
    if (e->type == AST_MEMBER_ACCESS && e->value &&
        strcmp(e->value, "length") != 0 && strcmp(e->value, "new") != 0)
        return 1;
    return 0;
}

static DataType infer_var_type_by_name(const char *name, DataType fallback) {
    if (!name) return fallback;
    ASTNode probe;
    memset(&probe, 0, sizeof(probe));
    probe.type = AST_IDENTIFIER;
    probe.value = (char *)name;
    probe.data_type = fallback;
    DataType it = infer_expr_type(&probe);
    if (it != TYPE_UNKNOWN && it != TYPE_AUTO && it != TYPE_GENERIC)
        return it;
    return fallback;
}

static int contains_why(ASTNode *node) {
    if (!node) return 0;
    if (node->type == AST_WHY_EXPR) return 1;
    if (contains_why(node->left) || contains_why(node->right) ||
        contains_why(node->condition)) return 1;
    if (node->child_count > 0) {
        for (int i = 0; i < node->child_count; i++)
            if (contains_why(node->children[i])) return 1;
        if (node->body && node->children[0] != node->body)
            if (contains_why(node->body)) return 1;
    } else if (node->body) {
        for (ASTNode *s = node->body; s; s = s->next)
            if (contains_why(s)) return 1;
    }
    return 0;
}

/* Dead Code Elimination */
static bool is_node_pure(ASTNode *node) {
    if (!node) return false;
    
    switch (node->type) {
        case AST_LITERAL:
        case AST_IDENTIFIER:
            return true;
        case AST_BINARY_EXPR:
            return is_node_pure(node->left) && is_node_pure(node->right);
        case AST_UNARY_EXPR:
            return is_node_pure(node->left);
        default:
            return false;
    }
}

static void optimize_remove_dead_code(ASTNode *node) {
    if (!node) return;
    
    switch (node->type) {
        case AST_PROGRAM:
        case AST_BLOCK: {
            if (node->child_count <= 0) break;
            ASTNode **new_children = malloc(sizeof(ASTNode*) * (size_t)node->child_count);
            if (!new_children) break; /* OOM — skip optimization */
            int new_count = 0;
            
            for (int i = 0; i < node->child_count; i++) {
                ASTNode *child = node->children[i];
                
                if (!child) continue;
                
                optimize_remove_dead_code(child);
                
                bool keep = true;
                if (child->type == AST_LITERAL && !is_node_pure(child)) {
                    keep = false;
                }
                
                if (keep && (child->type == AST_VAR_DECL || 
                    child->type == AST_CONST_DECL ||
                    child->type == AST_FUNCTION_DECL ||
                    child->type == AST_ASSIGN_STMT ||
                    child->type == AST_CALL_EXPR ||
                    child->type == AST_RETURN_STMT ||
                    child->type == AST_IF_STMT ||
                    child->type == AST_FOR_STMT ||
                    child->type == AST_WHILE_STMT ||
                    child->type == AST_BLOCK ||
                    child->type == AST_BINARY_EXPR)) {
                    new_children[new_count++] = child;
                }
            }
            
            free(node->children);
            node->children = new_children;
            node->child_count = new_count;
            break;
        }
        default:
            for (int i = 0; i < node->child_count; i++) {
                optimize_remove_dead_code(node->children[i]);
            }
            if (node->left) optimize_remove_dead_code(node->left);
            if (node->right) optimize_remove_dead_code(node->right);
            if (node->condition) optimize_remove_dead_code(node->condition);
            if (node->body) optimize_remove_dead_code(node->body);
            break;
    }
}

static void optimize_constant_folding(ASTNode *node) {
    if (!node) return;
    
    if (node->type == AST_BINARY_EXPR) {
        optimize_constant_folding(node->left);
        optimize_constant_folding(node->right);
        
        if (node->left && node->right && 
            node->left->type == AST_LITERAL && 
            node->right->type == AST_LITERAL) {
            
            if (node->value) {
                char *left_end, *right_end;
                long long left_val = strtoll(node->left->value, &left_end, 10);
                long long right_val = strtoll(node->right->value, &right_end, 10);
                
                if (*left_end == '\0' && *right_end == '\0') {
                    long long result = 0;
                    
                    if (strcmp(node->value, "+") == 0) {
                        result = left_val + right_val;
                    } else if (strcmp(node->value, "-") == 0) {
                        result = left_val - right_val;
                    } else if (strcmp(node->value, "*") == 0) {
                        result = left_val * right_val;
                    } else if (strcmp(node->value, "/") == 0 && right_val != 0) {
                        result = left_val / right_val;
                    } else {
                        return;
                    }
                    
                    char folded_val[32];
                    snprintf(folded_val, sizeof(folded_val), "%lld", result);
                    
                    node->type = AST_LITERAL;
                    free(node->value);
                    node->value = strdup(folded_val);
                    node->data_type = TYPE_INT;

                    parser_free_ast(node->left);
                    parser_free_ast(node->right);
                    node->left = NULL;
                    node->right = NULL;
                }
            }
        }
    } else {
        if (node->left) optimize_constant_folding(node->left);
        if (node->right) optimize_constant_folding(node->right);
        if (node->condition) optimize_constant_folding(node->condition);
        if (node->child_count > 0) {
            for (int i = 0; i < node->child_count; i++) {
                optimize_constant_folding(node->children[i]);
            }
            if (node->body && node->children[0] != node->body)
                optimize_constant_folding(node->body);
        } else if (node->body) {
            for (ASTNode *s = node->body; s; s = s->next)
                optimize_constant_folding(s);
        }
    }
}

/* Optimization stub - can be expanded */
void optimize_c_output(ASTNode *node) {
    if (!node) return;
    
    optimize_constant_folding(node);
    /* optimize_remove_dead_code(node);  -- DISABLED: DCE pass has inverted condition bug */
    (void)optimize_remove_dead_code; /* suppress unused warning */
}

/* Helper to generate indentation */
static void indent_code(StringBuilder *sb, int level) {
    if (!sb || level <= 0) return;
    size_t spaces = (size_t)level * 4;
    while (sb->size + spaces + 1 > sb->capacity) {
        sb->capacity *= 2;
        char *nb = realloc(sb->buffer, sb->capacity);
        if (!nb) return;
        sb->buffer = nb;
    }
    memset(sb->buffer + sb->size, ' ', spaces);
    sb->size += spaces;
    sb->buffer[sb->size] = '\0';
}

static ASTNode* block_first(ASTNode *node) {
    if (!node) return NULL;
    if (node->body) return node->body;
    if (node->children && node->child_count > 0) return node->children[0];
    if (node->left) return node->left;
    return NULL;
}

static const char* sanitize_c_identifier(const char *name, char *buf, size_t buf_sz) {
    if (!name) return "var";
    static const char *c_kw[] = {
        "auto", "break", "case", "char", "const", "continue", "default", "do",
        "double", "else", "enum", "extern", "float", "for", "goto", "if",
        "inline", "int", "long", "register", "restrict", "return", "short",
        "signed", "sizeof", "static", "struct", "switch", "typedef", "union",
        "unsigned", "void", "volatile", "while", "_Alignas", "_Alignof",
        "_Atomic", "_Bool", "_Complex", "_Generic", "_Imaginary", "_Noreturn",
        "_Static_assert", "_Thread_local",
        "dup", "dup2", "truncate", "pipe", "sleep", "select",
        "listen", "bind", "accept", "connect", "socket", "send", "recv",
        "close", "open", "read", "write", NULL
    };
    for (int i = 0; c_kw[i]; i++) {
        if (strcmp(name, c_kw[i]) == 0) {
            snprintf(buf, buf_sz, "sub_%s", name);
            return buf;
        }
    }
    return name;
}

/* Value kind tags shared across SubObject slots and SubArray elements. */
enum {
    GEN_VK_INT = 0,
    GEN_VK_FLOAT = 1,
    GEN_VK_STRING = 2,
    GEN_VK_BOOL = 3,
    GEN_VK_NULL = 4,
    GEN_VK_ARRAY = 5,
    GEN_VK_OBJECT = 6,
    GEN_VK_DYNAMIC = 7
};

static int elem_kind_code(DataType elem) {
    switch (elem) {
    case TYPE_FLOAT:   return GEN_VK_FLOAT;
    case TYPE_STRING:  return GEN_VK_STRING;
    case TYPE_BOOL:    return GEN_VK_BOOL;
    case TYPE_NULL:    return GEN_VK_NULL;
    case TYPE_ARRAY:   return GEN_VK_ARRAY;
    case TYPE_OBJECT:  return GEN_VK_OBJECT;
    case TYPE_GENERIC:
    case TYPE_UNKNOWN:
    case TYPE_AUTO:    return GEN_VK_DYNAMIC;
    default:           return GEN_VK_INT;
    }
}

static int val_kind_code(ASTNode *expr, DataType fallback) {
    if (expr_is_null_literal(expr)) return GEN_VK_NULL;
    DataType t = expr ? infer_expr_type(expr) : fallback;
    if (t == TYPE_UNKNOWN || t == TYPE_AUTO || t == TYPE_GENERIC)
        t = fallback;
    int k = elem_kind_code(t);
    return k == GEN_VK_DYNAMIC ? GEN_VK_INT : k;
}

/* An array/object slot is 64 bits whatever it holds, so a value going in has
   to be spelled as one: a double by its bit pattern, a pointer by intptr_t. */
static void gen_elem_in(StringBuilder *sb, ASTNode *value, DataType elem) {
    if (expr_is_null_literal(value)) {
        sb_append(sb, "0LL");
        return;
    }
    if (elem == TYPE_GENERIC || elem == TYPE_UNKNOWN || elem == TYPE_AUTO) {
        DataType vt = value ? infer_expr_type(value) : TYPE_INT;
        if (vt != TYPE_GENERIC && vt != TYPE_UNKNOWN && vt != TYPE_AUTO)
            elem = vt;
    }
    if (elem == TYPE_FLOAT) {
        sb_append(sb, "sub_bits((double)(");
        generate_expression(sb, value);
        sb_append(sb, "))");
    } else if (elem == TYPE_STRING || elem == TYPE_ARRAY || elem == TYPE_OBJECT) {
        sb_append(sb, "(long long)(intptr_t)(");
        generate_expression(sb, value);
        sb_append(sb, ")");
    } else {
        sb_append(sb, "(long long)(");
        generate_expression(sb, value);
        sb_append(sb, ")");
    }
}

/* ... and coming back out, spelled as whatever it actually is. */
static void gen_elem_out_open(StringBuilder *sb, DataType elem) {
    if (elem == TYPE_FLOAT)       sb_append(sb, "sub_dbl(");
    else if (elem == TYPE_STRING) sb_append(sb, "(char*)(intptr_t)(");
    else if (elem == TYPE_ARRAY)  sb_append(sb, "(SubArray*)(intptr_t)(");
    else if (elem == TYPE_OBJECT) sb_append(sb, "(SubObject*)(intptr_t)(");
    else                          sb_append(sb, "(");
}

/* The C type a loop variable takes when iterating an array of `elem`. */
static const char *elem_c_type(DataType elem) {
    switch (elem) {
    case TYPE_FLOAT:  return "double";
    case TYPE_STRING: return "char *";
    case TYPE_BOOL:   return "bool";
    case TYPE_ARRAY:  return "SubArray *";
    case TYPE_OBJECT: return "SubObject *";
    default:          return "long long";
    }
}

static DataType find_return_type_recursive(ASTNode *node);

static const char *c_type_from_dt(DataType t, int for_param, int for_ret) {
    switch (t) {
    case TYPE_FLOAT:  return "double";
    case TYPE_STRING: return for_param ? "const char*" : "char*";
    case TYPE_BOOL:   return for_param ? "int" : "bool";
    case TYPE_ARRAY:  return "SubArray*";
    case TYPE_OBJECT: return "SubObject*";
    case TYPE_VOID:   return for_ret ? "void" : "long long";
    default:          return "long long";
    }
}

static const char *c_param_type(ASTNode *param) {
    if (!param) return "long long";
    DataType pt = param->data_type;
    if (pt == TYPE_UNKNOWN || pt == TYPE_AUTO || pt == TYPE_NULL)
        pt = infer_var_type_by_name(param->value, pt);
    return c_type_from_dt(pt, 1, 0);
}

static const char *c_fn_ret_type(ASTNode *fn) {
    if (!fn) return "void";
    DataType ft = fn->data_type;
    if (ft == TYPE_UNKNOWN || ft == TYPE_AUTO || ft == TYPE_NULL) {
        ASTNode *prev_fn = infer_enter_function(fn);
        DataType found = find_return_type_recursive(fn->body);
        infer_enter_function(prev_fn);
        if (found != TYPE_UNKNOWN && found != TYPE_AUTO)
            ft = found;
        else if (ft == TYPE_UNKNOWN)
            ft = TYPE_VOID;
        else
            ft = TYPE_INT;
    }
    return c_type_from_dt(ft, 0, 1);
}

static void emit_c_fn_signature_prefixed(StringBuilder *sb, ASTNode *node, const char *prefix) {
    char fn_buf[128];
    const char *fn_name = sanitize_c_identifier(node->value, fn_buf, sizeof(fn_buf));
    sb_append(sb, "%s %s%s(", c_fn_ret_type(node), prefix ? prefix : "", fn_name);
    if (node->child_count == 0) {
        sb_append(sb, "void");
    } else {
        for (int i = 0; i < node->child_count; i++) {
            if (i > 0) sb_append(sb, ", ");
            char pbuf[128];
            const char *pname = node->children[i]->value
                ? sanitize_c_identifier(node->children[i]->value, pbuf, sizeof(pbuf))
                : "arg";
            sb_append(sb, "%s %s", c_param_type(node->children[i]), pname);
        }
    }
    sb_append(sb, ")");
}

static void emit_c_fn_signature(StringBuilder *sb, ASTNode *node) {
    emit_c_fn_signature_prefixed(sb, node, "");
}

static void emit_obj_base_and_key(StringBuilder *sb, ASTNode *slot) {
    sb_append(sb, "(SubObject*)(");
    generate_expression(sb, slot->left);
    sb_append(sb, "), ");
    if (slot->type == AST_MEMBER_ACCESS) {
        char *esc = escape_c_string_literal(slot->value ? slot->value : "");
        sb_append(sb, "\"%s\"", esc);
        free(esc);
    } else if (slot->right && slot->right->type == AST_LITERAL &&
               slot->right->data_type == TYPE_STRING && slot->right->value) {
        char *esc = escape_c_string_literal(slot->right->value);
        sb_append(sb, "\"%s\"", esc);
        free(esc);
    } else {
        sb_append(sb, "(const char*)(");
        generate_expression(sb, slot->right);
        sb_append(sb, ")");
    }
}

static void emit_arr_base_and_idx(StringBuilder *sb, ASTNode *slot) {
    sb_append(sb, "(SubArray*)(");
    generate_expression(sb, slot->left);
    sb_append(sb, "), (long long)(");
    generate_expression(sb, slot->right);
    sb_append(sb, ")");
}

static void gen_truth(StringBuilder *sb, ASTNode *expr) {
    if (!expr) { sb_append(sb, "0"); return; }
    if (is_obj_slot_expr(expr)) {
        sb_append(sb, "sub_obj_truth(");
        emit_obj_base_and_key(sb, expr);
        sb_append(sb, ")");
        return;
    }
    if (is_arr_slot_expr(expr)) {
        sb_append(sb, "sub_array_truth(");
        emit_arr_base_and_idx(sb, expr);
        sb_append(sb, ")");
        return;
    }
    DataType t = infer_expr_type(expr);
    if (t == TYPE_STRING) {
        sb_append(sb, "sub_str_truth((const char*)(");
        generate_expression(sb, expr);
        sb_append(sb, "))");
    } else {
        sb_append(sb, "(");
        generate_expression(sb, expr);
        sb_append(sb, ")");
    }
}

static void gen_as_cstr(StringBuilder *sb, ASTNode *expr) {
    if (!expr || expr_is_null_literal(expr)) {
        sb_append(sb, "sub_strdup(\"null\")");
        return;
    }
    if (is_obj_slot_expr(expr)) {
        sb_append(sb, "sub_obj_gets(");
        emit_obj_base_and_key(sb, expr);
        sb_append(sb, ")");
        return;
    }
    if (is_arr_slot_expr(expr)) {
        sb_append(sb, "sub_array_gets(");
        emit_arr_base_and_idx(sb, expr);
        sb_append(sb, ")");
        return;
    }
    DataType t = infer_expr_type(expr);
    if (t == TYPE_UNKNOWN || t == TYPE_AUTO) t = expr->data_type;
    if (t == TYPE_STRING) {
        sb_append(sb, "sub_strdup(sub_cstr((const char*)(");
        generate_expression(sb, expr);
        sb_append(sb, ")))");
    } else if (t == TYPE_FLOAT) {
        sb_append(sb, "sub_str_from_double((double)(");
        generate_expression(sb, expr);
        sb_append(sb, "))");
    } else if (t == TYPE_BOOL) {
        sb_append(sb, "sub_strdup((");
        generate_expression(sb, expr);
        sb_append(sb, ") ? \"true\" : \"false\")");
    } else if (t == TYPE_ARRAY) {
        sb_append(sb, "sub_array_str((SubArray*)(");
        generate_expression(sb, expr);
        sb_append(sb, "))");
    } else if (t == TYPE_OBJECT) {
        sb_append(sb, "sub_obj_str((SubObject*)(");
        generate_expression(sb, expr);
        sb_append(sb, "))");
    } else if (t == TYPE_NULL) {
        sb_append(sb, "sub_strdup(\"null\")");
    } else {
        sb_append(sb, "sub_str_from_long((long long)(");
        generate_expression(sb, expr);
        sb_append(sb, "))");
    }
}

static void emit_c_converted_expr(StringBuilder *sb, ASTNode *expr, const char *want_ctype) {
    if (!expr) { sb_append(sb, "0"); return; }
    if (expr_is_null_literal(expr)) {
        sb_append(sb, "(%s)0", want_ctype);
        return;
    }
    if (strcmp(want_ctype, "SubObject*") == 0 || strcmp(want_ctype, "SubObject *") == 0) {
        if (is_obj_slot_expr(expr) || infer_expr_type(expr) == TYPE_GENERIC ||
            infer_expr_type(expr) == TYPE_UNKNOWN || infer_expr_type(expr) == TYPE_INT) {
            sb_append(sb, "(SubObject*)(intptr_t)(");
            generate_expression(sb, expr);
            sb_append(sb, ")");
        } else {
            sb_append(sb, "(SubObject*)(");
            generate_expression(sb, expr);
            sb_append(sb, ")");
        }
        return;
    }
    if (strcmp(want_ctype, "SubArray*") == 0 || strcmp(want_ctype, "SubArray *") == 0) {
        if (is_obj_slot_expr(expr) || infer_expr_type(expr) == TYPE_GENERIC ||
            infer_expr_type(expr) == TYPE_UNKNOWN || infer_expr_type(expr) == TYPE_INT) {
            sb_append(sb, "(SubArray*)(intptr_t)(");
            generate_expression(sb, expr);
            sb_append(sb, ")");
        } else {
            sb_append(sb, "(SubArray*)(");
            generate_expression(sb, expr);
            sb_append(sb, ")");
        }
        return;
    }
    if (strcmp(want_ctype, "const char*") == 0 || strcmp(want_ctype, "char*") == 0 ||
        strcmp(want_ctype, "char *") == 0) {
        if (is_obj_slot_expr(expr)) {
            sb_append(sb, "sub_obj_gets(");
            emit_obj_base_and_key(sb, expr);
            sb_append(sb, ")");
        } else if (is_arr_slot_expr(expr)) {
            sb_append(sb, "sub_array_gets(");
            emit_arr_base_and_idx(sb, expr);
            sb_append(sb, ")");
        } else if (infer_expr_type(expr) == TYPE_STRING) {
            generate_expression(sb, expr);
        } else {
            sb_append(sb, "(char*)(intptr_t)(");
            generate_expression(sb, expr);
            sb_append(sb, ")");
        }
        return;
    }
    if (strcmp(want_ctype, "double") == 0 || strcmp(want_ctype, "double ") == 0) {
        if (is_obj_slot_expr(expr)) {
            sb_append(sb, "sub_dbl(sub_obj_get(");
            emit_obj_base_and_key(sb, expr);
            sb_append(sb, "))");
        } else if (is_arr_slot_expr(expr)) {
            sb_append(sb, "sub_array_to_float(");
            emit_arr_base_and_idx(sb, expr);
            sb_append(sb, ")");
        } else {
            sb_append(sb, "(double)(");
            generate_expression(sb, expr);
            sb_append(sb, ")");
        }
        return;
    }
    if (strcmp(want_ctype, "long long") == 0 || strcmp(want_ctype, "long long ") == 0) {
        DataType et = infer_expr_type(expr);
        if (et == TYPE_STRING || et == TYPE_ARRAY || et == TYPE_OBJECT) {
            sb_append(sb, "(long long)(intptr_t)(");
            generate_expression(sb, expr);
            sb_append(sb, ")");
        } else {
            sb_append(sb, "(long long)(");
            generate_expression(sb, expr);
            sb_append(sb, ")");
        }
        return;
    }
    generate_expression(sb, expr);
}

static ASTNode* class_lookup(const char *name);

/* Generate expression code */
static void emit_ffi_args_expr(StringBuilder *sb, ASTNode *arg_node) {
    if (arg_node && arg_node->type == AST_ARRAY_LITERAL) {
        sb_append(sb, "sub_array_of_mixed(%lld", (long long)arg_node->child_count);
        for (int i = 0; i < arg_node->child_count; i++) {
            ASTNode *el = arg_node->children[i];
            if (is_obj_slot_expr(el)) {
                sb_append(sb, ", (int)sub_obj_get_kind(");
                emit_obj_base_and_key(sb, el);
                sb_append(sb, "), sub_obj_get(");
                emit_obj_base_and_key(sb, el);
                sb_append(sb, ")");
            } else {
                DataType vt = el ? infer_expr_type(el) : TYPE_INT;
                sb_append(sb, ", %d, ", val_kind_code(el, TYPE_INT));
                gen_elem_in(sb, el, vt);
            }
        }
        sb_append(sb, ")");
    } else if (arg_node) {
        sb_append(sb, "(SubArray*)(");
        generate_expression(sb, arg_node);
        sb_append(sb, ")");
    } else {
        sb_append(sb, "NULL");
    }
}

static void generate_expression(StringBuilder *sb, ASTNode *node) {
    if (!node) return;
    
    switch (node->type) {
        case AST_LITERAL:
            if (node->value) {
                if (node->data_type == TYPE_STRING) {
                    char *escaped = escape_c_string_literal(node->value);
                    sb_append(sb, "\"%s\"", escaped);
                    free(escaped);
                } else if (node->data_type == TYPE_BOOL) {
                    if (strcmp(node->value, "true") == 0) {
                        sb_append(sb, "true");
                    } else {
                        sb_append(sb, "false");
                    }
                } else if (node->data_type == TYPE_NULL ||
                           strcmp(node->value, "null") == 0 ||
                           strcmp(node->value, "nil") == 0) {
                    sb_append(sb, "NULL");
                } else if (node->value[0] == '0' &&
                           (node->value[1] == 'b' || node->value[1] == 'B' ||
                            node->value[1] == 'o' || node->value[1] == 'O' ||
                            node->value[1] == 'x' || node->value[1] == 'X')) {
                    bool is_f = false;
                    long long iv = 0;
                    if (sub_classify_number_literal(node->value, &is_f, &iv) && !is_f) {
                        sb_append(sb, "((long long)0x%llxULL)", (unsigned long long)iv);
                    } else {
                        sb_append(sb, "%s", node->value);
                    }
                } else {
                    sb_append(sb, "%s", node->value);
                }
            }
            break;
            
        case AST_IDENTIFIER:
            if (node->value) {
                char id_buf[128];
                sb_append(sb, "%s", sanitize_c_identifier(node->value, id_buf, sizeof(id_buf)));
            }
            break;
            
        case AST_BINARY_EXPR:
            if (node->left) {
                DataType lt = infer_expr_type(node->left);
                DataType rt = node->right ? infer_expr_type(node->right) : TYPE_UNKNOWN;
                int l_str = (node->left->data_type == TYPE_STRING || lt == TYPE_STRING);
                int r_str = (node->right && (node->right->data_type == TYPE_STRING || rt == TYPE_STRING));
                int l_slot = is_obj_slot_expr(node->left);
                int r_slot = node->right ? is_obj_slot_expr(node->right) : 0;

                if (node->value && strcmp(node->value, "+") == 0 &&
                    (node->data_type == TYPE_STRING || l_str || r_str)) {
                    sb_append(sb, "sub_str_concat(");
                    gen_as_cstr(sb, node->left);
                    sb_append(sb, ", ");
                    gen_as_cstr(sb, node->right);
                    sb_append(sb, ")");
                } else if (node->value && (strcmp(node->value, "==") == 0 || strcmp(node->value, "!=") == 0) &&
                           (expr_is_null_literal(node->right) || expr_is_null_literal(node->left))) {
                    ASTNode *val_node = expr_is_null_literal(node->right) ? node->left : node->right;
                    int is_eq = (strcmp(node->value, "==") == 0);
                    if (is_any_obj_slot_expr(val_node)) {
                        sb_append(sb, "(sub_obj_is_null(");
                        emit_obj_base_and_key(sb, val_node);
                        sb_append(sb, ") %s 1)", is_eq ? "==" : "!=");
                    } else {
                        sb_append(sb, "((");
                        generate_expression(sb, val_node);
                        sb_append(sb, ") %s 0)", node->value);
                    }
                } else if (node->value && (strcmp(node->value, "==") == 0 || strcmp(node->value, "!=") == 0) &&
                           ((l_slot && r_str) || (r_slot && l_str))) {
                    ASTNode *slot_node = l_slot ? node->left : node->right;
                    ASTNode *str_node  = l_slot ? node->right : node->left;
                    int is_eq = (strcmp(node->value, "==") == 0);
                    sb_append(sb, "(sub_obj_eq_str(");
                    emit_obj_base_and_key(sb, slot_node);
                    sb_append(sb, ", (const char*)(");
                    generate_expression(sb, str_node);
                    sb_append(sb, ")) %s 1)", is_eq ? "==" : "!=");
                } else if (node->value && (l_str || r_str) &&
                           (strcmp(node->value, "==") == 0 || strcmp(node->value, "!=") == 0 ||
                            strcmp(node->value, "<") == 0  || strcmp(node->value, ">") == 0 ||
                            strcmp(node->value, "<=") == 0 || strcmp(node->value, ">=") == 0)) {
                    const char *cop = strcmp(node->value, "==") == 0 ? "== 0" :
                                       strcmp(node->value, "!=") == 0 ? "!= 0" :
                                       strcmp(node->value, "<")  == 0 ? "< 0"  :
                                       strcmp(node->value, ">")  == 0 ? "> 0"  :
                                       strcmp(node->value, "<=") == 0 ? "<= 0" : ">= 0";
                    sb_append(sb, "(sub_strcmp((const char*)(");
                    if (l_slot) gen_as_cstr(sb, node->left);
                    else generate_expression(sb, node->left);
                    sb_append(sb, "), (const char*)(");
                    if (r_slot) gen_as_cstr(sb, node->right);
                    else generate_expression(sb, node->right);
                    sb_append(sb, ")) %s)", cop);
                } else if (node->value && strcmp(node->value, "**") == 0) {
                    int as_int = (lt == TYPE_INT && rt == TYPE_INT &&
                                  !exponent_is_negative(node->right));
                    sb_append(sb, as_int ? "sub_ipow((long long)(" : "pow((double)(");
                    generate_expression(sb, node->left);
                    sb_append(sb, "), ");
                    sb_append(sb, as_int ? "(long long)(" : "(double)(");
                    generate_expression(sb, node->right);
                    sb_append(sb, "))");
                } else if (node->value &&
                           (strcmp(node->value, "/") == 0 || strcmp(node->value, "%") == 0)) {
                    int is_div = (strcmp(node->value, "/") == 0);
                    int is_flt = (lt == TYPE_FLOAT || rt == TYPE_FLOAT);
                    sb_append(sb, "%s(", is_flt ? (is_div ? "sub_fdiv" : "sub_fmod")
                                                : (is_div ? "sub_idiv" : "sub_mod"));
                    generate_expression(sb, node->left);
                    sb_append(sb, ", ");
                    generate_expression(sb, node->right);
                    sb_append(sb, ")");
                } else if (node->value && (strcmp(node->value, "<<") == 0 || strcmp(node->value, ">>") == 0)) {
                    sb_append(sb, "%s((long long)(",
                              strcmp(node->value, "<<") == 0 ? "sub_shl" : "sub_shr");
                    generate_expression(sb, node->left);
                    sb_append(sb, "), (long long)(");
                    generate_expression(sb, node->right);
                    sb_append(sb, "))");
                } else if (node->value &&
                           (strcmp(node->value, "&") == 0 || strcmp(node->value, "|") == 0 ||
                            strcmp(node->value, "^") == 0)) {
                    sb_append(sb, "((long long)(");
                    generate_expression(sb, node->left);
                    sb_append(sb, ") %s (long long)(", node->value);
                    generate_expression(sb, node->right);
                    sb_append(sb, "))");
                } else if (node->value &&
                           (strcmp(node->value, "&&") == 0 || strcmp(node->value, "||") == 0)) {
                    sb_append(sb, "(");
                    gen_truth(sb, node->left);
                    sb_append(sb, " %s ", node->value);
                    gen_truth(sb, node->right);
                    sb_append(sb, ")");
                } else {
                    sb_append(sb, "(");
                    generate_expression(sb, node->left);
                    sb_append(sb, " %s ", node->value ? node->value : "+");
                    generate_expression(sb, node->right);
                    sb_append(sb, ")");
                }
            }
            break;
            
        case AST_UNARY_EXPR:
            if (node->value) {
                if (strcmp(node->value, "++") == 0 || strcmp(node->value, "--") == 0) {
                    int is_post = (node->left != NULL && node->right == NULL);
                    int delta = (node->value[0] == '+') ? 1 : -1;
                    ASTNode *target = is_post ? node->left : node->right;
                    if (target && target->type == AST_ARRAY_ACCESS) {
                        if (infer_expr_type(target->left) == TYPE_OBJECT) {
                            sb_append(sb, "({ SubObject *_o = (SubObject*)(");
                            generate_expression(sb, target->left);
                            sb_append(sb, "); const char *_k = (const char*)(");
                            if (target->right && target->right->type == AST_LITERAL &&
                                target->right->data_type == TYPE_STRING && target->right->value) {
                                char *esc = escape_c_string_literal(target->right->value);
                                sb_append(sb, "\"%s\"", esc);
                                free(esc);
                            } else {
                                generate_expression(sb, target->right);
                            }
                            sb_append(sb, "); long long _old = sub_obj_get(_o, _k); "
                                      "long long _nv = _old + (%d); "
                                      "sub_obj_set(_o, _k, GEN_VK_INT, _nv); %s; })",
                                      delta, is_post ? "_old" : "_nv");
                        } else {
                            sb_append(sb, "({ SubArray *_a = (SubArray*)(");
                            generate_expression(sb, target->left);
                            sb_append(sb, "); long long _i = (long long)(");
                            generate_expression(sb, target->right);
                            sb_append(sb, "); long long _old = sub_array_get(_a, _i); "
                                      "long long _nv = _old + (%d); "
                                      "sub_array_set_k(_a, _i, GEN_VK_INT, _nv); %s; })",
                                      delta, is_post ? "_old" : "_nv");
                        }
                    } else if (target && target->type == AST_MEMBER_ACCESS && target->value) {
                        char *esc = escape_c_string_literal(target->value);
                        sb_append(sb, "({ SubObject *_o = (SubObject*)(");
                        generate_expression(sb, target->left);
                        sb_append(sb, "); long long _old = sub_obj_get(_o, \"%s\"); "
                                  "long long _nv = _old + (%d); "
                                  "sub_obj_set(_o, \"%s\", GEN_VK_INT, _nv); %s; })",
                                  esc, delta, esc, is_post ? "_old" : "_nv");
                        free(esc);
                    } else if (is_post) {
                        sb_append(sb, "((");
                        generate_expression(sb, target);
                        sb_append(sb, ")%s)", node->value);
                    } else {
                        sb_append(sb, "(%s(", node->value);
                        generate_expression(sb, target);
                        sb_append(sb, "))");
                    }
                } else if (strcmp(node->value, "!") == 0) {
                    ASTNode *op = node->right ? node->right : node->left;
                    sb_append(sb, "(!");
                    gen_truth(sb, op);
                    sb_append(sb, ")");
                } else if (strcmp(node->value, "~") == 0) {
                    sb_append(sb, "(~(long long)(");
                    generate_expression(sb, node->right ? node->right : node->left);
                    sb_append(sb, "))");
                } else {
                    sb_append(sb, "(%s(", node->value);
                    generate_expression(sb, node->right ? node->right : node->left);
                    sb_append(sb, "))");
                }
            }
            break;

        case AST_ARRAY_LITERAL:
            {
                DataType elem = infer_elem_type(node);
                int k = elem_kind_code(elem);
                if (k == GEN_VK_DYNAMIC) {
                    sb_append(sb, "sub_array_of_mixed(%lld", (long long)node->child_count);
                    for (int i = 0; i < node->child_count; i++) {
                        ASTNode *el = node->children[i];
                        if (is_obj_slot_expr(el)) {
                            sb_append(sb, ", (int)sub_obj_get_kind(");
                            emit_obj_base_and_key(sb, el);
                            sb_append(sb, "), sub_obj_get(");
                            emit_obj_base_and_key(sb, el);
                            sb_append(sb, ")");
                        } else {
                            DataType vt = el ? infer_expr_type(el) : TYPE_INT;
                            sb_append(sb, ", %d, ", val_kind_code(el, TYPE_INT));
                            gen_elem_in(sb, el, vt);
                        }
                    }
                    sb_append(sb, ")");
                } else {
                    sb_append(sb, "sub_array_of(%d, %lld", k,
                              (long long)node->child_count);
                    for (int i = 0; i < node->child_count; i++) {
                        sb_append(sb, ", ");
                        gen_elem_in(sb, node->children[i], elem);
                    }
                    sb_append(sb, ")");
                }
            }
            break;

        case AST_OBJECT_LITERAL:
            sb_append(sb, "({ SubObject *_o = sub_object_new(); ");
            for (int i = 0; i < node->child_count; i++) {
                ASTNode *pair = node->children[i];
                if (!pair || !pair->value) continue;
                char *esc = escape_c_string_literal(pair->value);
                if (pair->right && is_obj_slot_expr(pair->right)) {
                    sb_append(sb, "sub_obj_copy_slot(_o, \"%s\", ", esc);
                    emit_obj_base_and_key(sb, pair->right);
                    sb_append(sb, "); ");
                } else {
                    int vk = pair->right ? val_kind_code(pair->right, TYPE_INT) : GEN_VK_INT;
                    DataType vt = pair->right ? infer_expr_type(pair->right) : TYPE_INT;
                    sb_append(sb, "sub_obj_set(_o, \"%s\", %d, ", esc, vk);
                    if (pair->right) gen_elem_in(sb, pair->right, vt);
                    else sb_append(sb, "0LL");
                    sb_append(sb, "); ");
                }
                free(esc);
            }
            sb_append(sb, "_o; })");
            break;

        case AST_ARRAY_ACCESS: {
            DataType lt = infer_expr_type(node->left);
            if (lt == TYPE_OBJECT) {
                DataType vt = infer_expr_type(node);
                if (vt == TYPE_STRING) {
                    sb_append(sb, "sub_obj_gets(");
                    emit_obj_base_and_key(sb, node);
                    sb_append(sb, ")");
                } else if (vt == TYPE_FLOAT) {
                    sb_append(sb, "sub_dbl(sub_obj_get(");
                    emit_obj_base_and_key(sb, node);
                    sb_append(sb, "))");
                } else if (vt == TYPE_ARRAY) {
                    sb_append(sb, "(SubArray*)(intptr_t)sub_obj_get(");
                    emit_obj_base_and_key(sb, node);
                    sb_append(sb, ")");
                } else if (vt == TYPE_OBJECT) {
                    sb_append(sb, "(SubObject*)(intptr_t)sub_obj_get(");
                    emit_obj_base_and_key(sb, node);
                    sb_append(sb, ")");
                } else {
                    sb_append(sb, "sub_obj_get(");
                    emit_obj_base_and_key(sb, node);
                    sb_append(sb, ")");
                }
            } else if (lt == TYPE_STRING) {
                sb_append(sb, "sub_str_char_at((const char*)(");
                generate_expression(sb, node->left);
                sb_append(sb, "), (long long)(");
                generate_expression(sb, node->right);
                sb_append(sb, "))");
            } else {
                DataType elem = infer_elem_type(node->left);
                gen_elem_out_open(sb, elem);
                sb_append(sb, "sub_array_get((SubArray*)(");
                generate_expression(sb, node->left);
                sb_append(sb, "), (long long)(");
                generate_expression(sb, node->right);
                sb_append(sb, ")))");
            }
            break;
        }

        case AST_MEMBER_ACCESS:
            if (node->value && strcmp(node->value, "length") == 0) {
                DataType lt = node->left ? infer_expr_type(node->left) : TYPE_UNKNOWN;
                if (lt == TYPE_OBJECT) {
                    sb_append(sb, "sub_obj_len((SubObject*)(");
                    generate_expression(sb, node->left);
                    sb_append(sb, "))");
                } else if (lt == TYPE_STRING ||
                           (node->left && node->left->data_type == TYPE_STRING)) {
                    sb_append(sb, "sub_str_len((const char*)(");
                    generate_expression(sb, node->left);
                    sb_append(sb, "))");
                } else {
                    sb_append(sb, "sub_array_len((SubArray*)(");
                    generate_expression(sb, node->left);
                    sb_append(sb, "))");
                }
            } else if (node->value && strcmp(node->value, "new") == 0) {
                ASTNode *cls = class_lookup(node->left ? node->left->value : NULL);
                sb_append(sb, "({ SubObject *_o = sub_object_new(); ");
                for (ASTNode *f = cls ? block_first(cls->body) : NULL; f; f = f->next) {
                    if (f->type != AST_VAR_DECL && f->type != AST_CONST_DECL) continue;
                    if (!f->value) continue;
                    char *esc = escape_c_string_literal(f->value);
                    int vk = f->right ? val_kind_code(f->right, TYPE_INT) : GEN_VK_INT;
                    DataType vt = f->right ? infer_expr_type(f->right) : TYPE_INT;
                    sb_append(sb, "sub_obj_set(_o, \"%s\", %d, ", esc, vk);
                    free(esc);
                    if (f->right) gen_elem_in(sb, f->right, vt);
                    else sb_append(sb, "0LL");
                    sb_append(sb, "); ");
                }
                sb_append(sb, "_o; })");
            } else if (node->left) {
                DataType vt = infer_expr_type(node);
                if (vt == TYPE_STRING) {
                    sb_append(sb, "sub_obj_gets(");
                    emit_obj_base_and_key(sb, node);
                    sb_append(sb, ")");
                } else if (vt == TYPE_FLOAT) {
                    sb_append(sb, "sub_dbl(sub_obj_get(");
                    emit_obj_base_and_key(sb, node);
                    sb_append(sb, "))");
                } else if (vt == TYPE_ARRAY) {
                    sb_append(sb, "(SubArray*)(intptr_t)sub_obj_get(");
                    emit_obj_base_and_key(sb, node);
                    sb_append(sb, ")");
                } else if (vt == TYPE_OBJECT) {
                    sb_append(sb, "(SubObject*)(intptr_t)sub_obj_get(");
                    emit_obj_base_and_key(sb, node);
                    sb_append(sb, ")");
                } else {
                    sb_append(sb, "sub_obj_get(");
                    emit_obj_base_and_key(sb, node);
                    sb_append(sb, ")");
                }
            } else {
                sb_append(sb, "%s", node->value ? node->value : "0");
            }
            break;

        case AST_TERNARY_EXPR:
            sb_append(sb, "(");
            gen_truth(sb, node->condition);
            sb_append(sb, " ? (");
            generate_expression(sb, node->left);
            sb_append(sb, ") : (");
            generate_expression(sb, node->right);
            sb_append(sb, "))");
            break;
            
        case AST_CALL_EXPR:
            if (node->left && node->left->type == AST_MEMBER_ACCESS) {
                if (node->left->left && node->left->left->type == AST_IDENTIFIER &&
                    node->left->left->value && strcmp(node->left->left->value, "ui") == 0) {
                    sb_append(sb, "0");
                    break;
                }
                const char *method = node->left->value;
                if (method && strcmp(method, "push") == 0) {
                    if (node->child_count > 0 && is_obj_slot_expr(node->children[0])) {
                        sb_append(sb, "sub_array_push_from_obj((SubArray*)(");
                        generate_expression(sb, node->left->left);
                        sb_append(sb, "), ");
                        emit_obj_base_and_key(sb, node->children[0]);
                        sb_append(sb, ")");
                    } else {
                        DataType arr_el = infer_elem_type(node->left->left);
                        int vk = (node->child_count > 0)
                            ? val_kind_code(node->children[0], arr_el)
                            : GEN_VK_INT;
                        sb_append(sb, "sub_array_push_k((SubArray*)(");
                        generate_expression(sb, node->left->left);
                        sb_append(sb, "), %d, ", vk);
                        if (node->child_count > 0)
                            gen_elem_in(sb, node->children[0], arr_el);
                        else sb_append(sb, "0LL");
                        sb_append(sb, ")");
                    }
                } else if (method && strcmp(method, "pop") == 0) {
                    DataType arr_el = infer_elem_type(node->left->left);
                    gen_elem_out_open(sb, arr_el);
                    sb_append(sb, "sub_array_pop((SubArray*)(");
                    generate_expression(sb, node->left->left);
                    sb_append(sb, ")))");
                } else if (method && strcmp(method, "join") == 0) {
                    sb_append(sb, "sub_array_join((SubArray*)(");
                    generate_expression(sb, node->left->left);
                    sb_append(sb, "), ");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, ", %d)", join_elem_kind(node->left->left));
                } else if (method && strcmp(method, "upper") == 0) {
                    sb_append(sb, "sub_str_upper((const char*)(");
                    generate_expression(sb, node->left->left);
                    sb_append(sb, "))");
                } else if (method && strcmp(method, "lower") == 0) {
                    sb_append(sb, "sub_str_lower((const char*)(");
                    generate_expression(sb, node->left->left);
                    sb_append(sb, "))");
                } else if (method && strcmp(method, "trim") == 0) {
                    sb_append(sb, "sub_str_trim((const char*)(");
                    generate_expression(sb, node->left->left);
                    sb_append(sb, "))");
                } else if (method && strcmp(method, "substring") == 0) {
                    sb_append(sb, "sub_str_substring((const char*)(");
                    generate_expression(sb, node->left->left);
                    sb_append(sb, "), (long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                    sb_append(sb, "), (long long)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (method && strcmp(method, "split") == 0) {
                    sb_append(sb, "sub_str_split((const char*)(");
                    generate_expression(sb, node->left->left);
                    sb_append(sb, "), ");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, ")");
                } else if (method && strcmp(method, "contains") == 0) {
                    sb_append(sb, "sub_str_contains((const char*)(");
                    generate_expression(sb, node->left->left);
                    sb_append(sb, "), ");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, ")");
                } else if (method && strcmp(method, "replace") == 0) {
                    sb_append(sb, "sub_str_replace((const char*)(");
                    generate_expression(sb, node->left->left);
                    sb_append(sb, "), ");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, ", ");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, ")");
                } else if (method && strcmp(method, "char_at") == 0) {
                    sb_append(sb, "sub_str_char_at((const char*)(");
                    generate_expression(sb, node->left->left);
                    sb_append(sb, "), (long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else {
                    generate_expression(sb, node->left);
                    sb_append(sb, "(");
                    for (int i = 0; i < node->child_count; i++) {
                        if (i > 0) sb_append(sb, ", ");
                        generate_expression(sb, node->children[i]);
                    }
                    sb_append(sb, ")");
                }
            } else if (node->value) {
                const char *fn = node->value;
                int is_err_print = (strcmp(fn, "eprint") == 0 || strcmp(fn, "eprintln") == 0);
                if (is_print_builtin(fn) || is_err_print) {
                    const char *sep_str = (strcmp(fn, "eprint") == 0) ? "\\n" : " ";
                    const char *stream = is_err_print ? "stderr" : "stdout";
                    if (node->child_count == 0) {
                        if (strcmp(fn, "eprint") == 0) sb_append(sb, "(void)0");
                        else sb_append(sb, "fprintf(%s, \"\\n\")", stream);
                    } else if (node->child_count == 1) {
                        ASTNode *arg = node->children[0];
                        DataType it = infer_expr_type(arg);
                        if (it == TYPE_UNKNOWN || it == TYPE_AUTO) it = arg->data_type;
                        const char *fmt = (!expr_is_null_literal(arg) && !is_obj_slot_expr(arg) && !is_arr_slot_expr(arg) && it == TYPE_FLOAT) ? "%g"
                                        : (expr_is_null_literal(arg) || is_obj_slot_expr(arg) || is_arr_slot_expr(arg) ||
                                           it == TYPE_STRING || it == TYPE_BOOL || it == TYPE_ARRAY ||
                                           it == TYPE_OBJECT || it == TYPE_NULL) ? "%s" : "%lld";
                        sb_append(sb, "fprintf(%s, \"%s\\n\", ", stream, fmt);
                        if (expr_is_null_literal(arg) || it == TYPE_NULL) {
                            sb_append(sb, "\"null\"");
                        } else if (is_obj_slot_expr(arg)) {
                            sb_append(sb, "sub_obj_gets(");
                            emit_obj_base_and_key(sb, arg);
                            sb_append(sb, ")");
                        } else if (is_arr_slot_expr(arg)) {
                            sb_append(sb, "sub_array_gets(");
                            emit_arr_base_and_idx(sb, arg);
                            sb_append(sb, ")");
                        } else if (it == TYPE_BOOL) {
                            sb_append(sb, "(("); generate_expression(sb, arg); sb_append(sb, ") ? \"true\" : \"false\")");
                        } else if (it == TYPE_FLOAT) {
                            sb_append(sb, "(double)("); generate_expression(sb, arg); sb_append(sb, ")");
                        } else if (it == TYPE_STRING) {
                            sb_append(sb, "sub_cstr((const char*)("); generate_expression(sb, arg); sb_append(sb, "))");
                        } else if (it == TYPE_ARRAY) {
                            sb_append(sb, "sub_array_str((SubArray*)("); generate_expression(sb, arg); sb_append(sb, "))");
                        } else if (it == TYPE_OBJECT) {
                            sb_append(sb, "sub_obj_str((SubObject*)("); generate_expression(sb, arg); sb_append(sb, "))");
                        } else {
                            sb_append(sb, "(long long)("); generate_expression(sb, arg); sb_append(sb, ")");
                        }
                        sb_append(sb, ")");
                    } else {
                        /* Evaluate arguments strictly left-to-right into temporaries. */
                        int seq = g_loop_seq++;
                        sb_append(sb, "({ ");
                        for (int i = 0; i < node->child_count; i++) {
                            ASTNode *arg = node->children[i];
                            DataType it = infer_expr_type(arg);
                            if (it == TYPE_UNKNOWN || it == TYPE_AUTO) it = arg->data_type;
                            if (expr_is_null_literal(arg) || it == TYPE_NULL) {
                                sb_append(sb, "const char *_p%d_%d = \"null\"; ", seq, i);
                            } else if (is_obj_slot_expr(arg)) {
                                sb_append(sb, "char *_p%d_%d = sub_obj_gets(", seq, i);
                                emit_obj_base_and_key(sb, arg);
                                sb_append(sb, "); ");
                            } else if (is_arr_slot_expr(arg)) {
                                sb_append(sb, "char *_p%d_%d = sub_array_gets(", seq, i);
                                emit_arr_base_and_idx(sb, arg);
                                sb_append(sb, "); ");
                            } else if (it == TYPE_BOOL) {
                                sb_append(sb, "const char *_p%d_%d = ((", seq, i);
                                generate_expression(sb, arg);
                                sb_append(sb, ") ? \"true\" : \"false\"); ");
                            } else if (it == TYPE_FLOAT) {
                                sb_append(sb, "double _p%d_%d = (double)(", seq, i);
                                generate_expression(sb, arg);
                                sb_append(sb, "); ");
                            } else if (it == TYPE_STRING) {
                                sb_append(sb, "const char *_p%d_%d = sub_cstr((const char*)(", seq, i);
                                generate_expression(sb, arg);
                                sb_append(sb, ")); ");
                            } else if (it == TYPE_ARRAY) {
                                sb_append(sb, "char *_p%d_%d = sub_array_str((SubArray*)(", seq, i);
                                generate_expression(sb, arg);
                                sb_append(sb, ")); ");
                            } else if (it == TYPE_OBJECT) {
                                sb_append(sb, "char *_p%d_%d = sub_obj_str((SubObject*)(", seq, i);
                                generate_expression(sb, arg);
                                sb_append(sb, ")); ");
                            } else {
                                sb_append(sb, "long long _p%d_%d = (long long)(", seq, i);
                                generate_expression(sb, arg);
                                sb_append(sb, "); ");
                            }
                        }
                        sb_append(sb, "fprintf(%s, \"", stream);
                        for (int i = 0; i < node->child_count; i++) {
                            ASTNode *arg = node->children[i];
                            DataType it = infer_expr_type(arg);
                            if (it == TYPE_UNKNOWN || it == TYPE_AUTO) it = arg->data_type;
                            const char *fmt = (!expr_is_null_literal(arg) && !is_obj_slot_expr(arg) && !is_arr_slot_expr(arg) && it == TYPE_FLOAT) ? "%g"
                                            : (expr_is_null_literal(arg) || is_obj_slot_expr(arg) || is_arr_slot_expr(arg) ||
                                               it == TYPE_STRING || it == TYPE_BOOL || it == TYPE_ARRAY ||
                                               it == TYPE_OBJECT || it == TYPE_NULL) ? "%s" : "%lld";
                            sb_append(sb, "%s%s", fmt, i + 1 < node->child_count ? sep_str : "\\n");
                        }
                        sb_append(sb, "\"");
                        for (int i = 0; i < node->child_count; i++)
                            sb_append(sb, ", _p%d_%d", seq, i);
                        sb_append(sb, "); })");
                    }
                } else if (strcmp(fn, "float") == 0) {
                    ASTNode *a0 = node->child_count > 0 ? node->children[0] : NULL;
                    DataType at = a0 ? infer_expr_type(a0) : TYPE_UNKNOWN;
                    if (a0 && (at == TYPE_UNKNOWN || at == TYPE_AUTO)) at = a0->data_type;
                    if (a0 && at == TYPE_STRING) sb_append(sb, "sub_float_from_str((const char*)(");
                    else if (a0 && is_obj_slot_expr(a0)) {
                        sb_append(sb, "sub_obj_to_float(");
                        emit_obj_base_and_key(sb, a0);
                        sb_append(sb, ")");
                        a0 = NULL;
                    } else if (a0 && is_arr_slot_expr(a0)) {
                        sb_append(sb, "sub_array_to_float(");
                        emit_arr_base_and_idx(sb, a0);
                        sb_append(sb, ")");
                        a0 = NULL;
                    } else sb_append(sb, "(double)(");
                    if (a0) {
                        generate_expression(sb, a0);
                        sb_append(sb, at == TYPE_STRING ? "))" : ")");
                    } else if (node->child_count == 0) {
                        sb_append(sb, "0.0)");
                    }
                } else if (strcmp(fn, "int") == 0) {
                    ASTNode *a0 = node->child_count > 0 ? node->children[0] : NULL;
                    DataType at = a0 ? infer_expr_type(a0) : TYPE_UNKNOWN;
                    if (a0 && (at == TYPE_UNKNOWN || at == TYPE_AUTO)) at = a0->data_type;
                    if (a0 && at == TYPE_STRING) {
                        sb_append(sb, "sub_int_from_str((const char*)(");
                        generate_expression(sb, a0);
                        sb_append(sb, "))");
                    } else if (a0 && is_obj_slot_expr(a0)) {
                        sb_append(sb, "sub_obj_to_int(");
                        emit_obj_base_and_key(sb, a0);
                        sb_append(sb, ")");
                    } else if (a0 && is_arr_slot_expr(a0)) {
                        sb_append(sb, "sub_array_to_int(");
                        emit_arr_base_and_idx(sb, a0);
                        sb_append(sb, ")");
                    } else {
                        sb_append(sb, "(long long)(");
                        if (a0) generate_expression(sb, a0); else sb_append(sb, "0");
                        sb_append(sb, ")");
                    }
                } else if (strcmp(fn, "str") == 0 || strcmp(fn, "to_string") == 0) {
                    if (node->child_count > 0)
                        gen_as_cstr(sb, node->children[0]);
                    else
                        sb_append(sb, "sub_strdup(\"\")");
                } else if (strcmp(fn, "type") == 0) {
                    if (node->child_count == 0 || expr_is_null_literal(node->children[0])) {
                        sb_append(sb, "\"null\"");
                    } else if (is_obj_slot_expr(node->children[0])) {
                        sb_append(sb, "sub_obj_typeof(");
                        emit_obj_base_and_key(sb, node->children[0]);
                        sb_append(sb, ")");
                    } else if (is_arr_slot_expr(node->children[0])) {
                        sb_append(sb, "sub_array_typeof(");
                        emit_arr_base_and_idx(sb, node->children[0]);
                        sb_append(sb, ")");
                    } else {
                        DataType it = infer_expr_type(node->children[0]);
                        if (it == TYPE_UNKNOWN || it == TYPE_AUTO) it = node->children[0]->data_type;
                        if (it == TYPE_FLOAT) sb_append(sb, "\"float\"");
                        else if (it == TYPE_STRING) sb_append(sb, "\"string\"");
                        else if (it == TYPE_BOOL) sb_append(sb, "\"bool\"");
                        else if (it == TYPE_ARRAY || node->children[0]->type == AST_ARRAY_LITERAL) sb_append(sb, "\"array\"");
                        else if (it == TYPE_OBJECT || node->children[0]->type == AST_OBJECT_LITERAL) sb_append(sb, "\"object\"");
                        else if (it == TYPE_NULL) sb_append(sb, "\"null\"");
                        else sb_append(sb, "\"int\"");
                    }
                } else if (strcmp(fn, "len") == 0 || strcmp(fn, "length") == 0) {
                    DataType lt = node->child_count > 0 ? infer_expr_type(node->children[0]) : TYPE_STRING;
                    if (lt == TYPE_OBJECT) sb_append(sb, "sub_obj_len((SubObject*)(");
                    else if (lt == TYPE_ARRAY) sb_append(sb, "sub_array_len((SubArray*)(");
                    else sb_append(sb, "sub_str_len((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "upper") == 0 || strcmp(fn, "lower") == 0) {
                    sb_append(sb, "%s((const char*)(",
                              strcmp(fn, "upper") == 0 ? "sub_str_upper" : "sub_str_lower");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "trim") == 0) {
                    sb_append(sb, "sub_str_trim((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "char_at") == 0) {
                    sb_append(sb, "sub_str_char_at((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, "), (long long)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]);
                    else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "substring") == 0) {
                    sb_append(sb, node->child_count > 2 ? "sub_str_substring((const char*)("
                                                        : "sub_str_substring_from((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, "), (long long)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]);
                    else sb_append(sb, "0");
                    if (node->child_count > 2) {
                        sb_append(sb, "), (long long)(");
                        generate_expression(sb, node->children[2]);
                    }
                    sb_append(sb, "))");
                } else if (strcmp(fn, "split") == 0) {
                    sb_append(sb, "sub_str_split((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]);
                    else sb_append(sb, "\" \"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "contains") == 0) {
                    sb_append(sb, "sub_str_contains((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "replace") == 0) {
                    sb_append(sb, "sub_str_replace((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 2) generate_expression(sb, node->children[2]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "push") == 0 || strcmp(fn, "append") == 0) {
                    if (node->child_count > 1 && is_obj_slot_expr(node->children[1])) {
                        sb_append(sb, "sub_array_push_from_obj((SubArray*)(");
                        generate_expression(sb, node->children[0]);
                        sb_append(sb, "), ");
                        emit_obj_base_and_key(sb, node->children[1]);
                        sb_append(sb, ")");
                    } else {
                        DataType arr_el = node->child_count > 0 ? infer_elem_type(node->children[0]) : TYPE_INT;
                        int vk = (node->child_count > 1) ? val_kind_code(node->children[1], arr_el) : GEN_VK_INT;
                        sb_append(sb, "sub_array_push_k((SubArray*)(");
                        if (node->child_count > 0) generate_expression(sb, node->children[0]);
                        else sb_append(sb, "NULL");
                        sb_append(sb, "), %d, ", vk);
                        if (node->child_count > 1) gen_elem_in(sb, node->children[1], arr_el);
                        else sb_append(sb, "0LL");
                        sb_append(sb, ")");
                    }
                } else if (strcmp(fn, "pop") == 0) {
                    DataType arr_el = node->child_count > 0 ? infer_elem_type(node->children[0]) : TYPE_INT;
                    gen_elem_out_open(sb, arr_el);
                    sb_append(sb, "sub_array_pop((SubArray*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]);
                    else sb_append(sb, "NULL");
                    sb_append(sb, ")))");
                } else if (strcmp(fn, "join") == 0) {
                    sb_append(sb, "sub_array_join((SubArray*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]);
                    else sb_append(sb, "NULL");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]);
                    else sb_append(sb, "\"\"");
                    sb_append(sb, "), %d)", node->child_count > 0 ? join_elem_kind(node->children[0]) : GEN_VK_INT);
                } else if (strcmp(fn, "ord") == 0) {
                    sb_append(sb, "sub_ord((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "chr") == 0) {
                    sb_append(sb, "sub_chr((long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "keys") == 0 || strcmp(fn, "object_keys") == 0) {
                    sb_append(sb, "sub_obj_keys((SubObject*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "NULL");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "has_key") == 0) {
                    sb_append(sb, "sub_obj_has((SubObject*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "NULL");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "args") == 0) {
                    sb_append(sb, "sub_args()");
                } else if (strcmp(fn, "env") == 0) {
                    sb_append(sb, "sub_env((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "exit") == 0) {
                    sb_append(sb, "({ exit((int)(long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                    sb_append(sb, ")); 0LL; })");
                } else if (strcmp(fn, "read_file") == 0) {
                    sb_append(sb, "sub_read_file((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "write_file") == 0 || strcmp(fn, "append_file") == 0) {
                    sb_append(sb, "sub_write_file((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), %d)", strcmp(fn, "append_file") == 0 ? 1 : 0);
                } else if (strcmp(fn, "read_bytes") == 0) {
                    sb_append(sb, "sub_read_bytes((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "write_bytes") == 0) {
                    sb_append(sb, "sub_write_bytes((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (SubArray*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "NULL");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "file_exists") == 0 || strcmp(fn, "is_dir") == 0) {
                    sb_append(sb, "sub_file_exists((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), %d)", strcmp(fn, "is_dir") == 0 ? 1 : 0);
                } else if (strcmp(fn, "mkdir") == 0) {
                    sb_append(sb, "sub_mkdir((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "list_dir") == 0) {
                    sb_append(sb, "sub_list_dir((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\".\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "remove") == 0) {
                    sb_append(sb, "sub_remove((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "rename") == 0) {
                    sb_append(sb, "sub_rename((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "chmod") == 0) {
                    sb_append(sb, "sub_chmod((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (long long)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "sqrt") == 0) {
                    sb_append(sb, "sqrt((double)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "abs") == 0) {
                    sb_append(sb, "fabs((double)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "floor") == 0 || strcmp(fn, "ceil") == 0 || strcmp(fn, "round") == 0) {
                    sb_append(sb, "(long long)%s((double)(", fn);
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "min") == 0 || strcmp(fn, "max") == 0) {
                    int both_int = (node->child_count >= 2 &&
                        infer_expr_type(node->children[0]) == TYPE_INT &&
                        infer_expr_type(node->children[1]) == TYPE_INT);
                    sb_append(sb, "%s(", both_int ? (fn[1] == 'i' ? "sub_min_i" : "sub_max_i")
                                                  : (fn[1] == 'i' ? "fmin" : "fmax"));
                    for (int i = 0; i < node->child_count; i++) {
                        if (i > 0) sb_append(sb, ", ");
                        generate_expression(sb, node->children[i]);
                    }
                    sb_append(sb, ")");
                } else if (strcmp(fn, "input") == 0) {
                    sb_append(sb, "sub_input(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]);
                    else sb_append(sb, "NULL");
                    sb_append(sb, ")");
                } else if (strcmp(fn, "sha256") == 0) {
                    sb_append(sb, "sub_sha256((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "sha256_file") == 0) {
                    sb_append(sb, "sub_sha256_file((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "cwd") == 0) {
                    sb_append(sb, "sub_cwd()");
                } else if (strcmp(fn, "net_fetch") == 0) {
                    sb_append(sb, "sub_net_fetch((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "net_post") == 0) {
                    sb_append(sb, "sub_net_post((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "net_download") == 0) {
                    sb_append(sb, "sub_net_download((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tcp_listen") == 0) {
                    sb_append(sb, "sub_tcp_listen((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"0.0.0.0\"");
                    sb_append(sb, "), (int)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tcp_accept") == 0) {
                    sb_append(sb, "sub_tcp_accept((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tcp_connect") == 0) {
                    sb_append(sb, "sub_tcp_connect((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"127.0.0.1\"");
                    sb_append(sb, "), (int)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tcp_read") == 0) {
                    sb_append(sb, "sub_tcp_read((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), (long long)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "65536");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tcp_write") == 0) {
                    sb_append(sb, "sub_tcp_write((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tcp_close") == 0) {
                    sb_append(sb, "sub_tcp_close((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tcp_peer") == 0) {
                    sb_append(sb, "sub_tcp_peer((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tcp_port") == 0) {
                    sb_append(sb, "sub_tcp_port((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "http_read_request") == 0) {
                    sb_append(sb, "sub_http_read_request((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "http_send_response") == 0) {
                    sb_append(sb, "sub_http_send_response((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), (int)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "200");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 2) generate_expression(sb, node->children[2]); else sb_append(sb, "\"text/plain\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 3) generate_expression(sb, node->children[3]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "http_respond") == 0) {
                    int is_str = (node->child_count > 2 && infer_expr_type(node->children[2]) == TYPE_STRING);
                    if (is_str) {
                        sb_append(sb, "sub_http_send_response((int)(");
                        if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                        sb_append(sb, "), (int)(");
                        if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "200");
                        sb_append(sb, "), (const char*)(");
                        generate_expression(sb, node->children[2]);
                        sb_append(sb, "), (const char*)(");
                        if (node->child_count > 3) generate_expression(sb, node->children[3]); else sb_append(sb, "\"\"");
                        sb_append(sb, "))");
                    } else {
                        sb_append(sb, "sub_http_respond((int)(");
                        if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                        sb_append(sb, "), (int)(");
                        if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "200");
                        sb_append(sb, "), (SubObject*)(");
                        if (node->child_count > 2) generate_expression(sb, node->children[2]); else sb_append(sb, "NULL");
                        sb_append(sb, "), (const char*)(");
                        if (node->child_count > 3) generate_expression(sb, node->children[3]); else sb_append(sb, "\"\"");
                        sb_append(sb, "))");
                    }
                } else if (strcmp(fn, "tls_available") == 0) {
                    sb_append(sb, "(sub_tls_available() != 0)");
                } else if (strcmp(fn, "tls_version") == 0) {
                    sb_append(sb, "sub_strdup(sub_tls_version())");
                } else if (strcmp(fn, "tls_last_error") == 0) {
                    sb_append(sb, "sub_strdup(sub_tls_last_error())");
                } else if (strcmp(fn, "tls_listen") == 0) {
                    sb_append(sb, "sub_tls_listen((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"0.0.0.0\"");
                    sb_append(sb, "), (int)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "443");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 2) generate_expression(sb, node->children[2]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 3) generate_expression(sb, node->children[3]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), ");
                    if (node->child_count > 4 && !expr_is_null_literal(node->children[4])) {
                        sb_append(sb, "(const char*)(");
                        generate_expression(sb, node->children[4]);
                        sb_append(sb, ")");
                    } else {
                        sb_append(sb, "NULL");
                    }
                    sb_append(sb, ")");
                } else if (strcmp(fn, "tls_accept") == 0) {
                    sb_append(sb, "sub_tls_accept((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tls_connect") == 0) {
                    sb_append(sb, "sub_tls_connect((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (int)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "443");
                    sb_append(sb, "), (int)(");
                    if (node->child_count > 2 && !expr_is_null_literal(node->children[2])) generate_expression(sb, node->children[2]); else sb_append(sb, "1");
                    sb_append(sb, "), ");
                    if (node->child_count > 3 && !expr_is_null_literal(node->children[3])) {
                        sb_append(sb, "(const char*)(");
                        generate_expression(sb, node->children[3]);
                        sb_append(sb, ")");
                    } else {
                        sb_append(sb, "NULL");
                    }
                    sb_append(sb, ")");
                } else if (strcmp(fn, "tls_read") == 0) {
                    sb_append(sb, "sub_tls_read_str((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), (long long)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "65536");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tls_write") == 0) {
                    sb_append(sb, "sub_tls_write_str((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tls_close") == 0) {
                    sb_append(sb, "(sub_tls_close((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, ")) != 0)");
                } else if (strcmp(fn, "tls_port") == 0) {
                    sb_append(sb, "(long long)sub_tls_port((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tls_peer") == 0) {
                    sb_append(sb, "sub_tls_peer_str((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "tls_info") == 0) {
                    sb_append(sb, "sub_tls_info_obj((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "https_read_request") == 0) {
                    sb_append(sb, "sub_https_read_request((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "https_send_response") == 0) {
                    sb_append(sb, "sub_https_send_response((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), (int)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "200");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 2) generate_expression(sb, node->children[2]); else sb_append(sb, "\"text/plain; charset=utf-8\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 3) generate_expression(sb, node->children[3]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "https_respond") == 0) {
                    int is_str = (node->child_count > 2 && infer_expr_type(node->children[2]) == TYPE_STRING);
                    if (is_str) {
                        sb_append(sb, "sub_https_send_response((int)(");
                        if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                        sb_append(sb, "), (int)(");
                        if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "200");
                        sb_append(sb, "), (const char*)(");
                        generate_expression(sb, node->children[2]);
                        sb_append(sb, "), (const char*)(");
                        if (node->child_count > 3) generate_expression(sb, node->children[3]); else sb_append(sb, "\"\"");
                        sb_append(sb, "))");
                    } else {
                        sb_append(sb, "sub_https_respond((int)(");
                        if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                        sb_append(sb, "), (int)(");
                        if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "200");
                        sb_append(sb, "), (SubObject*)(");
                        if (node->child_count > 2 && !expr_is_null_literal(node->children[2])) generate_expression(sb, node->children[2]); else sb_append(sb, "NULL");
                        sb_append(sb, "), (const char*)(");
                        if (node->child_count > 3) generate_expression(sb, node->children[3]); else sb_append(sb, "\"\"");
                        sb_append(sb, "))");
                    }
                } else if (strcmp(fn, "https_request") == 0) {
                    sb_append(sb, "sub_https_request((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"GET\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (SubObject*)(");
                    if (node->child_count > 2 && !expr_is_null_literal(node->children[2])) generate_expression(sb, node->children[2]); else sb_append(sb, "NULL");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 3 && !expr_is_null_literal(node->children[3])) generate_expression(sb, node->children[3]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (int)(");
                    if (node->child_count > 4 && !expr_is_null_literal(node->children[4])) generate_expression(sb, node->children[4]); else sb_append(sb, "1");
                    sb_append(sb, "), ");
                    if (node->child_count > 5 && !expr_is_null_literal(node->children[5])) {
                        sb_append(sb, "(const char*)(");
                        generate_expression(sb, node->children[5]);
                        sb_append(sb, ")");
                    } else {
                        sb_append(sb, "NULL");
                    }
                    sb_append(sb, ")");
                } else if (strcmp(fn, "https_download") == 0) {
                    sb_append(sb, "sub_https_download((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (SubObject*)(");
                    if (node->child_count > 2 && !expr_is_null_literal(node->children[2])) generate_expression(sb, node->children[2]); else sb_append(sb, "NULL");
                    sb_append(sb, "), (int)(");
                    if (node->child_count > 3 && !expr_is_null_literal(node->children[3])) generate_expression(sb, node->children[3]); else sb_append(sb, "1");
                    sb_append(sb, "), ");
                    if (node->child_count > 4 && !expr_is_null_literal(node->children[4])) {
                        sb_append(sb, "(const char*)(");
                        generate_expression(sb, node->children[4]);
                        sb_append(sb, ")");
                    } else {
                        sb_append(sb, "NULL");
                    }
                    sb_append(sb, ")");
                } else if (strcmp(fn, "exec") == 0) {
                    sb_append(sb, "sub_exec((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "exec_argv") == 0) {
                    sb_append(sb, "sub_exec_argv((SubArray*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "NULL");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "json_parse") == 0) {
                    sb_append(sb, "sub_json_parse((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"{}\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "json_parse_array") == 0) {
                    sb_append(sb, "sub_json_parse_array((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"[]\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "json_valid") == 0) {
                    sb_append(sb, "sub_json_valid((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "json_stringify") == 0) {
                    if (node->child_count > 0 && is_obj_slot_expr(node->children[0])) {
                        sb_append(sb, "({ SubObject *_jo = (SubObject*)(");
                        generate_expression(sb, node->children[0]->left);
                        sb_append(sb, "); const char *_jk = ");
                        if (node->children[0]->type == AST_MEMBER_ACCESS) {
                            char *ek = escape_c_string_literal(node->children[0]->value ? node->children[0]->value : "");
                            sb_append(sb, "\"%s\"", ek);
                            free(ek);
                        } else {
                            sb_append(sb, "(const char*)(");
                            generate_expression(sb, node->children[0]->right);
                            sb_append(sb, ")");
                        }
                        sb_append(sb, "; sub_json_stringify_val(sub_obj_get_kind(_jo, _jk), sub_obj_get(_jo, _jk)); })");
                    } else if (node->child_count > 0) {
                        DataType at = infer_expr_type(node->children[0]);
                        int vk = val_kind_code(node->children[0], TYPE_INT);
                        sb_append(sb, "sub_json_stringify_val(%d, ", vk);
                        gen_elem_in(sb, node->children[0], at);
                        sb_append(sb, ")");
                    } else {
                        sb_append(sb, "sub_json_stringify_val(GEN_VK_NULL, 0LL)");
                    }
                } else if (strcmp(fn, "json_get_str") == 0) {
                    sb_append(sb, "sub_json_get_str((SubObject*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "NULL");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 2) generate_expression(sb, node->children[2]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "json_get_int") == 0) {
                    sb_append(sb, "sub_json_get_int((SubObject*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "NULL");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (long long)(");
                    if (node->child_count > 2) generate_expression(sb, node->children[2]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "json_get_bool") == 0) {
                    sb_append(sb, "sub_json_get_bool((SubObject*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "NULL");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), (bool)(");
                    if (node->child_count > 2) generate_expression(sb, node->children[2]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "json_get_obj") == 0) {
                    sb_append(sb, "sub_json_get_obj((SubObject*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "NULL");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "json_get_arr") == 0) {
                    sb_append(sb, "sub_json_get_arr((SubObject*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "NULL");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "db_sqlite_available") == 0) {
                    sb_append(sb, "(sub_db_sqlite_available() != 0)");
                } else if (strcmp(fn, "db_sqlite_version") == 0) {
                    sb_append(sb, "sub_db_sqlite_version()");
                } else if (strcmp(fn, "db_last_error") == 0) {
                    sb_append(sb, "sub_strdup(sub_db_last_error())");
                } else if (strcmp(fn, "db_open") == 0) {
                    sb_append(sb, "sub_db_open((const char*)(");
                    if (node->child_count > 0 && !expr_is_null_literal(node->children[0])) generate_expression(sb, node->children[0]); else sb_append(sb, "\":memory:\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "sqlite_open") == 0) {
                    sb_append(sb, "sub_db_sqlite_open((const char*)(");
                    if (node->child_count > 0 && !expr_is_null_literal(node->children[0])) generate_expression(sb, node->children[0]); else sb_append(sb, "\":memory:\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "pg_connect") == 0) {
                    sb_append(sb, "sub_db_pg_connect((const char*)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "db_close") == 0) {
                    sb_append(sb, "(sub_db_close((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, ")) != 0)");
                } else if (strcmp(fn, "db_driver") == 0) {
                    sb_append(sb, "sub_db_driver((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "db_exec") == 0) {
                    sb_append(sb, "sub_db_exec((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), ");
                    if (node->child_count > 2 && !expr_is_null_literal(node->children[2])) {
                        sb_append(sb, "(SubArray*)(");
                        generate_expression(sb, node->children[2]);
                        sb_append(sb, ")");
                    } else {
                        sb_append(sb, "NULL");
                    }
                    sb_append(sb, ")");
                } else if (strcmp(fn, "db_query") == 0) {
                    sb_append(sb, "sub_db_query((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "), ");
                    if (node->child_count > 2 && !expr_is_null_literal(node->children[2])) {
                        sb_append(sb, "(SubArray*)(");
                        generate_expression(sb, node->children[2]);
                        sb_append(sb, ")");
                    } else {
                        sb_append(sb, "NULL");
                    }
                    sb_append(sb, ")");
                } else if (strcmp(fn, "db_begin") == 0) {
                    sb_append(sb, "(sub_db_tx((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), \"BEGIN\") != 0)");
                } else if (strcmp(fn, "db_commit") == 0) {
                    sb_append(sb, "(sub_db_tx((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), \"COMMIT\") != 0)");
                } else if (strcmp(fn, "db_rollback") == 0) {
                    sb_append(sb, "(sub_db_tx((int)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), \"ROLLBACK\") != 0)");
                } else if (strcmp(fn, "time_ms") == 0) {
                    sb_append(sb, "sub_time_ms()");
                } else if (strcmp(fn, "sleep_ms") == 0) {
                    sb_append(sb, "sub_sleep_ms((long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "ffi_open") == 0) {
                    sb_append(sb, "sub_ffi_open(");
                    if (node->child_count > 0 && !expr_is_null_literal(node->children[0])) {
                        sb_append(sb, "(const char*)(");
                        generate_expression(sb, node->children[0]);
                        sb_append(sb, ")");
                    } else {
                        sb_append(sb, "NULL");
                    }
                    sb_append(sb, ")");
                } else if (strcmp(fn, "ffi_sym") == 0) {
                    sb_append(sb, "sub_ffi_sym((long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), (const char*)(");
                    if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "ffi_close") == 0) {
                    sb_append(sb, "sub_ffi_close((long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "ffi_error") == 0) {
                    sb_append(sb, "sub_ffi_error()");
                } else if (strcmp(fn, "ffi_call_int") == 0) {
                    sb_append(sb, "sub_ffi_call_int((long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), ");
                    emit_ffi_args_expr(sb, node->child_count > 1 ? node->children[1] : NULL);
                    sb_append(sb, ")");
                } else if (strcmp(fn, "ffi_call_float") == 0) {
                    sb_append(sb, "sub_ffi_call_float((long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), ");
                    emit_ffi_args_expr(sb, node->child_count > 1 ? node->children[1] : NULL);
                    sb_append(sb, ")");
                } else if (strcmp(fn, "ffi_call_str") == 0) {
                    sb_append(sb, "sub_ffi_call_str((long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), ");
                    emit_ffi_args_expr(sb, node->child_count > 1 ? node->children[1] : NULL);
                    sb_append(sb, ")");
                } else if (strcmp(fn, "ffi_call_void") == 0) {
                    sb_append(sb, "sub_ffi_call_void((long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                    sb_append(sb, "), ");
                    emit_ffi_args_expr(sb, node->child_count > 1 ? node->children[1] : NULL);
                    sb_append(sb, ")");
                } else if (strcmp(fn, "ffi_call") == 0) {
                    if (node->child_count > 1 && node->children[1]->type == AST_LITERAL && node->children[1]->value) {
                        const char *rt = node->children[1]->value;
                        const char *cfn = "sub_ffi_call_int";
                        if (strcmp(rt, "float") == 0 || strcmp(rt, "double") == 0) cfn = "sub_ffi_call_float";
                        else if (strcmp(rt, "string") == 0 || strcmp(rt, "str") == 0) cfn = "sub_ffi_call_str";
                        else if (strcmp(rt, "bool") == 0) cfn = "sub_ffi_call_bool";
                        else if (strcmp(rt, "void") == 0) cfn = "sub_ffi_call_void";
                        sb_append(sb, "%s((long long)(", cfn);
                        if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                        sb_append(sb, "), ");
                        emit_ffi_args_expr(sb, node->child_count > 2 ? node->children[2] : NULL);
                        sb_append(sb, ")");
                    } else {
                        sb_append(sb, "sub_ffi_call_dyn_int((long long)(");
                        if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "-1");
                        sb_append(sb, "), (const char*)(");
                        if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"int\"");
                        sb_append(sb, "), ");
                        emit_ffi_args_expr(sb, node->child_count > 2 ? node->children[2] : NULL);
                        sb_append(sb, ")");
                    }
                } else if (strcmp(fn, "ffi_alloc") == 0) {
                    sb_append(sb, "sub_ffi_alloc((long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "ffi_free") == 0) {
                    sb_append(sb, "sub_ffi_free((long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "ffi_read_str") == 0) {
                    sb_append(sb, "sub_ffi_read_str((long long)(");
                    if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                    sb_append(sb, "))");
                } else if (strcmp(fn, "ffi_write_bytes") == 0) {
                    if (node->child_count > 1 && infer_expr_type(node->children[1]) == TYPE_ARRAY) {
                        sb_append(sb, "sub_ffi_write_bytes_arr((long long)(");
                        if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                        sb_append(sb, "), (SubArray*)(");
                        generate_expression(sb, node->children[1]);
                        sb_append(sb, "))");
                    } else {
                        sb_append(sb, "sub_ffi_write_bytes((long long)(");
                        if (node->child_count > 0) generate_expression(sb, node->children[0]); else sb_append(sb, "0");
                        sb_append(sb, "), (const char*)(");
                        if (node->child_count > 1) generate_expression(sb, node->children[1]); else sb_append(sb, "\"\"");
                        sb_append(sb, "))");
                    }
                } else {
                    char fn_buf[160];
                    ASTNode *fdecl = find_fn_decl(fn);
                    const char *base_cname = sanitize_c_identifier(fn, fn_buf, sizeof(fn_buf));
                    char ffi_cname[192];
                    const char *cname = base_cname;
                    if (fdecl && is_ffi_fn_decl(fdecl)) {
                        snprintf(ffi_cname, sizeof(ffi_cname), "_sub_ffi_fn_%s", base_cname);
                        cname = ffi_cname;
                    }
                    if (fdecl && node->child_count > 1) {
                        int seq = g_loop_seq++;
                        sb_append(sb, "({ ");
                        for (int i = 0; i < node->child_count; i++) {
                            const char *pt = (i < fdecl->child_count)
                                ? c_param_type(fdecl->children[i]) : "long long";
                            sb_append(sb, "%s _ca%d_%d = ", pt, seq, i);
                            if (i < fdecl->child_count)
                                emit_c_converted_expr(sb, node->children[i], pt);
                            else
                                generate_expression(sb, node->children[i]);
                            sb_append(sb, "; ");
                        }
                        sb_append(sb, "%s(", cname);
                        for (int i = 0; i < node->child_count; i++) {
                            if (i > 0) sb_append(sb, ", ");
                            sb_append(sb, "_ca%d_%d", seq, i);
                        }
                        sb_append(sb, "); })");
                    } else {
                        sb_append(sb, "%s(", cname);
                        for (int i = 0; i < node->child_count; i++) {
                            if (i > 0) sb_append(sb, ", ");
                            if (fdecl && i < fdecl->child_count)
                                emit_c_converted_expr(sb, node->children[i], c_param_type(fdecl->children[i]));
                            else
                                generate_expression(sb, node->children[i]);
                        }
                        sb_append(sb, ")");
                    }
                }
            }
            break;
            
        default:
            break;
    }
}

/* Generate code for a single AST node */
static DataType find_return_type_recursive(ASTNode *node) {
    if (!node) return TYPE_UNKNOWN;
    if (node->type == AST_RETURN_STMT) {
        ASTNode *val = node->right ? node->right : node->left;
        if (val) {
            if (expr_is_null_literal(val)) return TYPE_UNKNOWN;
            DataType t = infer_expr_type(val);
            if (t == TYPE_UNKNOWN || t == TYPE_AUTO) t = val->data_type;
            if (t == TYPE_NULL || t == TYPE_UNKNOWN || t == TYPE_AUTO || t == TYPE_GENERIC)
                return TYPE_UNKNOWN;
            return t;
        }
        return TYPE_VOID;
    }
    DataType ret = find_return_type_recursive(node->body);
    if (ret != TYPE_UNKNOWN && ret != TYPE_VOID) return ret;
    ret = find_return_type_recursive(node->left);
    if (ret != TYPE_UNKNOWN && ret != TYPE_VOID) return ret;
    ret = find_return_type_recursive(node->right);
    if (ret != TYPE_UNKNOWN && ret != TYPE_VOID) return ret;
    if (node->children) {
        for (int i = 0; i < node->child_count; i++) {
            ret = find_return_type_recursive(node->children[i]);
            if (ret != TYPE_UNKNOWN && ret != TYPE_VOID) return ret;
        }
    }
    if (node->next) {
        return find_return_type_recursive(node->next);
    }
    return TYPE_UNKNOWN;
}

static int g_break_switch = -1;
static int g_break_used = 0;
static Globals g_globals;
static const char *g_cur_fn_ret = "long long";

static int join_elem_kind(ASTNode *arr) {
    return elem_kind_code(infer_elem_type(arr));
}

static DataType resolved_decl_dt(ASTNode *node) {
    if (!node) return TYPE_INT;
    DataType dt = node->data_type;
    if (dt == TYPE_UNKNOWN || dt == TYPE_AUTO || dt == TYPE_NULL) {
        dt = infer_var_type_by_name(node->value, dt);
        if ((dt == TYPE_UNKNOWN || dt == TYPE_AUTO || dt == TYPE_NULL) && node->right) {
            DataType rt = infer_expr_type(node->right);
            if (rt != TYPE_UNKNOWN && rt != TYPE_AUTO && rt != TYPE_NULL) dt = rt;
        }
    }
    if (dt == TYPE_ARRAY ||
        (node->right && (node->right->type == AST_ARRAY_LITERAL ||
         (node->right->type == AST_CALL_EXPR && node->right->left &&
          node->right->left->type == AST_MEMBER_ACCESS &&
          node->right->left->value &&
          strcmp(node->right->left->value, "split") == 0) ||
         (node->right->type == AST_CALL_EXPR && node->right->value &&
          strcmp(node->right->value, "split") == 0))))
        return TYPE_ARRAY;
    if (dt == TYPE_OBJECT ||
        (node->right && node->right->type == AST_OBJECT_LITERAL))
        return TYPE_OBJECT;
    return dt;
}

static const char* c_decl_type(ASTNode *node) {
    switch (resolved_decl_dt(node)) {
    case TYPE_STRING: return "char *";
    case TYPE_BOOL:   return "bool ";
    case TYPE_FLOAT:  return "double ";
    case TYPE_ARRAY:  return "SubArray *";
    case TYPE_OBJECT: return "SubObject *";
    default:          return "long long ";
    }
}

static void c_decl_init(StringBuilder *sb, ASTNode *node) {
    const char *type = c_decl_type(node);
    if (!node->right || expr_is_null_literal(node->right)) {
        if (node->right) sb_append(sb, " = 0");
        return;
    }
    if (strcmp(type, "char *") == 0) {
        if (is_obj_slot_expr(node->right)) {
            sb_append(sb, " = sub_obj_gets(");
            emit_obj_base_and_key(sb, node->right);
            sb_append(sb, ")");
        } else if (is_arr_slot_expr(node->right)) {
            sb_append(sb, " = sub_array_gets(");
            emit_arr_base_and_idx(sb, node->right);
            sb_append(sb, ")");
        } else {
            sb_append(sb, " = sub_strdup((const char*)(");
            generate_expression(sb, node->right);
            sb_append(sb, "))");
        }
    } else {
        sb_append(sb, " = ");
        emit_c_converted_expr(sb, node->right, type);
    }
}

static void gen_c_numeric_compound(StringBuilder *sb, const char *op,
                                   const char *old_expr, DataType lhs_t,
                                   ASTNode *rhs, DataType *out_t) {
    DataType rt = rhs ? infer_expr_type(rhs) : TYPE_INT;
    if (strcmp(op, "&=") == 0 || strcmp(op, "|=") == 0 || strcmp(op, "^=") == 0 ||
        strcmp(op, "<<=") == 0 || strcmp(op, ">>=") == 0) {
        *out_t = TYPE_INT;
        if (strcmp(op, "<<=") == 0 || strcmp(op, ">>=") == 0) {
            sb_append(sb, "%s((long long)(%s), (long long)(",
                      strcmp(op, "<<=") == 0 ? "sub_shl" : "sub_shr", old_expr);
            generate_expression(sb, rhs);
            sb_append(sb, "))");
        } else {
            sb_append(sb, "((long long)(%s) %c (long long)(", old_expr, op[0]);
            generate_expression(sb, rhs);
            sb_append(sb, "))");
        }
        return;
    }
    if (strcmp(op, "**=") == 0) {
        int as_int = (lhs_t == TYPE_INT && rt == TYPE_INT && !exponent_is_negative(rhs));
        *out_t = as_int ? TYPE_INT : TYPE_FLOAT;
        sb_append(sb, as_int ? "sub_ipow((long long)(%s), (long long)("
                             : "pow((double)(%s), (double)(", old_expr);
        generate_expression(sb, rhs);
        sb_append(sb, "))");
        return;
    }
    int is_flt = (lhs_t == TYPE_FLOAT || rt == TYPE_FLOAT);
    *out_t = is_flt ? TYPE_FLOAT : TYPE_INT;
    const char *cast = is_flt ? "(double)" : "(long long)";
    if (strcmp(op, "/=") == 0 || strcmp(op, "%=") == 0) {
        int is_div = (op[0] == '/');
        sb_append(sb, "%s(%s(%s), %s(",
                  is_flt ? (is_div ? "sub_fdiv" : "sub_fmod")
                         : (is_div ? "sub_idiv" : "sub_mod"),
                  cast, old_expr, cast);
        generate_expression(sb, rhs);
        sb_append(sb, "))");
    } else {
        sb_append(sb, "(%s(%s) %c %s(", cast, old_expr, op[0], cast);
        generate_expression(sb, rhs);
        sb_append(sb, "))");
    }
}

static void gen_c_obj_assign(StringBuilder *sb, int indent, ASTNode *slot,
                             const char *op, ASTNode *rhs) {
    int is_plain = (!op || strcmp(op, "=") == 0);
    int is_member = (slot->type == AST_MEMBER_ACCESS);
    indent_code(sb, indent);
    sb_append(sb, "do { SubObject *_o = (SubObject*)(");
    generate_expression(sb, slot->left);
    sb_append(sb, "); const char *_k = ");
    if (is_member) {
        char *esc = escape_c_string_literal(slot->value ? slot->value : "");
        sb_append(sb, "\"%s\"", esc);
        free(esc);
    } else if (slot->right && slot->right->type == AST_LITERAL &&
               slot->right->data_type == TYPE_STRING && slot->right->value) {
        char *esc = escape_c_string_literal(slot->right->value);
        sb_append(sb, "\"%s\"", esc);
        free(esc);
    } else {
        sb_append(sb, "(const char*)(");
        generate_expression(sb, slot->right);
        sb_append(sb, ")");
    }
    sb_append(sb, "; ");
    if (is_plain) {
        if (is_obj_slot_expr(rhs)) {
            sb_append(sb, "sub_obj_copy_slot(_o, _k, ");
            emit_obj_base_and_key(sb, rhs);
            sb_append(sb, "); ");
        } else {
            DataType vt = rhs ? infer_expr_type(rhs) : TYPE_INT;
            sb_append(sb, "sub_obj_set(_o, _k, %d, ", val_kind_code(rhs, TYPE_INT));
            gen_elem_in(sb, rhs, vt);
            sb_append(sb, "); ");
        }
    } else {
        DataType lt = infer_expr_type(slot);
        DataType rt = rhs ? infer_expr_type(rhs) : TYPE_INT;
        if (strcmp(op, "+=") == 0 && (lt == TYPE_STRING || rt == TYPE_STRING)) {
            sb_append(sb, "char *_nv = sub_str_concat(sub_obj_gets(_o, _k), ");
            gen_as_cstr(sb, rhs);
            sb_append(sb, "); sub_obj_set(_o, _k, GEN_VK_STRING, (long long)(intptr_t)_nv); ");
        } else if (strcmp(op, "+=") == 0 && lt == TYPE_GENERIC) {
            sb_append(sb, "sub_obj_compound_add(_o, _k, %d, ", val_kind_code(rhs, TYPE_INT));
            gen_elem_in(sb, rhs, rt);
            sb_append(sb, "); ");
        } else {
            DataType out_t = TYPE_INT;
            const char *old_expr = (lt == TYPE_FLOAT) ? "sub_dbl(sub_obj_get(_o, _k))" : "sub_obj_get(_o, _k)";
            sb_append(sb, "%s _nv = ", (lt == TYPE_FLOAT || rt == TYPE_FLOAT) ? "double" : "long long");
            gen_c_numeric_compound(sb, op, old_expr,
                                   (lt == TYPE_FLOAT) ? TYPE_FLOAT : TYPE_INT, rhs, &out_t);
            if (out_t == TYPE_FLOAT)
                sb_append(sb, "; sub_obj_set(_o, _k, GEN_VK_FLOAT, sub_bits((double)_nv)); ");
            else
                sb_append(sb, "; sub_obj_set(_o, _k, GEN_VK_INT, (long long)_nv); ");
        }
    }
    sb_append(sb, "} while (0);\n");
}

static void generate_node(StringBuilder *sb, ASTNode *node, int indent) {
    if (!node) return;
    
    switch (node->type) {
        case AST_PROGRAM:
        case AST_BLOCK:
            for (ASTNode *stmt = block_first(node); stmt != NULL; stmt = stmt->next) {
                generate_node(sb, stmt, indent);
            }
            break;
            
        case AST_CLASS_DECL:
            sb_append(sb, "/* class %s */\n", node->value ? node->value : "Class");
            break;

        case AST_VAR_DECL:
        case AST_CONST_DECL: {
            indent_code(sb, indent);
            char id_buf[128];
            const char *vname = node->value
                ? sanitize_c_identifier(node->value, id_buf, sizeof(id_buf))
                : "var";
            if (!globals_is_decl(&g_globals, node))
                sb_append(sb, "%s%s", c_decl_type(node), vname);
            else
                sb_append(sb, "%s", vname);
            c_decl_init(sb, node);
            sb_append(sb, ";\n");
            break;
        }

        case AST_FUNCTION_DECL: {
            ASTNode *prev_fn = infer_enter_function(node);
            const char *prev_ret = g_cur_fn_ret;
            g_cur_fn_ret = c_fn_ret_type(node);
            sb_append(sb, "\n");
            emit_c_fn_signature(sb, node);
            sb_append(sb, " {\n");
            if (node->body) {
                generate_node(sb, node->body, indent + 1);
            }
            sb_append(sb, "}\n\n");
            g_cur_fn_ret = prev_ret;
            infer_enter_function(prev_fn);
            break;
        }
            
        case AST_IF_STMT:
            indent_code(sb, indent);
            sb_append(sb, "if (");
            gen_truth(sb, node->condition);
            sb_append(sb, ") {\n");
            generate_node(sb, node->body, indent + 1);
            indent_code(sb, indent);
            sb_append(sb, "}");
            if (node->right) {
                if (node->right->type == AST_IF_STMT) {
                    sb_append(sb, " else ");
                    generate_node(sb, node->right, indent);
                } else {
                    sb_append(sb, " else {\n");
                    generate_node(sb, node->right, indent + 1);
                    indent_code(sb, indent);
                    sb_append(sb, "}\n");
                }
            } else {
                sb_append(sb, "\n");
            }
            break;
            
        case AST_FOR_STMT:
            indent_code(sb, indent);
            {
                const char *var = node->value ? node->value : "i";
                if (node->children && node->child_count > 0 &&
                    node->children[0]->type == AST_RANGE_EXPR) {
                    ASTNode *range = node->children[0];
                    sb_append(sb, "for (long long %s = ", var);
                    if (range->right) {
                        if (range->left) generate_expression(sb, range->left);
                        else sb_append(sb, "0");
                        sb_append(sb, "; %s < ", var);
                        generate_expression(sb, range->right);
                    } else if (range->left) {
                        sb_append(sb, "0; %s < ", var);
                        generate_expression(sb, range->left);
                    } else {
                        sb_append(sb, "0; %s < 10", var);
                    }
                    sb_append(sb, "; %s++) {\n", var);
                } else if (node->condition) {
                    const char *lvar = node->value ? node->value : "item";
                    int seq = g_loop_seq++;
                    DataType ct = infer_expr_type(node->condition);
                    if (ct == TYPE_STRING || node->condition->data_type == TYPE_STRING) {
                        sb_append(sb, "const char *_str_%d = sub_cstr((const char*)(", seq);
                        generate_expression(sb, node->condition);
                        sb_append(sb, "));\n");
                        indent_code(sb, indent);
                        sb_append(sb, "for (long long _idx_%d = 0; _str_%d && _str_%d[_idx_%d]; _idx_%d++) {\n",
                                  seq, seq, seq, seq, seq);
                        indent_code(sb, indent + 1);
                        sb_append(sb, "char *%s = sub_str_char_at(_str_%d, _idx_%d);\n", lvar, seq, seq);
                    } else {
                        sb_append(sb, "SubArray *_arr_%d = (SubArray*)(", seq);
                        generate_expression(sb, node->condition);
                        sb_append(sb, ");\n");
                        indent_code(sb, indent);
                        sb_append(sb, "for (long long _idx_%d = 0; _arr_%d && _idx_%d < _arr_%d->count; _idx_%d++) {\n",
                                  seq, seq, seq, seq, seq);
                        indent_code(sb, indent + 1);
                        DataType el = infer_elem_type(node->condition);
                        sb_append(sb, "%s %s = ", elem_c_type(el), lvar);
                        gen_elem_out_open(sb, el);
                        sb_append(sb, "_arr_%d->items[_idx_%d]);\n", seq, seq);
                    }
                } else {
                    sb_append(sb, "for (long long %s = 0; %s < 10; %s++) {\n", var, var, var);
                }
            }
            { int sv = g_break_switch; g_break_switch = -1;
              generate_node(sb, node->body, indent + 1);
              g_break_switch = sv; }
            indent_code(sb, indent);
            sb_append(sb, "}\n");
            break;
            
        case AST_WHILE_STMT:
            indent_code(sb, indent);
            sb_append(sb, "while (");
            gen_truth(sb, node->condition);
            sb_append(sb, ") {\n");
            { int sv = g_break_switch; g_break_switch = -1;
              generate_node(sb, node->body, indent + 1);
              g_break_switch = sv; }
            indent_code(sb, indent);
            sb_append(sb, "}\n");
            break;
            
        case AST_RETURN_STMT:
            indent_code(sb, indent);
            if (!node->right || strcmp(g_cur_fn_ret, "void") == 0) {
                sb_append(sb, "return;\n");
            } else {
                sb_append(sb, "return ");
                emit_c_converted_expr(sb, node->right, g_cur_fn_ret);
                sb_append(sb, ";\n");
            }
            break;
            
        case AST_CALL_EXPR:
        case AST_UNARY_EXPR:
        case AST_BINARY_EXPR:
        case AST_ARRAY_ACCESS:
        case AST_MEMBER_ACCESS:
        case AST_IDENTIFIER:
            indent_code(sb, indent);
            generate_expression(sb, node);
            sb_append(sb, ";\n");
            break;
            
        case AST_ASSIGN_STMT: {
            const char *op = node->value ? node->value : "=";
            int is_plain = (strcmp(op, "=") == 0);
            if (node->left && node->left->type == AST_ARRAY_ACCESS) {
                if (infer_expr_type(node->left->left) == TYPE_OBJECT) {
                    gen_c_obj_assign(sb, indent, node->left, op, node->right);
                } else {
                    DataType elem = infer_elem_type(node->left->left);
                    indent_code(sb, indent);
                    sb_append(sb, "do { SubArray *_a = (SubArray*)(");
                    generate_expression(sb, node->left->left);
                    sb_append(sb, "); long long _i = (long long)(");
                    generate_expression(sb, node->left->right);
                    sb_append(sb, "); ");
                    if (is_plain) {
                        if (is_obj_slot_expr(node->right)) {
                            sb_append(sb, "sub_array_set_from_obj(_a, _i, ");
                            emit_obj_base_and_key(sb, node->right);
                            sb_append(sb, "); ");
                        } else {
                            sb_append(sb, "sub_array_set_k(_a, _i, %d, ",
                                      val_kind_code(node->right, elem));
                            gen_elem_in(sb, node->right, elem);
                            sb_append(sb, "); ");
                        }
                    } else {
                        DataType rt = node->right ? infer_expr_type(node->right) : TYPE_INT;
                        if (strcmp(op, "+=") == 0 && (elem == TYPE_STRING || rt == TYPE_STRING)) {
                            sb_append(sb, "char *_nv = sub_str_concat(sub_cstr((const char*)(intptr_t)sub_array_get(_a, _i)), ");
                            gen_as_cstr(sb, node->right);
                            sb_append(sb, "); sub_array_set_k(_a, _i, GEN_VK_STRING, (long long)(intptr_t)_nv); ");
                        } else {
                            DataType out_t = TYPE_INT;
                            const char *old_expr = (elem == TYPE_FLOAT) ? "sub_dbl(sub_array_get(_a, _i))" : "sub_array_get(_a, _i)";
                            sb_append(sb, "%s _nv = ", (elem == TYPE_FLOAT || rt == TYPE_FLOAT) ? "double" : "long long");
                            gen_c_numeric_compound(sb, op, old_expr,
                                                   (elem == TYPE_FLOAT) ? TYPE_FLOAT : TYPE_INT, node->right, &out_t);
                            if (out_t == TYPE_FLOAT)
                                sb_append(sb, "; sub_array_set_k(_a, _i, GEN_VK_FLOAT, sub_bits((double)_nv)); ");
                            else
                                sb_append(sb, "; sub_array_set_k(_a, _i, GEN_VK_INT, (long long)_nv); ");
                        }
                    }
                    sb_append(sb, "} while (0);\n");
                }
            } else if (node->left && node->left->type == AST_MEMBER_ACCESS &&
                       node->left->value) {
                gen_c_obj_assign(sb, indent, node->left, op, node->right);
            } else {
                const char *vname = (node->left && node->left->value) ? node->left->value : "var";
                DataType lt = infer_var_type_by_name(vname, node->left ? node->left->data_type : TYPE_INT);
                DataType rt = node->right ? infer_expr_type(node->right) : TYPE_INT;
                const char *want_ct = c_type_from_dt(lt, 0, 0);
                indent_code(sb, indent);
                if (is_plain) {
                    generate_expression(sb, node->left);
                    sb_append(sb, " = ");
                    emit_c_converted_expr(sb, node->right, want_ct);
                    sb_append(sb, ";\n");
                } else if (strcmp(op, "+=") == 0 && (lt == TYPE_STRING || rt == TYPE_STRING)) {
                    generate_expression(sb, node->left);
                    sb_append(sb, " = sub_str_concat(sub_cstr((const char*)(");
                    generate_expression(sb, node->left);
                    sb_append(sb, ")), ");
                    gen_as_cstr(sb, node->right);
                    sb_append(sb, ");\n");
                } else if (strcmp(op, "**=") == 0 || strcmp(op, "/=") == 0 ||
                           strcmp(op, "%=") == 0 || strcmp(op, "<<=") == 0 ||
                           strcmp(op, ">>=") == 0 || strcmp(op, "&=") == 0 ||
                           strcmp(op, "|=") == 0 || strcmp(op, "^=") == 0) {
                    DataType out_t = TYPE_INT;
                    char lhs_buf[160];
                    char id_buf[128];
                    const char *sn = sanitize_c_identifier(vname, id_buf, sizeof(id_buf));
                    snprintf(lhs_buf, sizeof(lhs_buf), "%s", sn);
                    sb_append(sb, "%s = ", sn);
                    gen_c_numeric_compound(sb, op, lhs_buf, lt, node->right, &out_t);
                    sb_append(sb, ";\n");
                } else {
                    generate_expression(sb, node->left);
                    sb_append(sb, " %s ", op);
                    generate_expression(sb, node->right);
                    sb_append(sb, ";\n");
                }
            }
            break;
        }

        case AST_DO_WHILE_STMT:
            indent_code(sb, indent);
            sb_append(sb, "do {\n");
            { int sv = g_break_switch; g_break_switch = -1;
              generate_node(sb, node->body, indent + 1);
              g_break_switch = sv; }
            indent_code(sb, indent);
            sb_append(sb, "} while (");
            gen_truth(sb, node->condition);
            sb_append(sb, ");\n");
            break;

        case AST_BREAK_STMT:
            indent_code(sb, indent);
            if (g_break_switch >= 0) {
                sb_append(sb, "goto _sw%d_end;\n", g_break_switch);
                g_break_used = 1;
            }
            else                     sb_append(sb, "break;\n");
            break;

        case AST_CONTINUE_STMT:
            indent_code(sb, indent);
            sb_append(sb, "continue;\n");
            break;

        case AST_SWITCH_STMT: {
            /* An if/else chain rather than a C `switch`. SUB matches on any
               value, including strings and floats, and allows a case value
               that is not a compile-time constant -- none of which a C
               `switch` label can express. Cases do not fall through, so the
               chain is also the exact semantics, not an approximation. */
            static int sw_depth = 0;
            DataType st = infer_expr_type(node->condition);
            const char *ctype = st == TYPE_FLOAT  ? "double"
                              : st == TYPE_STRING ? "const char*"
                              : st == TYPE_BOOL   ? "int"
                                                  : "long long";
            int id = sw_depth++;
            int used_sv = g_break_used;
            g_break_used = 0;

            indent_code(sb, indent);
            sb_append(sb, "{\n");
            indent_code(sb, indent + 1);
            sb_append(sb, "%s _sw%d = (", ctype, id);
            generate_expression(sb, node->condition);
            sb_append(sb, ");\n");
            sb_append(sb, "        (void)_sw%d;\n", id);

            ASTNode *deflt = NULL;
            int emitted = 0;
            for (int i = 0; i < node->child_count; i++) {
                ASTNode *clause = node->children[i];
                if (!clause) continue;
                if (clause->type == AST_DEFAULT_CLAUSE) { deflt = clause; continue; }
                if (clause->type != AST_CASE_CLAUSE || clause->child_count == 0) continue;

                indent_code(sb, indent + 1);
                sb_append(sb, "%sif (", emitted ? "} else " : "");
                for (int j = 0; j < clause->child_count; j++) {
                    if (j > 0) sb_append(sb, " || ");
                    if (st == TYPE_STRING) {
                        sb_append(sb, "strcmp(_sw%d, ", id);
                        generate_expression(sb, clause->children[j]);
                        sb_append(sb, ") == 0");
                    } else {
                        sb_append(sb, "_sw%d == (", id);
                        generate_expression(sb, clause->children[j]);
                        sb_append(sb, ")");
                    }
                }
                sb_append(sb, ") {\n");
                if (clause->body) {
                    int sv = g_break_switch; g_break_switch = id;
                    generate_node(sb, clause->body, indent + 2);
                    g_break_switch = sv;
                }
                emitted = 1;
            }

            if (deflt) {
                indent_code(sb, indent + 1);
                sb_append(sb, "%s{\n", emitted ? "} else " : "");
                if (deflt->body) {
                    int sv = g_break_switch; g_break_switch = id;
                    generate_node(sb, deflt->body, indent + 2);
                    g_break_switch = sv;
                }
                emitted = 1;
            }
            if (emitted) {
                indent_code(sb, indent + 1);
                sb_append(sb, "}\n");
            }
            /* `break` inside a case jumps here; the label needs a statement
               after it. Only written when something actually jumps to it. */
            if (g_break_used) sb_append(sb, "_sw%d_end: (void)0;\n", id);
            g_break_used = used_sv;
            indent_code(sb, indent);
            sb_append(sb, "}\n");
            break;
        }

        case AST_TRY_STMT:
            indent_code(sb, indent);
            sb_append(sb, "{\n");
            if (node->body) generate_node(sb, node->body, indent + 1);
            if (node->right && node->right->type == AST_CATCH_CLAUSE) {
                indent_code(sb, indent + 1);
                if (node->right->value) {
                    sb_append(sb, "/* catch (%s) */\n", node->right->value);
                }
                if (node->right->body) generate_node(sb, node->right->body, indent + 1);
            }
            indent_code(sb, indent);
            sb_append(sb, "}\n");
            break;

        case AST_THROW_STMT:
            indent_code(sb, indent);
            sb_append(sb, "/* throw */;\n");
            break;
            
        case AST_EMBED_CODE:
        case AST_EMBED_C:
            if (node->value && (!node->metadata || strcasecmp((const char*)node->metadata, "c") == 0)) {
                sb_append(sb, "\n/* Embedded C code */\n");
                sb_append(sb, "%s\n", node->value);
            }
            break;
            
        case AST_EMBED_CPP:
            if (node->value && (!node->metadata || strcasecmp((const char*)node->metadata, "cpp") == 0 || strcasecmp((const char*)node->metadata, "c++") == 0)) {
                sb_append(sb, "\n/* Embedded C++ code */\n");
                sb_append(sb, "#ifdef __cplusplus\n");
                sb_append(sb, "%s\n", node->value);
                sb_append(sb, "#endif\n");
            }
            break;
            
        default:
            for (int i = 0; i < node->child_count; i++) {
                generate_node(sb, node->children[i], indent);
            }
            break;
    }
}

/* True when the program calls a net_* builtin, so the C prelude only pulls
   in the socket headers (and their name collisions) when they are used. */
static bool ast_uses_net_builtin(ASTNode *n) {
    if (!n) return false;
    if (n->type == AST_CALL_EXPR && n->value &&
        (!strcmp(n->value, "net_fetch") || !strcmp(n->value, "net_post") ||
         !strcmp(n->value, "net_download")))
        return true;
    if (ast_uses_net_builtin(n->body) || ast_uses_net_builtin(n->left) ||
        ast_uses_net_builtin(n->right) || ast_uses_net_builtin(n->condition))
        return true;
    for (int i = 0; i < n->child_count; i++)
        if (ast_uses_net_builtin(n->children[i]))
            return true;
    return false;
}

/* True when the program calls system/filesystem builtins that need
   <sys/stat.h>/<dirent.h>/<unistd.h> (avoiding <unistd.h> truncate() collisions
   on simple numeric/stdlib programs such as conformance case 19). */
static bool ast_uses_sys_builtin(ASTNode *n) {
    if (!n) return false;
    if (n->type == AST_CALL_EXPR && n->value &&
        (!strcmp(n->value, "read_file") || !strcmp(n->value, "write_file") ||
         !strcmp(n->value, "append_file") || !strcmp(n->value, "read_bytes") ||
         !strcmp(n->value, "write_bytes") || !strcmp(n->value, "file_exists") ||
         !strcmp(n->value, "is_dir") || !strcmp(n->value, "mkdir") ||
         !strcmp(n->value, "list_dir") || !strcmp(n->value, "remove") ||
         !strcmp(n->value, "rename") || !strcmp(n->value, "chmod") ||
         !strcmp(n->value, "cwd") || !strcmp(n->value, "sha256_file")))
        return true;
    if (ast_uses_sys_builtin(n->left) || ast_uses_sys_builtin(n->right) ||
        ast_uses_sys_builtin(n->condition))
        return true;
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++)
            if (ast_uses_sys_builtin(n->children[i]))
                return true;
        if (n->body && n->children[0] != n->body)
            if (ast_uses_sys_builtin(n->body)) return true;
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next)
            if (ast_uses_sys_builtin(s)) return true;
    }
    return false;
}

static bool ast_uses_tcp_http_builtin(ASTNode *n) {
    if (!n) return false;
    if (n->type == AST_CALL_EXPR && n->value &&
        (!strcmp(n->value, "tcp_listen") || !strcmp(n->value, "tcp_accept") ||
         !strcmp(n->value, "tcp_connect") || !strcmp(n->value, "tcp_read") ||
         !strcmp(n->value, "tcp_write") || !strcmp(n->value, "tcp_close") ||
         !strcmp(n->value, "tcp_peer") || !strcmp(n->value, "tcp_port") ||
         !strcmp(n->value, "http_read_request") || !strcmp(n->value, "http_send_response") ||
         !strcmp(n->value, "http_respond")))
        return true;
    if (ast_uses_tcp_http_builtin(n->left) || ast_uses_tcp_http_builtin(n->right) ||
        ast_uses_tcp_http_builtin(n->condition))
        return true;
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++)
            if (ast_uses_tcp_http_builtin(n->children[i])) return true;
        if (n->body && n->children[0] != n->body)
            if (ast_uses_tcp_http_builtin(n->body)) return true;
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next)
            if (ast_uses_tcp_http_builtin(s)) return true;
    }
    return false;
}

static bool ast_uses_tls_builtin(ASTNode *n) {
    if (!n) return false;
    if (n->type == AST_CALL_EXPR && n->value &&
        (!strcmp(n->value, "tls_available") || !strcmp(n->value, "tls_version") ||
         !strcmp(n->value, "tls_last_error") || !strcmp(n->value, "tls_listen") ||
         !strcmp(n->value, "tls_accept") || !strcmp(n->value, "tls_connect") ||
         !strcmp(n->value, "tls_read") || !strcmp(n->value, "tls_write") ||
         !strcmp(n->value, "tls_close") || !strcmp(n->value, "tls_port") ||
         !strcmp(n->value, "tls_peer") || !strcmp(n->value, "tls_info") ||
         !strcmp(n->value, "https_read_request") || !strcmp(n->value, "https_send_response") ||
         !strcmp(n->value, "https_respond") || !strcmp(n->value, "https_request") ||
         !strcmp(n->value, "https_download")))
        return true;
    if (ast_uses_tls_builtin(n->left) || ast_uses_tls_builtin(n->right) ||
        ast_uses_tls_builtin(n->condition))
        return true;
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++)
            if (ast_uses_tls_builtin(n->children[i])) return true;
        if (n->body && n->children[0] != n->body)
            if (ast_uses_tls_builtin(n->body)) return true;
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next)
            if (ast_uses_tls_builtin(s)) return true;
    }
    return false;
}

static bool ast_uses_exec_builtin(ASTNode *n) {
    if (!n) return false;
    if (n->type == AST_CALL_EXPR && n->value &&
        (!strcmp(n->value, "exec") || !strcmp(n->value, "exec_argv")))
        return true;
    if (ast_uses_exec_builtin(n->left) || ast_uses_exec_builtin(n->right) ||
        ast_uses_exec_builtin(n->condition))
        return true;
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++)
            if (ast_uses_exec_builtin(n->children[i])) return true;
        if (n->body && n->children[0] != n->body)
            if (ast_uses_exec_builtin(n->body)) return true;
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next)
            if (ast_uses_exec_builtin(s)) return true;
    }
    return false;
}

static bool is_json_stdlib_fn(const char *name) {
    if (!name) return false;
    if (strncmp(name, "_json_", 6) == 0) return true;
    return !strcmp(name, "json_parse") || !strcmp(name, "json_parse_array") ||
           !strcmp(name, "json_stringify") || !strcmp(name, "json_valid") ||
           !strcmp(name, "json_get_str") ||
           !strcmp(name, "json_get_int") || !strcmp(name, "json_get_bool") ||
           !strcmp(name, "json_get_obj") || !strcmp(name, "json_get_arr");
}

static bool ast_uses_json_builtin(ASTNode *n) {
    if (!n) return false;
    if (n->type == AST_FUNCTION_DECL && is_json_stdlib_fn(n->value))
        return false;
    if (n->type == AST_CALL_EXPR && n->value &&
        (!strcmp(n->value, "json_parse") || !strcmp(n->value, "json_parse_array") ||
         !strcmp(n->value, "json_stringify") || !strcmp(n->value, "json_valid") ||
         !strcmp(n->value, "json_get_str") ||
         !strcmp(n->value, "json_get_int") || !strcmp(n->value, "json_get_bool") ||
         !strcmp(n->value, "json_get_obj") || !strcmp(n->value, "json_get_arr")))
        return true;
    if (ast_uses_json_builtin(n->left) || ast_uses_json_builtin(n->right) ||
        ast_uses_json_builtin(n->condition))
        return true;
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++)
            if (ast_uses_json_builtin(n->children[i])) return true;
        if (n->body && n->children[0] != n->body)
            if (ast_uses_json_builtin(n->body)) return true;
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next)
            if (ast_uses_json_builtin(s)) return true;
    }
    return false;
}

static bool ast_uses_db_builtin(ASTNode *n) {
    if (!n) return false;
    if (n->type == AST_CALL_EXPR && n->value &&
        (!strcmp(n->value, "db_sqlite_available") || !strcmp(n->value, "db_sqlite_version") ||
         !strcmp(n->value, "db_last_error") || !strcmp(n->value, "db_open") ||
         !strcmp(n->value, "sqlite_open") || !strcmp(n->value, "pg_connect") ||
         !strcmp(n->value, "db_close") || !strcmp(n->value, "db_driver") ||
         !strcmp(n->value, "db_exec") || !strcmp(n->value, "db_query") ||
         !strcmp(n->value, "db_begin") || !strcmp(n->value, "db_commit") ||
         !strcmp(n->value, "db_rollback")))
        return true;
    if (ast_uses_db_builtin(n->left) || ast_uses_db_builtin(n->right) ||
        ast_uses_db_builtin(n->condition))
        return true;
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++)
            if (ast_uses_db_builtin(n->children[i])) return true;
        if (n->body && n->children[0] != n->body)
            if (ast_uses_db_builtin(n->body)) return true;
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next)
            if (ast_uses_db_builtin(s)) return true;
    }
    return false;
}

static bool ast_uses_ffi_builtin(ASTNode *n) {
    if (!n) return false;
    if (n->type == AST_FFI_DECL) return true;
    if (n->type == AST_CALL_EXPR && n->value &&
        (!strcmp(n->value, "ffi_open") || !strcmp(n->value, "ffi_sym") ||
         !strcmp(n->value, "ffi_close") || !strcmp(n->value, "ffi_error") ||
         !strcmp(n->value, "ffi_call") || !strcmp(n->value, "ffi_call_int") ||
         !strcmp(n->value, "ffi_call_float") || !strcmp(n->value, "ffi_call_str") ||
         !strcmp(n->value, "ffi_call_void") || !strcmp(n->value, "ffi_alloc") ||
         !strcmp(n->value, "ffi_free") || !strcmp(n->value, "ffi_read_str") ||
         !strcmp(n->value, "ffi_write_bytes")))
        return true;
    if (ast_uses_ffi_builtin(n->left) || ast_uses_ffi_builtin(n->right) ||
        ast_uses_ffi_builtin(n->condition))
        return true;
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++)
            if (ast_uses_ffi_builtin(n->children[i])) return true;
        if (n->body && n->children[0] != n->body)
            if (ast_uses_ffi_builtin(n->body)) return true;
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next)
            if (ast_uses_ffi_builtin(s)) return true;
    }
    return false;
}

static bool ast_uses_time_builtin(ASTNode *n) {
    if (!n) return false;
    if (n->type == AST_CALL_EXPR && n->value &&
        (!strcmp(n->value, "time_ms") || !strcmp(n->value, "sleep_ms")))
        return true;
    if (ast_uses_time_builtin(n->left) || ast_uses_time_builtin(n->right) ||
        ast_uses_time_builtin(n->condition))
        return true;
    if (n->child_count > 0) {
        for (int i = 0; i < n->child_count; i++)
            if (ast_uses_time_builtin(n->children[i])) return true;
        if (n->body && n->children[0] != n->body)
            if (ast_uses_time_builtin(n->body)) return true;
    } else if (n->body) {
        for (ASTNode *s = n->body; s; s = s->next)
            if (ast_uses_time_builtin(s)) return true;
    }
    return false;
}

static const char *c_ffi_sig_type(DataType t, int for_param, int for_ret) {
    switch (t) {
    case TYPE_FLOAT:  return "double";
    case TYPE_STRING: return for_param ? "const char*" : "char*";
    case TYPE_BOOL:   return for_param ? "int" : "long long";
    case TYPE_VOID:   return for_ret ? "void" : "long long";
    default:          return "long long";
    }
}

/* Generate C code from AST */
/* Class registry: growable table of AST_CLASS_DECL nodes. */
static ASTNode **g_classes = NULL;
static int g_class_count = 0;
static int g_class_cap = 0;

static void classes_collect(ASTNode *node) {
    if (!node) return;
    if (node->type == AST_CLASS_DECL) {
        if (g_class_count >= g_class_cap) {
            int ncap = g_class_cap ? g_class_cap * 2 : 64;
            ASTNode **nc = realloc(g_classes, sizeof(ASTNode*) * (size_t)ncap);
            if (!nc) abort();
            g_classes = nc;
            g_class_cap = ncap;
        }
        g_classes[g_class_count++] = node;
    }
    classes_collect(node->left);
    classes_collect(node->right);
    if (node->child_count > 0) {
        for (int i = 0; i < node->child_count; i++)
            classes_collect(node->children[i]);
        if (node->body && node->children[0] != node->body)
            classes_collect(node->body);
    } else if (node->body) {
        for (ASTNode *s = node->body; s; s = s->next)
            classes_collect(s);
    }
}

static ASTNode* class_lookup(const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < g_class_count; i++)
        if (g_classes[i]->value && strcmp(g_classes[i]->value, name) == 0)
            return g_classes[i];
    return NULL;
}

static char* generate_c_code(ASTNode *ast) {
    g_class_count = 0;
    classes_collect(ast);

    StringBuilder *sb = sb_create();
    if (!sb) return NULL;

    optimize_c_output(ast);
    g_program_ast = ast;
    fn_hash_rebuild(ast);

    sb_append(sb, "/*\n * Generated by SUB Language Compiler\n * C99 Compliant Output\n */\n\n");
    sb_append(sb, "/* Standard Library Headers */\n");
    sb_append(sb, "#include <stdio.h>\n");
    sb_append(sb, "#include <stdlib.h>\n");
    sb_append(sb, "#include <string.h>\n");
    sb_append(sb, "#include <stdbool.h>\n");
    sb_append(sb, "#include <stddef.h>\n");
    sb_append(sb, "#include <stdint.h>\n");
    sb_append(sb, "#include <math.h>\n");
    sb_append(sb, "#include <ctype.h>\n");
    sb_append(sb, "#include <stdarg.h>\n");
    sb_append(sb, "#include <errno.h>\n\n");
    int uses_sys = ast_uses_sys_builtin(ast);
    int uses_net = ast_uses_net_builtin(ast);
    int uses_tcp = ast_uses_tcp_http_builtin(ast);
    int uses_tls = ast_uses_tls_builtin(ast);
    int uses_db  = ast_uses_db_builtin(ast);
    int uses_exec = ast_uses_exec_builtin(ast);
    int uses_time = ast_uses_time_builtin(ast);
    int uses_ffi = ast_uses_ffi_builtin(ast);
    if (uses_net || uses_tcp || uses_tls || uses_db || uses_exec || uses_time || uses_ffi) {
        sb_append(sb, "#ifdef _WIN32\n");
        sb_append(sb, "#ifndef WIN32_LEAN_AND_MEAN\n#define WIN32_LEAN_AND_MEAN\n#endif\n");
        sb_append(sb, "#include <winsock2.h>\n#include <ws2tcpip.h>\n#include <windows.h>\n");
        sb_append(sb, "#ifndef strcasecmp\n#define strcasecmp _stricmp\n#endif\n");
        sb_append(sb, "#ifndef strncasecmp\n#define strncasecmp _strnicmp\n#endif\n");
        sb_append(sb, "#define SUB_SOCK(fd) ((SOCKET)(intptr_t)(fd))\n");
        sb_append(sb, "static int sub_wsa_init(void) { static int d = 0; if (!d) { WSADATA w; if (WSAStartup(MAKEWORD(2,2), &w) != 0) return 0; d = 1; } return 1; }\n");
        sb_append(sb, "static inline int sub_sock_close(int fd) { return closesocket(SUB_SOCK(fd)); }\n");
        sb_append(sb, "static inline long long sub_sock_send(int fd, const void *b, size_t n, int fl) {\n");
        sb_append(sb, "    int chunk = n > 0x7fffffffULL ? 0x7fffffff : (int)n;\n");
        sb_append(sb, "    return (long long)send(SUB_SOCK(fd), (const char*)b, chunk, fl);\n}\n");
        sb_append(sb, "static inline long long sub_sock_recv(int fd, void *b, size_t n) {\n");
        sb_append(sb, "    int chunk = n > 0x7fffffffULL ? 0x7fffffff : (int)n;\n");
        sb_append(sb, "    return (long long)recv(SUB_SOCK(fd), (char*)b, chunk, 0);\n}\n");
        sb_append(sb, "#define sub_sock_intr() (0)\n");
        sb_append(sb, "#else\n");
        sb_append(sb, "#define SUB_SOCK(fd) (fd)\n");
        sb_append(sb, "static inline int sub_wsa_init(void) { return 1; }\n");
        sb_append(sb, "#define sub_sock_close(fd) close(fd)\n");
        sb_append(sb, "#define sub_sock_send(fd, b, n, fl) ((long long)send((fd), (b), (n), (fl)))\n");
        sb_append(sb, "#define sub_sock_recv(fd, b, n) ((long long)recv((fd), (b), (n), 0))\n");
        sb_append(sb, "#define sub_sock_intr() (errno == EINTR)\n");
        sb_append(sb, "#endif\n\n");
    }
    if (uses_sys) {
        sb_append(sb, "#include <sys/stat.h>\n");
        sb_append(sb, "#ifdef _WIN32\n#include <direct.h>\n#include <io.h>\n"
                      "#else\n#include <dirent.h>\n#include <unistd.h>\n#endif\n\n");
    }
    sb_append(sb, "static int g_sub_argc = 0;\n");
    sb_append(sb, "static char **g_sub_argv = NULL;\n\n");
    sb_append(sb, "static void sub_die(const char *msg);\n");
    sb_append(sb, "static void sub_die_index(long long idx, long long count);\n");
    sb_append(sb, "static inline char* sub_strdup(const char *s);\n\n");

    sb_append(sb, "/* Memory Management Helpers */\n");
    sb_append(sb, "#ifndef SUB_STRSAFE\n");
    sb_append(sb, "#define SUB_STRSAFE\n");
    sb_append(sb, "static inline char* sub_strdup(const char *s) {\n");
    sb_append(sb, "    if (!s) return NULL;\n");
    sb_append(sb, "    size_t len = strlen(s) + 1;\n");
    sb_append(sb, "    char *copy = malloc(len);\n");
    sb_append(sb, "    if (copy) memcpy(copy, s, len);\n");
    sb_append(sb, "    return copy;\n");
    sb_append(sb, "}\n");
    sb_append(sb, "#define SUB_FREE(p) do { if (p) { free(p); (p) = NULL; } } while(0)\n");
    sb_append(sb, "#endif /* SUB_STRSAFE */\n\n");

    sb_append(sb, "enum { GEN_VK_INT = 0, GEN_VK_FLOAT = 1, GEN_VK_STRING = 2, "
                  "GEN_VK_BOOL = 3, GEN_VK_NULL = 4, GEN_VK_ARRAY = 5, "
                  "GEN_VK_OBJECT = 6, GEN_VK_DYNAMIC = 7 };\n\n");

    sb_append(sb, "static inline long long sub_bits(double d) "
                  "{ long long v; memcpy(&v, &d, sizeof v); return v; }\n");
    sb_append(sb, "static inline double sub_dbl(long long v) "
                  "{ double d; memcpy(&d, &v, sizeof d); return d; }\n");
    sb_append(sb, "static inline const char* sub_cstr(const char *s) "
                  "{ return s ? s : \"null\"; }\n");
    sb_append(sb, "static inline int sub_str_truth(const char *s) "
                  "{ return s && *s != '\\0'; }\n");
    sb_append(sb, "static inline int sub_strcmp(const char *a, const char *b) "
                  "{ if (a == b) return 0; if (!a) return -1; if (!b) return 1; return strcmp(a, b); }\n");
    sb_append(sb, "static inline char* sub_str_concat(const char *a, const char *b) {\n");
    sb_append(sb, "    if (!a) a = \"\";\n    if (!b) b = \"\";\n");
    sb_append(sb, "    size_t la = strlen(a), lb = strlen(b);\n");
    sb_append(sb, "    char *out = (char*)malloc(la + lb + 1);\n");
    sb_append(sb, "    if (!out) sub_die(\"out of memory\");\n");
    sb_append(sb, "    memcpy(out, a, la); memcpy(out + la, b, lb); out[la + lb] = 0;\n");
    sb_append(sb, "    return out;\n}\n\n");

    sb_append(sb, "typedef struct SubObjKV {\n");
    sb_append(sb, "    char *key;\n");
    sb_append(sb, "    long long val;\n");
    sb_append(sb, "    int kind;\n");
    sb_append(sb, "} SubObjKV;\n");
    sb_append(sb, "typedef struct SubObject {\n");
    sb_append(sb, "    long long count;\n");
    sb_append(sb, "    long long capacity;\n");
    sb_append(sb, "    SubObjKV *slots;\n");
    sb_append(sb, "} SubObject;\n\n");
    sb_append(sb, "typedef struct SubArray {\n");
    sb_append(sb, "    long long count;\n");
    sb_append(sb, "    long long capacity;\n");
    sb_append(sb, "    int kind;\n");
    sb_append(sb, "    long long *items;\n");
    sb_append(sb, "    int *kinds;\n");
    sb_append(sb, "} SubArray;\n\n");

    sb_append(sb, "static char* sub_array_str(SubArray *a);\n");
    sb_append(sb, "static char* sub_obj_str(SubObject *o);\n\n");

    sb_append(sb, "static inline SubArray* sub_array_create(void) {\n");
    sb_append(sb, "    SubArray *a = (SubArray*)malloc(sizeof(SubArray));\n");
    sb_append(sb, "    if (!a) sub_die(\"out of memory\");\n");
    sb_append(sb, "    a->count = 0; a->capacity = 8; a->kind = GEN_VK_INT;\n");
    sb_append(sb, "    a->items = (long long*)calloc((size_t)a->capacity, sizeof(long long));\n");
    sb_append(sb, "    a->kinds = (int*)calloc((size_t)a->capacity, sizeof(int));\n");
    sb_append(sb, "    return a;\n}\n");
    sb_append(sb, "static inline void sub_array_push_k(SubArray *a, int vk, long long val) {\n");
    sb_append(sb, "    if (!a) return;\n");
    sb_append(sb, "    if (a->count >= a->capacity) {\n");
    sb_append(sb, "        long long ncap = a->capacity ? a->capacity * 2 : 8;\n");
    sb_append(sb, "        a->items = (long long*)realloc(a->items, sizeof(long long) * (size_t)ncap);\n");
    sb_append(sb, "        a->kinds = (int*)realloc(a->kinds, sizeof(int) * (size_t)ncap);\n");
    sb_append(sb, "        a->capacity = ncap;\n    }\n");
    sb_append(sb, "    if (a->count > 0 && a->kind != GEN_VK_DYNAMIC && vk != a->kind) a->kind = GEN_VK_DYNAMIC;\n");
    sb_append(sb, "    else if (a->count == 0 && vk != GEN_VK_INT && a->kind == GEN_VK_INT) a->kind = vk;\n");
    sb_append(sb, "    a->kinds[a->count] = vk;\n");
    sb_append(sb, "    a->items[a->count++] = val;\n}\n");
    sb_append(sb, "static inline void sub_array_push(SubArray *a, long long val) {\n");
    sb_append(sb, "    sub_array_push_k(a, a ? (a->kind == GEN_VK_DYNAMIC ? GEN_VK_INT : a->kind) : GEN_VK_INT, val);\n}\n");
    sb_append(sb, "static inline SubArray* sub_array_of(int kind, long long n, ...) {\n");
    sb_append(sb, "    SubArray *a = sub_array_create();\n");
    sb_append(sb, "    a->kind = kind;\n");
    sb_append(sb, "    if (n > a->capacity) {\n");
    sb_append(sb, "        a->capacity = n < 8 ? 8 : n * 2;\n");
    sb_append(sb, "        a->items = (long long*)realloc(a->items, sizeof(long long) * (size_t)a->capacity);\n");
    sb_append(sb, "        a->kinds = (int*)realloc(a->kinds, sizeof(int) * (size_t)a->capacity);\n    }\n");
    sb_append(sb, "    va_list args; va_start(args, n);\n");
    sb_append(sb, "    int ik = (kind == GEN_VK_DYNAMIC) ? GEN_VK_INT : kind;\n");
    sb_append(sb, "    for (long long i = 0; i < n; i++) {\n");
    sb_append(sb, "        a->kinds[a->count] = ik;\n");
    sb_append(sb, "        a->items[a->count++] = va_arg(args, long long);\n    }\n");
    sb_append(sb, "    va_end(args); return a;\n}\n");
    sb_append(sb, "static inline SubArray* sub_array_of_mixed(long long n, ...) {\n");
    sb_append(sb, "    SubArray *a = sub_array_create();\n");
    sb_append(sb, "    a->kind = GEN_VK_DYNAMIC;\n");
    sb_append(sb, "    if (n > a->capacity) {\n");
    sb_append(sb, "        a->capacity = n < 8 ? 8 : n * 2;\n");
    sb_append(sb, "        a->items = (long long*)realloc(a->items, sizeof(long long) * (size_t)a->capacity);\n");
    sb_append(sb, "        a->kinds = (int*)realloc(a->kinds, sizeof(int) * (size_t)a->capacity);\n    }\n");
    sb_append(sb, "    va_list args; va_start(args, n);\n");
    sb_append(sb, "    for (long long i = 0; i < n; i++) {\n");
    sb_append(sb, "        a->kinds[a->count] = va_arg(args, int);\n");
    sb_append(sb, "        a->items[a->count++] = va_arg(args, long long);\n    }\n");
    sb_append(sb, "    va_end(args); return a;\n}\n");
    sb_append(sb, "static inline long long sub_array_pop(SubArray *a) {\n");
    sb_append(sb, "    if (!a || a->count <= 0) sub_die(\"pop from empty array\");\n");
    sb_append(sb, "    return a->items[--a->count];\n}\n");
    sb_append(sb, "static void sub_die_index(long long idx, long long count) {\n");
    sb_append(sb, "    fprintf(stderr, \"RuntimeError: array index %%lld out of bounds [0, %%lld)\\n\", idx, count);\n");
    sb_append(sb, "    exit(70);\n}\n");
    sb_append(sb, "static inline long long sub_array_idx(SubArray *a, long long idx) {\n");
    sb_append(sb, "    if (!a) sub_die(\"index of a non-array\");\n");
    sb_append(sb, "    if (idx < 0) idx += a->count;\n");
    sb_append(sb, "    if (idx < 0 || idx >= a->count) sub_die_index(idx, a->count);\n");
    sb_append(sb, "    return idx;\n}\n");
    sb_append(sb, "static inline long long sub_array_get(SubArray *a, long long idx) {\n");
    sb_append(sb, "    return a->items[sub_array_idx(a, idx)];\n}\n");
    sb_append(sb, "static inline void sub_array_set_k(SubArray *a, long long idx, int vk, long long val) {\n");
    sb_append(sb, "    long long i = sub_array_idx(a, idx);\n");
    sb_append(sb, "    if (a->kind != GEN_VK_DYNAMIC && vk != a->kind) a->kind = GEN_VK_DYNAMIC;\n");
    sb_append(sb, "    a->kinds[i] = vk;\n    a->items[i] = val;\n}\n");
    sb_append(sb, "static inline void sub_array_set(SubArray *a, long long idx, long long val) {\n");
    sb_append(sb, "    long long i = sub_array_idx(a, idx);\n    a->items[i] = val;\n}\n");
    sb_append(sb, "static inline long long sub_array_len(SubArray *a) { return a ? a->count : 0; }\n\n");

    sb_append(sb, "static inline SubObject* sub_object_new(void) {\n");
    sb_append(sb, "    return (SubObject*)calloc(1, sizeof(SubObject));\n}\n");
    sb_append(sb, "static inline long long sub_obj_find(SubObject *o, const char *key) {\n");
    sb_append(sb, "    if (!o || !key) return -1;\n");
    sb_append(sb, "    for (long long i = 0; i < o->count; i++)\n");
    sb_append(sb, "        if (strcmp(o->slots[i].key, key) == 0) return i;\n");
    sb_append(sb, "    return -1;\n}\n");
    sb_append(sb, "static inline void sub_obj_set(SubObject *o, const char *key, int kind, long long val) {\n");
    sb_append(sb, "    if (!o || !key) return;\n");
    sb_append(sb, "    long long i = sub_obj_find(o, key);\n");
    sb_append(sb, "    if (i < 0) {\n");
    sb_append(sb, "        if (o->count >= o->capacity) {\n");
    sb_append(sb, "            o->capacity = o->capacity ? o->capacity * 2 : 8;\n");
    sb_append(sb, "            o->slots = (SubObjKV*)realloc(o->slots, sizeof(SubObjKV) * (size_t)o->capacity);\n");
    sb_append(sb, "        }\n        i = o->count++;\n        o->slots[i].key = sub_strdup(key);\n    }\n");
    sb_append(sb, "    o->slots[i].kind = kind;\n    o->slots[i].val = val;\n}\n");
    sb_append(sb, "static inline long long sub_obj_len(SubObject *o) { return o ? o->count : 0; }\n");
    sb_append(sb, "static inline int sub_obj_has(SubObject *o, const char *key) {\n");
    sb_append(sb, "    return sub_obj_find(o, key) >= 0;\n}\n");
    sb_append(sb, "static inline SubArray* sub_obj_keys(SubObject *o) {\n");
    sb_append(sb, "    SubArray *a = sub_array_create(); a->kind = GEN_VK_STRING;\n");
    sb_append(sb, "    if (!o) return a;\n");
    sb_append(sb, "    for (long long i = 0; i < o->count; i++)\n");
    sb_append(sb, "        sub_array_push_k(a, GEN_VK_STRING, (long long)(intptr_t)sub_strdup(o->slots[i].key));\n");
    sb_append(sb, "    return a;\n}\n");
    sb_append(sb, "static inline long long sub_obj_get(SubObject *o, const char *key) {\n");
    sb_append(sb, "    long long i = sub_obj_find(o, key);\n");
    sb_append(sb, "    if (i < 0) sub_die(\"object property read before assignment\");\n");
    sb_append(sb, "    return o->slots[i].val;\n}\n");
    sb_append(sb, "static inline int sub_obj_get_kind(SubObject *o, const char *key) {\n");
    sb_append(sb, "    long long i = sub_obj_find(o, key);\n");
    sb_append(sb, "    if (i < 0) sub_die(\"object property read before assignment\");\n");
    sb_append(sb, "    return o->slots[i].kind;\n}\n");
    sb_append(sb, "static inline void sub_obj_copy_slot(SubObject *dst, const char *dk, SubObject *src, const char *sk) {\n");
    sb_append(sb, "    long long i = sub_obj_find(src, sk);\n");
    sb_append(sb, "    if (i < 0) sub_die(\"object property read before assignment\");\n");
    sb_append(sb, "    sub_obj_set(dst, dk, src->slots[i].kind, src->slots[i].val);\n}\n");
    sb_append(sb, "static inline void sub_array_push_from_obj(SubArray *arr, SubObject *src, const char *sk) {\n");
    sb_append(sb, "    long long i = sub_obj_find(src, sk);\n");
    sb_append(sb, "    if (i < 0) sub_die(\"object property read before assignment\");\n");
    sb_append(sb, "    sub_array_push_k(arr, src->slots[i].kind, src->slots[i].val);\n}\n");
    sb_append(sb, "static inline void sub_array_set_from_obj(SubArray *arr, long long idx, SubObject *src, const char *sk) {\n");
    sb_append(sb, "    long long i = sub_obj_find(src, sk);\n");
    sb_append(sb, "    if (i < 0) sub_die(\"object property read before assignment\");\n");
    sb_append(sb, "    sub_array_set_k(arr, idx, src->slots[i].kind, src->slots[i].val);\n}\n");
    sb_append(sb, "static inline int sub_obj_is_null(SubObject *o, const char *key) {\n");
    sb_append(sb, "    long long i = sub_obj_find(o, key);\n");
    sb_append(sb, "    if (i < 0) sub_die(\"object property read before assignment\");\n");
    sb_append(sb, "    int k = o->slots[i].kind;\n");
    sb_append(sb, "    if (k == GEN_VK_NULL) return 1;\n");
    sb_append(sb, "    if (k == GEN_VK_STRING || k == GEN_VK_ARRAY || k == GEN_VK_OBJECT) return o->slots[i].val == 0;\n");
    sb_append(sb, "    return 0;\n}\n");
    sb_append(sb, "static inline int sub_obj_eq_str(SubObject *o, const char *key, const char *s) {\n");
    sb_append(sb, "    long long i = sub_obj_find(o, key);\n");
    sb_append(sb, "    if (i < 0) sub_die(\"object property read before assignment\");\n");
    sb_append(sb, "    return o->slots[i].kind == GEN_VK_STRING && sub_strcmp((const char*)(intptr_t)o->slots[i].val, s) == 0;\n}\n");
    sb_append(sb, "static inline int sub_obj_truth(SubObject *o, const char *key) {\n");
    sb_append(sb, "    long long i = sub_obj_find(o, key);\n");
    sb_append(sb, "    if (i < 0) sub_die(\"object property read before assignment\");\n");
    sb_append(sb, "    int k = o->slots[i].kind; long long v = o->slots[i].val;\n");
    sb_append(sb, "    if (k == GEN_VK_NULL) return 0;\n");
    sb_append(sb, "    if (k == GEN_VK_FLOAT) return sub_dbl(v) != 0.0;\n");
    sb_append(sb, "    if (k == GEN_VK_STRING) return sub_str_truth((const char*)(intptr_t)v);\n");
    sb_append(sb, "    return v != 0;\n}\n");
    sb_append(sb, "static inline const char* sub_obj_typeof(SubObject *o, const char *key) {\n");
    sb_append(sb, "    int k = sub_obj_get_kind(o, key);\n");
    sb_append(sb, "    if (k == GEN_VK_FLOAT) return \"float\";\n");
    sb_append(sb, "    if (k == GEN_VK_STRING) return \"string\";\n");
    sb_append(sb, "    if (k == GEN_VK_BOOL) return \"bool\";\n");
    sb_append(sb, "    if (k == GEN_VK_NULL) return \"null\";\n");
    sb_append(sb, "    if (k == GEN_VK_ARRAY) return \"array\";\n");
    sb_append(sb, "    if (k == GEN_VK_OBJECT) return \"object\";\n");
    sb_append(sb, "    return \"int\";\n}\n");
    sb_append(sb, "static inline long long sub_obj_to_int(SubObject *o, const char *key) {\n");
    sb_append(sb, "    long long i = sub_obj_find(o, key);\n");
    sb_append(sb, "    if (i < 0) sub_die(\"object property read before assignment\");\n");
    sb_append(sb, "    int k = o->slots[i].kind; long long v = o->slots[i].val;\n");
    sb_append(sb, "    if (k == GEN_VK_FLOAT) return (long long)sub_dbl(v);\n");
    sb_append(sb, "    if (k == GEN_VK_STRING) { const char *s = (const char*)(intptr_t)v; return s ? strtoll(s, NULL, 10) : 0; }\n");
    sb_append(sb, "    if (k == GEN_VK_NULL) return 0;\n    return v;\n}\n");
    sb_append(sb, "static inline double sub_obj_to_float(SubObject *o, const char *key) {\n");
    sb_append(sb, "    long long i = sub_obj_find(o, key);\n");
    sb_append(sb, "    if (i < 0) sub_die(\"object property read before assignment\");\n");
    sb_append(sb, "    int k = o->slots[i].kind; long long v = o->slots[i].val;\n");
    sb_append(sb, "    if (k == GEN_VK_FLOAT) return sub_dbl(v);\n");
    sb_append(sb, "    if (k == GEN_VK_STRING) { const char *s = (const char*)(intptr_t)v; return s ? strtod(s, NULL) : 0.0; }\n");
    sb_append(sb, "    if (k == GEN_VK_NULL) return 0.0;\n    return (double)v;\n}\n");
    sb_append(sb, "static char* sub_val_format(int kind, long long val) {\n");
    sb_append(sb, "    char buf[64];\n");
    sb_append(sb, "    if (kind == GEN_VK_STRING) { const char *s = (const char*)(intptr_t)val; return sub_strdup(s ? s : \"null\"); }\n");
    sb_append(sb, "    if (kind == GEN_VK_FLOAT) { snprintf(buf, sizeof buf, \"%%g\", sub_dbl(val)); return sub_strdup(buf); }\n");
    sb_append(sb, "    if (kind == GEN_VK_BOOL) return sub_strdup(val ? \"true\" : \"false\");\n");
    sb_append(sb, "    if (kind == GEN_VK_NULL) return sub_strdup(\"null\");\n");
    sb_append(sb, "    if (kind == GEN_VK_ARRAY) return sub_array_str((SubArray*)(intptr_t)val);\n");
    sb_append(sb, "    if (kind == GEN_VK_OBJECT) return sub_obj_str((SubObject*)(intptr_t)val);\n");
    sb_append(sb, "    snprintf(buf, sizeof buf, \"%%lld\", val); return sub_strdup(buf);\n}\n");
    sb_append(sb, "static inline char* sub_obj_gets(SubObject *o, const char *key) {\n");
    sb_append(sb, "    long long i = sub_obj_find(o, key);\n");
    sb_append(sb, "    if (i < 0) sub_die(\"object property read before assignment\");\n");
    sb_append(sb, "    return sub_val_format(o->slots[i].kind, o->slots[i].val);\n}\n");
    sb_append(sb, "static inline int sub_array_truth(SubArray *a, long long idx) {\n");
    sb_append(sb, "    long long i = sub_array_idx(a, idx);\n");
    sb_append(sb, "    int k = (a->kind == GEN_VK_DYNAMIC) ? a->kinds[i] : a->kind; long long v = a->items[i];\n");
    sb_append(sb, "    if (k == GEN_VK_NULL) return 0;\n");
    sb_append(sb, "    if (k == GEN_VK_FLOAT) return sub_dbl(v) != 0.0;\n");
    sb_append(sb, "    if (k == GEN_VK_STRING) return sub_str_truth((const char*)(intptr_t)v);\n");
    sb_append(sb, "    return v != 0;\n}\n");
    sb_append(sb, "static inline const char* sub_array_typeof(SubArray *a, long long idx) {\n");
    sb_append(sb, "    long long i = sub_array_idx(a, idx);\n");
    sb_append(sb, "    int k = (a->kind == GEN_VK_DYNAMIC) ? a->kinds[i] : a->kind;\n");
    sb_append(sb, "    if (k == GEN_VK_FLOAT) return \"float\";\n");
    sb_append(sb, "    if (k == GEN_VK_STRING) return \"string\";\n");
    sb_append(sb, "    if (k == GEN_VK_BOOL) return \"bool\";\n");
    sb_append(sb, "    if (k == GEN_VK_NULL) return \"null\";\n");
    sb_append(sb, "    if (k == GEN_VK_ARRAY) return \"array\";\n");
    sb_append(sb, "    if (k == GEN_VK_OBJECT) return \"object\";\n");
    sb_append(sb, "    return \"int\";\n}\n");
    sb_append(sb, "static inline long long sub_array_to_int(SubArray *a, long long idx) {\n");
    sb_append(sb, "    long long i = sub_array_idx(a, idx);\n");
    sb_append(sb, "    int k = (a->kind == GEN_VK_DYNAMIC) ? a->kinds[i] : a->kind; long long v = a->items[i];\n");
    sb_append(sb, "    if (k == GEN_VK_FLOAT) return (long long)sub_dbl(v);\n");
    sb_append(sb, "    if (k == GEN_VK_STRING) { const char *s = (const char*)(intptr_t)v; return s ? strtoll(s, NULL, 10) : 0; }\n");
    sb_append(sb, "    if (k == GEN_VK_NULL) return 0;\n    return v;\n}\n");
    sb_append(sb, "static inline double sub_array_to_float(SubArray *a, long long idx) {\n");
    sb_append(sb, "    long long i = sub_array_idx(a, idx);\n");
    sb_append(sb, "    int k = (a->kind == GEN_VK_DYNAMIC) ? a->kinds[i] : a->kind; long long v = a->items[i];\n");
    sb_append(sb, "    if (k == GEN_VK_FLOAT) return sub_dbl(v);\n");
    sb_append(sb, "    if (k == GEN_VK_STRING) { const char *s = (const char*)(intptr_t)v; return s ? strtod(s, NULL) : 0.0; }\n");
    sb_append(sb, "    if (k == GEN_VK_NULL) return 0.0;\n    return (double)v;\n}\n");
    sb_append(sb, "static inline char* sub_array_gets(SubArray *a, long long idx) {\n");
    sb_append(sb, "    long long i = sub_array_idx(a, idx);\n");
    sb_append(sb, "    int k = (a->kind == GEN_VK_DYNAMIC) ? a->kinds[i] : a->kind;\n");
    sb_append(sb, "    return sub_val_format(k, a->items[i]);\n}\n");
    sb_append(sb, "static char* sub_obj_str(SubObject *o) {\n");
    sb_append(sb, "    if (!o || o->count == 0) return sub_strdup(\"{}\");\n");
    sb_append(sb, "    size_t cap = 64, len = 1; char *out = (char*)malloc(cap); strcpy(out, \"{\");\n");
    sb_append(sb, "    for (long long i = 0; i < o->count; i++) {\n");
    sb_append(sb, "        char *piece = sub_val_format(o->slots[i].kind, o->slots[i].val);\n");
    sb_append(sb, "        size_t need = strlen(o->slots[i].key) + strlen(piece) + 8;\n");
    sb_append(sb, "        while (len + need > cap) { cap *= 2; out = (char*)realloc(out, cap); }\n");
    sb_append(sb, "        if (i) { strcpy(out + len, \", \"); len += 2; }\n");
    sb_append(sb, "        len += (size_t)snprintf(out + len, cap - len, \"%%s: %%s\", o->slots[i].key, piece);\n");
    sb_append(sb, "        free(piece);\n    }\n");
    sb_append(sb, "    while (len + 2 > cap) { cap *= 2; out = (char*)realloc(out, cap); }\n");
    sb_append(sb, "    strcpy(out + len, \"}\"); return out;\n}\n");
    sb_append(sb, "static char* sub_array_format(SubArray *a, const char *open, const char *close, const char *sep, int kind_override) {\n");
    sb_append(sb, "    if (!a || a->count == 0) return sub_str_concat(open, close);\n");
    sb_append(sb, "    if (!sep) sep = \"\";\n");
    sb_append(sb, "    size_t open_len = strlen(open), close_len = strlen(close), sep_len = strlen(sep);\n");
    sb_append(sb, "    char **parts = (char**)malloc(sizeof(char*) * (size_t)a->count);\n");
    sb_append(sb, "    size_t total = open_len + close_len + sep_len * (size_t)(a->count - 1) + 1;\n");
    sb_append(sb, "    for (long long i = 0; i < a->count; i++) {\n");
    sb_append(sb, "        int k = (a->kind == GEN_VK_DYNAMIC || kind_override == GEN_VK_DYNAMIC) ? a->kinds[i]\n");
    sb_append(sb, "              : (kind_override >= 0 ? kind_override : a->kind);\n");
    sb_append(sb, "        parts[i] = sub_val_format(k, a->items[i]);\n        total += strlen(parts[i]);\n    }\n");
    sb_append(sb, "    char *res = (char*)malloc(total); char *w = res;\n");
    sb_append(sb, "    memcpy(w, open, open_len); w += open_len;\n");
    sb_append(sb, "    for (long long i = 0; i < a->count; i++) {\n");
    sb_append(sb, "        if (i > 0) { memcpy(w, sep, sep_len); w += sep_len; }\n");
    sb_append(sb, "        size_t n = strlen(parts[i]); memcpy(w, parts[i], n); w += n; free(parts[i]);\n    }\n");
    sb_append(sb, "    memcpy(w, close, close_len); w[close_len] = 0;\n");
    sb_append(sb, "    free(parts); return res;\n}\n");
    sb_append(sb, "static char* sub_array_str(SubArray *a) { return sub_array_format(a, \"[\", \"]\", \", \", GEN_VK_DYNAMIC); }\n");
    sb_append(sb, "static inline char* sub_array_join(SubArray *a, const char *sep, int kind) { return sub_array_format(a, \"\", \"\", sep, kind); }\n");
    sb_append(sb, "static inline void sub_obj_compound_add(SubObject *o, const char *key, int rkind, long long rval) {\n");
    sb_append(sb, "    long long i = sub_obj_find(o, key);\n");
    sb_append(sb, "    if (i < 0) sub_die(\"object property read before assignment\");\n");
    sb_append(sb, "    int lk = o->slots[i].kind; long long lv = o->slots[i].val;\n");
    sb_append(sb, "    if (lk == GEN_VK_STRING || rkind == GEN_VK_STRING) {\n");
    sb_append(sb, "        char *ls = sub_val_format(lk, lv); char *rs = sub_val_format(rkind, rval);\n");
    sb_append(sb, "        char *nv = sub_str_concat(ls, rs); free(ls); free(rs);\n");
    sb_append(sb, "        sub_obj_set(o, key, GEN_VK_STRING, (long long)(intptr_t)nv);\n");
    sb_append(sb, "    } else if (lk == GEN_VK_FLOAT || rkind == GEN_VK_FLOAT) {\n");
    sb_append(sb, "        double ld = (lk == GEN_VK_FLOAT) ? sub_dbl(lv) : (double)lv;\n");
    sb_append(sb, "        double rd = (rkind == GEN_VK_FLOAT) ? sub_dbl(rval) : (double)rval;\n");
    sb_append(sb, "        sub_obj_set(o, key, GEN_VK_FLOAT, sub_bits(ld + rd));\n");
    sb_append(sb, "    } else { sub_obj_set(o, key, GEN_VK_INT, lv + rval); }\n}\n\n");

    sb_append(sb, "/* String & Math Methods */\n");
    sb_append(sb, "static void sub_die(const char *msg) {\n");
    sb_append(sb, "    fprintf(stderr, \"RuntimeError: %%s\\n\", msg);\n    exit(70);\n}\n");
    sb_append(sb, "static inline long long sub_idiv(long long a, long long b) {\n");
    sb_append(sb, "    if (b == 0) sub_die(\"division by zero\"); return a / b;\n}\n");
    sb_append(sb, "static inline long long sub_mod(long long a, long long b) {\n");
    sb_append(sb, "    if (b == 0) sub_die(\"modulo by zero\"); return a %% b;\n}\n");
    sb_append(sb, "static inline double sub_fdiv(double a, double b) {\n");
    sb_append(sb, "    if (b == 0) sub_die(\"division by zero\"); return a / b;\n}\n");
    sb_append(sb, "static inline double sub_fmod(double a, double b) {\n");
    sb_append(sb, "    if (b == 0) sub_die(\"modulo by zero\"); return fmod(a, b);\n}\n");
    sb_append(sb, "static inline long long sub_ipow(long long base, long long exp) {\n");
    sb_append(sb, "    if (exp < 0) return 0;\n");
    sb_append(sb, "    long long res = 1; unsigned long long e = (unsigned long long)exp;\n");
    sb_append(sb, "    unsigned long long b = (unsigned long long)base;\n");
    sb_append(sb, "    while (e) { if (e & 1) res = (long long)((unsigned long long)res * b); e >>= 1; if (e) b *= b; }\n");
    sb_append(sb, "    return res;\n}\n");
    sb_append(sb, "static inline long long sub_shl(long long a, long long b) {\n");
    sb_append(sb, "    if ((unsigned long long)b >= 64ULL) sub_die(\"shift count out of range [0, 64)\");\n");
    sb_append(sb, "    return (long long)((unsigned long long)a << b);\n}\n");
    sb_append(sb, "static inline long long sub_shr(long long a, long long b) {\n");
    sb_append(sb, "    if ((unsigned long long)b >= 64ULL) sub_die(\"shift count out of range [0, 64)\");\n");
    sb_append(sb, "    return a >> b;\n}\n");
    sb_append(sb, "static inline long long sub_min_i(long long a, long long b) { return a < b ? a : b; }\n");
    sb_append(sb, "static inline long long sub_max_i(long long a, long long b) { return a > b ? a : b; }\n");
    sb_append(sb, "static inline long long sub_str_len(const char *s) { return s ? (long long)strlen(s) : 0; }\n");
    sb_append(sb, "static inline char* sub_str_upper(const char *s) {\n");
    sb_append(sb, "    if (!s) return sub_strdup(\"\");\n    char *res = sub_strdup(s);\n");
    sb_append(sb, "    for (char *p = res; *p; p++) *p = (char)toupper((unsigned char)*p);\n    return res;\n}\n");
    sb_append(sb, "static inline char* sub_str_lower(const char *s) {\n");
    sb_append(sb, "    if (!s) return sub_strdup(\"\");\n    char *res = sub_strdup(s);\n");
    sb_append(sb, "    for (char *p = res; *p; p++) *p = (char)tolower((unsigned char)*p);\n    return res;\n}\n");
    sb_append(sb, "static inline void sub_runtime_error(const char *fmt, long long a, long long b) {\n");
    sb_append(sb, "    fflush(stdout);\n    fprintf(stderr, fmt, a, b);\n    fputc(10, stderr);\n    exit(70);\n}\n");
    sb_append(sb, "static inline char* sub_str_substring(const char *s, long long start, long long end) {\n");
    sb_append(sb, "    if (!s) return sub_strdup(\"\");\n    long long len = (long long)strlen(s);\n");
    sb_append(sb, "    if (start < 0) start = 0;\n    if (end < 0) end = 0;\n");
    sb_append(sb, "    if (start > len) start = len;\n    if (end > len) end = len;\n");
    sb_append(sb, "    if (start > end) start = end;\n");
    sb_append(sb, "    long long n = end - start;\n    char *res = (char*)malloc((size_t)n + 1);\n");
    sb_append(sb, "    memcpy(res, s + start, (size_t)n);\n    res[n] = 0;\n    return res;\n}\n");
    sb_append(sb, "static inline char* sub_str_substring_from(const char *s, long long start) {\n");
    sb_append(sb, "    return sub_str_substring(s, start, s ? (long long)strlen(s) : 0);\n}\n");
    sb_append(sb, "static inline SubArray* sub_str_split(const char *s, const char *sep) {\n");
    sb_append(sb, "    SubArray *arr = sub_array_create();\n    arr->kind = GEN_VK_STRING;\n");
    sb_append(sb, "    if (!s) { sub_array_push_k(arr, GEN_VK_STRING, (long long)(intptr_t)sub_strdup(\"\")); return arr; }\n");
    sb_append(sb, "    if (!sep || !*sep) {\n        for (long long i = 0; s[i]; i++) {\n");
    sb_append(sb, "            char ch[2]; ch[0] = s[i]; ch[1] = 0;\n");
    sb_append(sb, "            sub_array_push_k(arr, GEN_VK_STRING, (long long)(intptr_t)sub_strdup(ch));\n        }\n        return arr;\n    }\n");
    sb_append(sb, "    size_t sep_len = strlen(sep);\n    const char *p = s;\n    for (;;) {\n");
    sb_append(sb, "        const char *next = strstr(p, sep);\n");
    sb_append(sb, "        size_t n = next ? (size_t)(next - p) : strlen(p);\n");
    sb_append(sb, "        char *part = (char*)malloc(n + 1);\n        memcpy(part, p, n);\n        part[n] = 0;\n");
    sb_append(sb, "        sub_array_push_k(arr, GEN_VK_STRING, (long long)(intptr_t)part);\n");
    sb_append(sb, "        if (!next) break;\n        p = next + sep_len;\n    }\n    return arr;\n}\n");
    sb_append(sb, "static inline int sub_str_contains(const char *s, const char *sub) {\n");
    sb_append(sb, "    if (!s || !sub) return 0;\n    return strstr(s, sub) != NULL;\n}\n");
    sb_append(sb, "static inline char* sub_str_replace(const char *s, const char *old_sub, const char *new_sub) {\n");
    sb_append(sb, "    if (!s) return sub_strdup(\"\");\n    if (!old_sub || !*old_sub) return sub_strdup(s);\n");
    sb_append(sb, "    if (!new_sub) new_sub = \"\";\n");
    sb_append(sb, "    size_t old_len = strlen(old_sub), new_len = strlen(new_sub);\n    size_t count = 0;\n");
    sb_append(sb, "    for (const char *p = s; (p = strstr(p, old_sub)) != NULL; p += old_len) count++;\n");
    sb_append(sb, "    size_t size = strlen(s) + count * (new_len > old_len ? new_len - old_len : 0) + 1;\n");
    sb_append(sb, "    char *res = (char*)malloc(size);\n    char *w = res;\n");
    sb_append(sb, "    for (const char *p = s; *p; ) {\n");
    sb_append(sb, "        if (strncmp(p, old_sub, old_len) == 0) { memcpy(w, new_sub, new_len); w += new_len; p += old_len; }\n");
    sb_append(sb, "        else *w++ = *p++;\n    }\n    *w = 0;\n    return res;\n}\n");
    sb_append(sb, "static inline char* sub_str_trim(const char *s) {\n");
    sb_append(sb, "    if (!s) return sub_strdup(\"\");\n    while (isspace((unsigned char)*s)) s++;\n");
    sb_append(sb, "    if (*s == '\\0') return sub_strdup(\"\");\n    const char *end = s + strlen(s) - 1;\n");
    sb_append(sb, "    while (end > s && isspace((unsigned char)*end)) end--;\n    long long len = (long long)(end - s + 1);\n");
    sb_append(sb, "    char *res = (char*)malloc((size_t)len + 1);\n    memcpy(res, s, (size_t)len);\n    res[len] = '\\0';\n    return res;\n}\n");
    sb_append(sb, "static inline char* sub_str_char_at(const char *s, long long idx) {\n");
    sb_append(sb, "    long long len = s ? (long long)strlen(s) : 0;\n    if (idx < 0) idx += len;\n");
    sb_append(sb, "    if (idx < 0 || idx >= len)\n        sub_runtime_error(\"RuntimeError: char_at(%%lld) out of range [0, %%lld)\", idx, len);\n");
    sb_append(sb, "    char ch[2]; ch[0] = s[idx]; ch[1] = 0;\n    return sub_strdup(ch);\n}\n\n");

    sb_append(sb, "/* Built-in Functions */\n");
    sb_append(sb, "static inline char* sub_input(const char* prompt) {\n");
    sb_append(sb, "    if (prompt) printf(\"%%s\", prompt);\n    char buf[1024];\n");
    sb_append(sb, "    if (fgets(buf, sizeof(buf), stdin)) {\n");
    sb_append(sb, "        size_t len = strlen(buf);\n        if (len > 0 && buf[len-1] == '\\n') buf[len-1] = '\\0';\n");
    sb_append(sb, "        if (len > 1 && buf[len-2] == '\\r') buf[len-2] = '\\0';\n        return sub_strdup(buf);\n    }\n    return sub_strdup(\"\");\n}\n");
    sb_append(sb, "static inline double sub_float_from_str(const char* s) { return s ? strtod(s, NULL) : 0.0; }\n");
    sb_append(sb, "static inline long long sub_int_from_str(const char* s) { return s ? strtoll(s, NULL, 10) : 0; }\n");
    sb_append(sb, "static inline char* sub_str_from_long(long long v) { char buf[64]; snprintf(buf, sizeof(buf), \"%%lld\", v); return sub_strdup(buf); }\n");
    sb_append(sb, "static inline char* sub_str_from_double(double v) { char buf[64]; snprintf(buf, sizeof(buf), \"%%g\", v); return sub_strdup(buf); }\n");
    sb_append(sb, "static inline long long sub_ord(const char *s) {\n");
    sb_append(sb, "    if (!s || s[0] == '\\0') sub_die(\"ord expects a non-empty string\");\n");
    sb_append(sb, "    return (long long)(unsigned char)s[0];\n}\n");
    sb_append(sb, "static inline char* sub_chr(long long code) {\n");
    sb_append(sb, "    if (code < 0 || code > 255) sub_die(\"chr out of byte range [0, 255]\");\n");
    sb_append(sb, "    char buf[2]; buf[0] = (char)(unsigned char)code; buf[1] = 0;\n    return sub_strdup(buf);\n}\n");
    sb_append(sb, "static inline SubArray* sub_args(void) {\n");
    sb_append(sb, "    SubArray *a = sub_array_create(); a->kind = GEN_VK_STRING;\n");
    sb_append(sb, "    for (int i = 1; i < g_sub_argc; i++)\n");
    sb_append(sb, "        sub_array_push_k(a, GEN_VK_STRING, (long long)(intptr_t)sub_strdup(g_sub_argv[i]));\n");
    sb_append(sb, "    return a;\n}\n");
    sb_append(sb, "static inline char* sub_env(const char *name) {\n");
    sb_append(sb, "    const char *v = name ? getenv(name) : NULL;\n    return sub_strdup(v ? v : \"\");\n}\n\n");

    if (uses_sys) {
        sb_append(sb, "static char* sub_read_file_raw(const char *path, size_t *out_len) {\n");
        sb_append(sb, "    if (!path) return NULL;\n    FILE *f = fopen(path, \"rb\");\n    if (!f) return NULL;\n");
        sb_append(sb, "    size_t cap = 4096, len = 0; char *buf = (char*)malloc(cap);\n    if (!buf) { fclose(f); return NULL; }\n");
        sb_append(sb, "    for (;;) {\n");
        sb_append(sb, "        if (len + 1 >= cap) { cap *= 2; char *nb = (char*)realloc(buf, cap); if (!nb) { free(buf); fclose(f); return NULL; } buf = nb; }\n");
        sb_append(sb, "        size_t n = fread(buf + len, 1, cap - len - 1, f);\n        len += n;\n        if (n == 0) break;\n    }\n");
        sb_append(sb, "    fclose(f); buf[len] = 0;\n    if (out_len) *out_len = len;\n    return buf;\n}\n");
        sb_append(sb, "static inline char* sub_read_file(const char *path) { return sub_read_file_raw(path, NULL); }\n");
        sb_append(sb, "static inline long long sub_write_file(const char *path, const char *content, int append) {\n");
        sb_append(sb, "    if (!path) sub_die(\"write_file needs a path\");\n    if (!content) content = \"\";\n");
        sb_append(sb, "    FILE *f = fopen(path, append ? \"ab\" : \"wb\");\n    if (!f) sub_die(\"cannot open file for write\");\n");
        sb_append(sb, "    size_t len = strlen(content);\n    size_t wrote = len ? fwrite(content, 1, len, f) : 0;\n");
        sb_append(sb, "    int bad = ferror(f) || wrote != len;\n    fclose(f);\n    if (bad) sub_die(\"write failed\");\n");
        sb_append(sb, "    return (long long)wrote;\n}\n");
        sb_append(sb, "static inline SubArray* sub_read_bytes(const char *path) {\n");
        sb_append(sb, "    size_t len = 0; char *data = sub_read_file_raw(path, &len);\n    if (!data) return NULL;\n");
        sb_append(sb, "    SubArray *a = sub_array_create(); a->kind = GEN_VK_INT;\n");
        sb_append(sb, "    for (size_t i = 0; i < len; i++) sub_array_push_k(a, GEN_VK_INT, (long long)(unsigned char)data[i]);\n");
        sb_append(sb, "    free(data); return a;\n}\n");
        sb_append(sb, "static inline long long sub_write_bytes(const char *path, SubArray *a) {\n");
        sb_append(sb, "    if (!path || !a) sub_die(\"write_bytes needs a path and byte array\");\n");
        sb_append(sb, "    size_t len = (size_t)a->count;\n    unsigned char *buf = len ? (unsigned char*)malloc(len) : NULL;\n");
        sb_append(sb, "    for (size_t i = 0; i < len; i++) {\n");
        sb_append(sb, "        long long b = a->items[i];\n");
        sb_append(sb, "        if (b < 0 || b > 255) { free(buf); sub_die(\"write_bytes: byte out of range [0, 255]\"); }\n");
        sb_append(sb, "        buf[i] = (unsigned char)b;\n    }\n");
        sb_append(sb, "    FILE *f = fopen(path, \"wb\");\n    if (!f) { free(buf); sub_die(\"write_bytes: cannot open file\"); }\n");
        sb_append(sb, "    size_t wrote = len ? fwrite(buf, 1, len, f) : 0;\n    int bad = ferror(f) || wrote != len;\n");
        sb_append(sb, "    fclose(f); free(buf);\n    if (bad) sub_die(\"write_bytes: write failed\");\n    return (long long)wrote;\n}\n");
        sb_append(sb, "static inline int sub_file_exists(const char *path, int need_dir) {\n");
        sb_append(sb, "    struct stat st;\n    int ok = path && stat(path, &st) == 0;\n");
        sb_append(sb, "    return need_dir ? (ok && S_ISDIR(st.st_mode)) : ok;\n}\n");
        sb_append(sb, "static inline int sub_mkdir(const char *path) {\n");
        sb_append(sb, "    if (!path || !*path) sub_die(\"mkdir: empty path\");\n");
        sb_append(sb, "    char *tmp = sub_strdup(path); size_t n = strlen(tmp);\n");
        sb_append(sb, "    while (n > 1 && (tmp[n-1] == '/' || tmp[n-1] == '\\\\')) tmp[--n] = 0;\n");
        sb_append(sb, "    for (char *p = tmp + 1; *p; p++) {\n");
        sb_append(sb, "        if (*p != '/' && *p != '\\\\') continue;\n");
        sb_append(sb, "#ifdef _WIN32\n        if (p == tmp + 2 && tmp[1] == ':') continue;\n#endif\n");
        sb_append(sb, "        char sv = *p; *p = 0;\n");
        sb_append(sb, "#ifdef _WIN32\n        if (tmp[0] && _mkdir(tmp) != 0 && errno != EEXIST) { *p = sv; free(tmp); sub_die(\"mkdir failed\"); }\n");
        sb_append(sb, "#else\n        if (tmp[0] && mkdir(tmp, 0777) != 0 && errno != EEXIST) { *p = sv; free(tmp); sub_die(\"mkdir failed\"); }\n#endif\n");
        sb_append(sb, "        *p = sv;\n    }\n");
        sb_append(sb, "#ifdef _WIN32\n    int rc = _mkdir(tmp);\n#else\n    int rc = mkdir(tmp, 0777);\n#endif\n");
        sb_append(sb, "    free(tmp);\n    if (rc != 0 && errno != EEXIST) sub_die(\"mkdir failed\");\n    return 1;\n}\n");
        sb_append(sb, "static int sub_cmp_cstr(const void *a, const void *b) {\n");
        sb_append(sb, "    const char *sa = (const char*)(intptr_t)*(const long long*)a;\n");
        sb_append(sb, "    const char *sbv = (const char*)(intptr_t)*(const long long*)b;\n");
        sb_append(sb, "    return strcmp(sa ? sa : \"\", sbv ? sbv : \"\");\n}\n");
        sb_append(sb, "static inline SubArray* sub_list_dir(const char *path) {\n");
        sb_append(sb, "    SubArray *a = sub_array_create(); a->kind = GEN_VK_STRING;\n");
        sb_append(sb, "    if (!path) sub_die(\"list_dir needs a path\");\n");
        sb_append(sb, "#ifdef _WIN32\n    char pat[4096]; snprintf(pat, sizeof pat, \"%%s\\\\*\", path);\n");
        sb_append(sb, "    struct _finddata_t it; intptr_t h = _findfirst(pat, &it);\n    if (h == -1) sub_die(\"list_dir failed\");\n");
        sb_append(sb, "    do { if (strcmp(it.name, \".\") && strcmp(it.name, \"..\")) sub_array_push_k(a, GEN_VK_STRING, (long long)(intptr_t)sub_strdup(it.name)); } while (_findnext(h, &it) == 0);\n");
        sb_append(sb, "    _findclose(h);\n#else\n    DIR *d = opendir(path); if (!d) sub_die(\"list_dir failed\");\n");
        sb_append(sb, "    struct dirent *e;\n    while ((e = readdir(d)) != NULL)\n");
        sb_append(sb, "        if (strcmp(e->d_name, \".\") && strcmp(e->d_name, \"..\"))\n");
        sb_append(sb, "            sub_array_push_k(a, GEN_VK_STRING, (long long)(intptr_t)sub_strdup(e->d_name));\n");
        sb_append(sb, "    closedir(d);\n#endif\n");
        sb_append(sb, "    if (a->count > 1) qsort(a->items, (size_t)a->count, sizeof(long long), sub_cmp_cstr);\n");
        sb_append(sb, "    return a;\n}\n");
        sb_append(sb, "static inline int sub_remove(const char *path) {\n");
        sb_append(sb, "    if (!path) return 0;\n");
        sb_append(sb, "#ifdef _WIN32\n    int rc = _rmdir(path);\n#else\n    int rc = rmdir(path);\n#endif\n");
        sb_append(sb, "    if (rc != 0 && (errno == ENOTDIR || errno == EINVAL)) rc = remove(path);\n");
        sb_append(sb, "    if (rc != 0 && errno == ENOENT) return 0;\n    if (rc != 0) sub_die(\"remove failed\");\n    return 1;\n}\n");
        sb_append(sb, "static inline int sub_rename(const char *src, const char *dst) {\n");
        sb_append(sb, "    if (!src || !dst || rename(src, dst) != 0) sub_die(\"rename failed\");\n    return 1;\n}\n");
        sb_append(sb, "static inline int sub_chmod(const char *path, long long mode) {\n");
        sb_append(sb, "    if (!path) sub_die(\"chmod: null path\");\n");
        sb_append(sb, "#ifdef _WIN32\n    int rc = _chmod(path, (int)mode);\n#else\n    int rc = chmod(path, (mode_t)mode);\n#endif\n");
        sb_append(sb, "    if (rc != 0) sub_die(\"chmod failed\");\n    return 1;\n}\n");
        sb_append(sb, "static inline char* sub_cwd(void) {\n");
        sb_append(sb, "    char buf[4096];\n");
        sb_append(sb, "#ifdef _WIN32\n    if (!_getcwd(buf, (int)sizeof(buf))) return sub_strdup(\"\");\n");
        sb_append(sb, "#else\n    if (!getcwd(buf, sizeof(buf))) return sub_strdup(\"\");\n#endif\n");
        sb_append(sb, "    return sub_strdup(buf);\n}\n\n");
    }

    sb_append(sb, "static inline uint32_t sub_rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }\n");
    sb_append(sb, "static char* sub_sha256_bytes(const unsigned char* input, size_t len) {\n");
    sb_append(sb, "    static const uint32_t k[64] = {");
    sb_append(sb, "0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,");
    sb_append(sb, "0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,");
    sb_append(sb, "0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,");
    sb_append(sb, "0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,");
    sb_append(sb, "0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,");
    sb_append(sb, "0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,");
    sb_append(sb, "0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,");
    sb_append(sb, "0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};\n");
    sb_append(sb, "    uint32_t h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};\n");
    sb_append(sb, "    if (len>(SIZE_MAX-72)/8) sub_die(\"sha256: input is too large\");\n");
    sb_append(sb, "    size_t total=((len+9+63)/64)*64; unsigned char* msg=(unsigned char*)calloc(total,1); if(!msg) sub_die(\"sha256: out of memory\");\n");
    sb_append(sb, "    if (len>0 && input) memcpy(msg,input,len); msg[len]=0x80; uint64_t bits=(uint64_t)len*8; for(int i=0;i<8;i++) msg[total-1-i]=(unsigned char)(bits>>(i*8));\n");
    sb_append(sb, "    for(size_t off=0;off<total;off+=64){uint32_t w[64]; for(int i=0;i<16;i++) w[i]=((uint32_t)msg[off+i*4]<<24)|((uint32_t)msg[off+i*4+1]<<16)|((uint32_t)msg[off+i*4+2]<<8)|msg[off+i*4+3];\n");
    sb_append(sb, "      for(int i=16;i<64;i++){uint32_t s0=sub_rotr32(w[i-15],7)^sub_rotr32(w[i-15],18)^(w[i-15]>>3),s1=sub_rotr32(w[i-2],17)^sub_rotr32(w[i-2],19)^(w[i-2]>>10);w[i]=w[i-16]+s0+w[i-7]+s1;}\n");
    sb_append(sb, "      uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],q=h[7]; for(int i=0;i<64;i++){uint32_t s1=sub_rotr32(e,6)^sub_rotr32(e,11)^sub_rotr32(e,25),ch=(e&f)^(~e&g),t1=q+s1+ch+k[i]+w[i],s0=sub_rotr32(a,2)^sub_rotr32(a,13)^sub_rotr32(a,22),maj=(a&b)^(a&c)^(b&c),t2=s0+maj;q=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;} h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=q; }\n");
    sb_append(sb, "    free(msg); char* out=(char*)malloc(65); if(!out) sub_die(\"sha256: out of memory\"); for(int i=0;i<8;i++) snprintf(out+i*8,9,\"%%08x\",h[i]); return out;\n");
    sb_append(sb, "}\n");
    sb_append(sb, "static char* sub_sha256(const char* input) {\n");
    sb_append(sb, "    return sub_sha256_bytes((const unsigned char*)(input?input:\"\"), strlen(input?input:\"\"));\n");
    sb_append(sb, "}\n");
    if (uses_sys) {
        sb_append(sb, "static char* sub_sha256_file(const char* path) {\n");
        sb_append(sb, "    size_t len = 0; char* raw = sub_read_file_raw(path, &len);\n");
        sb_append(sb, "    if (!raw) return sub_strdup(\"\");\n");
        sb_append(sb, "    char* h = sub_sha256_bytes((const unsigned char*)raw, len); free(raw); return h;\n");
        sb_append(sb, "}\n");
    }
    sb_append(sb, "\n");

    if (uses_exec) {
        sb_append(sb, "#ifndef _WIN32\n#include <sys/wait.h>\n#include <sys/select.h>\n");
        if (!uses_sys) sb_append(sb, "#include <unistd.h>\n");
        sb_append(sb, "#else\n#include <process.h>\n");
        sb_append(sb, "typedef struct { HANDLE h; char* buf; size_t len; size_t cap; } SubWinPipeR;\n");
        sb_append(sb, "static DWORD WINAPI sub_win_drain_pipe(LPVOID p) {\n");
        sb_append(sb, "    SubWinPipeR* r = (SubWinPipeR*)p; size_t mc = 16*1024*1024; char tmp[4096]; DWORD got = 0;\n");
        sb_append(sb, "    while (ReadFile(r->h, tmp, (DWORD)sizeof(tmp), &got, NULL) && got > 0) {\n");
        sb_append(sb, "        if (r->len < mc) { size_t tk = (size_t)got; if (r->len + tk > mc) tk = mc - r->len;\n");
        sb_append(sb, "            while (r->len + tk + 1 > r->cap) { r->cap *= 2; char* nb = (char*)realloc(r->buf, r->cap); if (!nb) return 0; r->buf = nb; }\n");
        sb_append(sb, "            memcpy(r->buf + r->len, tmp, tk); r->len += tk; }\n");
        sb_append(sb, "    } return 0;\n}\n");
        sb_append(sb, "static void sub_win_append_q(char** b, size_t* l, size_t* c, const char* s) {\n");
        sb_append(sb, "    if (!s) s = \"\"; size_t sl = strlen(s);\n");
        sb_append(sb, "    int need = (sl == 0); for (size_t i = 0; i < sl && !need; i++) if (s[i] == ' ' || s[i] == '\\t' || s[i] == '\"') need = 1;\n");
        sb_append(sb, "    while (*l + sl * 2 + 8 > *c) { *c *= 2; *b = (char*)realloc(*b, *c); }\n");
        sb_append(sb, "    if (!need) { memcpy(*b + *l, s, sl); *l += sl; (*b)[*l] = 0; return; }\n");
        sb_append(sb, "    (*b)[(*l)++] = '\"'; size_t bs = 0;\n");
        sb_append(sb, "    for (size_t i = 0; i < sl; i++) {\n");
        sb_append(sb, "        if (s[i] == '\\\\') { bs++; }\n");
        sb_append(sb, "        else if (s[i] == '\"') { for (size_t k = 0; k < bs * 2 + 1; k++) (*b)[(*l)++] = '\\\\'; (*b)[(*l)++] = '\"'; bs = 0; }\n");
        sb_append(sb, "        else { for (size_t k = 0; k < bs; k++) (*b)[(*l)++] = '\\\\'; bs = 0; (*b)[(*l)++] = s[i]; }\n");
        sb_append(sb, "    }\n");
        sb_append(sb, "    for (size_t k = 0; k < bs * 2; k++) (*b)[(*l)++] = '\\\\'; (*b)[(*l)++] = '\"'; (*b)[*l] = 0;\n}\n");
        sb_append(sb, "#endif\n");
        sb_append(sb, "static SubObject* sub_exec(const char* cmd) {\n");
        sb_append(sb, "    if (!cmd) cmd = \"\";\n");
        sb_append(sb, "#ifdef _WIN32\n    FILE* pipe = _popen(cmd, \"r\");\n#else\n    FILE* pipe = popen(cmd, \"r\");\n#endif\n");
        sb_append(sb, "    if (!pipe) sub_die(\"exec: cannot run command\");\n");
        sb_append(sb, "    size_t cap = 4096, len = 0; char* out = (char*)malloc(cap);\n");
        sb_append(sb, "#ifdef _WIN32\n    if (!out) { _pclose(pipe); sub_die(\"exec: out of memory\"); }\n#else\n    if (!out) { pclose(pipe); sub_die(\"exec: out of memory\"); }\n#endif\n");
        sb_append(sb, "    char buf[1024];\n");
        sb_append(sb, "    while (fgets(buf, sizeof(buf), pipe)) {\n");
        sb_append(sb, "        size_t n = strlen(buf);\n");
        sb_append(sb, "        if (len + n + 1 > cap) {\n");
        sb_append(sb, "            while (len + n + 1 > cap) cap *= 2;\n");
        sb_append(sb, "            out = (char*)realloc(out, cap); if (!out) sub_die(\"exec: out of memory\");\n");
        sb_append(sb, "        }\n");
        sb_append(sb, "        memcpy(out + len, buf, n); len += n;\n");
        sb_append(sb, "    }\n");
        sb_append(sb, "    out[len] = 0;\n");
        sb_append(sb, "#ifdef _WIN32\n    int st = _pclose(pipe); int code = st;\n");
        sb_append(sb, "#else\n    int st = pclose(pipe); int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);\n#endif\n");
        sb_append(sb, "    SubObject* r = sub_object_new();\n");
        sb_append(sb, "    sub_obj_set(r, \"code\", GEN_VK_INT, (long long)code);\n");
        sb_append(sb, "    sub_obj_set(r, \"out\", GEN_VK_STRING, (long long)(intptr_t)out);\n");
        sb_append(sb, "    return r;\n}\n");
        sb_append(sb, "static SubObject* sub_exec_argv(SubArray* arr) {\n");
        sb_append(sb, "    if (!arr || arr->count < 1) sub_die(\"exec_argv requires a non-empty array\");\n");
        sb_append(sb, "    long long argc = arr->count;\n");
        sb_append(sb, "    char** argv = (char**)calloc((size_t)argc + 1, sizeof(char*));\n");
        sb_append(sb, "    if (!argv) sub_die(\"exec_argv: out of memory\");\n");
        sb_append(sb, "    for (long long i = 0; i < argc; i++) {\n");
        sb_append(sb, "        int k = (arr->kind == GEN_VK_DYNAMIC) ? arr->kinds[i] : arr->kind;\n");
        sb_append(sb, "        argv[i] = sub_val_format(k, arr->items[i]);\n");
        sb_append(sb, "    }\n");
        sb_append(sb, "    if (!argv[0] || !argv[0][0]) sub_die(\"exec_argv: empty executable name\");\n");
        sb_append(sb, "#ifdef _WIN32\n");
        sb_append(sb, "    size_t cl = 0, cc = 256; char* clb = (char*)malloc(cc); clb[0] = 0;\n");
        sb_append(sb, "    for (long long i = 0; i < argc; i++) { if (i > 0) { if (cl + 2 > cc) { cc *= 2; clb = (char*)realloc(clb, cc); } clb[cl++] = ' '; clb[cl] = 0; } sub_win_append_q(&clb, &cl, &cc, argv[i]); }\n");
        sb_append(sb, "    SECURITY_ATTRIBUTES sa; memset(&sa, 0, sizeof sa); sa.nLength = sizeof sa; sa.bInheritHandle = TRUE;\n");
        sb_append(sb, "    HANDLE orh = NULL, owh = NULL, erh = NULL, ewh = NULL;\n");
        sb_append(sb, "    int code = 127; char* ob = NULL; char* eb = NULL;\n");
        sb_append(sb, "    if (CreatePipe(&orh, &owh, &sa, 0) && CreatePipe(&erh, &ewh, &sa, 0)) {\n");
        sb_append(sb, "        SetHandleInformation(orh, HANDLE_FLAG_INHERIT, 0); SetHandleInformation(erh, HANDLE_FLAG_INHERIT, 0);\n");
        sb_append(sb, "        STARTUPINFOA si; PROCESS_INFORMATION pi; memset(&si, 0, sizeof si); memset(&pi, 0, sizeof pi);\n");
        sb_append(sb, "        si.cb = sizeof si; si.dwFlags = STARTF_USESTDHANDLES;\n");
        sb_append(sb, "        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE); si.hStdOutput = owh; si.hStdError = ewh;\n");
        sb_append(sb, "        BOOL ok = CreateProcessA(NULL, clb, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);\n");
        sb_append(sb, "        CloseHandle(owh); CloseHandle(ewh);\n");
        sb_append(sb, "        if (ok) {\n");
        sb_append(sb, "            SubWinPipeR ro = { orh, (char*)malloc(4096), 0, 4096 }; SubWinPipeR re = { erh, (char*)malloc(4096), 0, 4096 };\n");
        sb_append(sb, "            HANDLE th = CreateThread(NULL, 0, sub_win_drain_pipe, &re, 0, NULL);\n");
        sb_append(sb, "            sub_win_drain_pipe(&ro); if (th) { WaitForSingleObject(th, INFINITE); CloseHandle(th); } else sub_win_drain_pipe(&re);\n");
        sb_append(sb, "            WaitForSingleObject(pi.hProcess, INFINITE); DWORD ec = 0; GetExitCodeProcess(pi.hProcess, &ec); code = (int)ec;\n");
        sb_append(sb, "            CloseHandle(pi.hProcess); CloseHandle(pi.hThread);\n");
        sb_append(sb, "            if (ro.buf) { ro.buf[ro.len] = 0; ob = ro.buf; } if (re.buf) { re.buf[re.len] = 0; eb = re.buf; }\n");
        sb_append(sb, "        } else {\n");
        sb_append(sb, "            char em[256] = \"\"; DWORD err = GetLastError();\n");
        sb_append(sb, "            DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM|FORMAT_MESSAGE_IGNORE_INSERTS, NULL, err, 0, em, (DWORD)sizeof(em)-1, NULL);\n");
        sb_append(sb, "            eb = sub_strdup(n > 0 ? em : \"CreateProcessA failed\");\n");
        sb_append(sb, "        }\n");
        sb_append(sb, "        CloseHandle(orh); CloseHandle(erh);\n");
        sb_append(sb, "    } else { if (orh) CloseHandle(orh); if (owh) CloseHandle(owh); if (erh) CloseHandle(erh); if (ewh) CloseHandle(ewh); eb = sub_strdup(\"CreatePipe failed\"); }\n");
        sb_append(sb, "    free(clb); if (!ob) ob = sub_strdup(\"\"); if (!eb) eb = sub_strdup(\"\");\n");
        sb_append(sb, "#else\n");
        sb_append(sb, "    int op[2] = {-1,-1}, ep[2] = {-1,-1};\n");
        sb_append(sb, "    if (pipe(op) != 0 || pipe(ep) != 0) sub_die(\"exec_argv: pipe failed\");\n");
        sb_append(sb, "    pid_t pid = fork();\n");
        sb_append(sb, "    if (pid < 0) sub_die(\"exec_argv: fork failed\");\n");
        sb_append(sb, "    if (pid == 0) {\n");
        sb_append(sb, "        dup2(op[1], STDOUT_FILENO); dup2(ep[1], STDERR_FILENO);\n");
        sb_append(sb, "        close(op[0]); close(op[1]); close(ep[0]); close(ep[1]);\n");
        sb_append(sb, "        execvp(argv[0], argv);\n");
        sb_append(sb, "        const char* m = strerror(errno); if (m) { ssize_t u1 = write(STDERR_FILENO, m, strlen(m)); ssize_t u2 = write(STDERR_FILENO, \"\\n\", 1); (void)u1; (void)u2; }\n");
        sb_append(sb, "        _exit(127);\n");
        sb_append(sb, "    }\n");
        sb_append(sb, "    close(op[1]); close(ep[1]);\n");
        sb_append(sb, "    size_t oc = 4096, ol = 0, ec = 4096, el = 0, mc = 16*1024*1024;\n");
        sb_append(sb, "    char* ob = (char*)malloc(oc); char* eb = (char*)malloc(ec);\n");
        sb_append(sb, "    int ofd = op[0], efd = ep[0];\n");
        sb_append(sb, "    while ((ofd >= 0 || efd >= 0) && ob && eb) {\n");
        sb_append(sb, "        fd_set rf; FD_ZERO(&rf); int mf = -1;\n");
        sb_append(sb, "        if (ofd >= 0) { FD_SET(ofd, &rf); if (ofd > mf) mf = ofd; }\n");
        sb_append(sb, "        if (efd >= 0) { FD_SET(efd, &rf); if (efd > mf) mf = efd; }\n");
        sb_append(sb, "        int rv = select(mf + 1, &rf, NULL, NULL, NULL);\n");
        sb_append(sb, "        if (rv < 0) { if (errno == EINTR) continue; break; }\n");
        sb_append(sb, "        char tmp[4096];\n");
        sb_append(sb, "        if (ofd >= 0 && FD_ISSET(ofd, &rf)) {\n");
        sb_append(sb, "            ssize_t n = read(ofd, tmp, sizeof(tmp));\n");
        sb_append(sb, "            if (n <= 0) { close(ofd); ofd = -1; }\n");
        sb_append(sb, "            else if (ol < mc) { size_t tk = (size_t)n; if (ol + tk > mc) tk = mc - ol; while (ol + tk + 1 > oc) { oc *= 2; ob = (char*)realloc(ob, oc); } if (ob) { memcpy(ob + ol, tmp, tk); ol += tk; } }\n");
        sb_append(sb, "        }\n");
        sb_append(sb, "        if (efd >= 0 && FD_ISSET(efd, &rf)) {\n");
        sb_append(sb, "            ssize_t n = read(efd, tmp, sizeof(tmp));\n");
        sb_append(sb, "            if (n <= 0) { close(efd); efd = -1; }\n");
        sb_append(sb, "            else if (el < mc) { size_t tk = (size_t)n; if (el + tk > mc) tk = mc - el; while (el + tk + 1 > ec) { ec *= 2; eb = (char*)realloc(eb, ec); } if (eb) { memcpy(eb + el, tmp, tk); el += tk; } }\n");
        sb_append(sb, "        }\n");
        sb_append(sb, "    }\n");
        sb_append(sb, "    if (ofd >= 0) close(ofd); if (efd >= 0) close(efd);\n");
        sb_append(sb, "    int st = 0; while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}\n");
        sb_append(sb, "    int code = WIFEXITED(st) ? WEXITSTATUS(st) : (WIFSIGNALED(st) ? 128 + WTERMSIG(st) : st);\n");
        sb_append(sb, "    if (ob) ob[ol] = 0; else ob = sub_strdup(\"\");\n");
        sb_append(sb, "    if (eb) eb[el] = 0; else eb = sub_strdup(\"\");\n");
        sb_append(sb, "#endif\n");
        sb_append(sb, "    for (long long i = 0; i < argc; i++) free(argv[i]); free(argv);\n");
        sb_append(sb, "    SubObject* r = sub_object_new();\n");
        sb_append(sb, "    sub_obj_set(r, \"code\", GEN_VK_INT, (long long)code);\n");
        sb_append(sb, "    sub_obj_set(r, \"out\", GEN_VK_STRING, (long long)(intptr_t)ob);\n");
        sb_append(sb, "    sub_obj_set(r, \"err\", GEN_VK_STRING, (long long)(intptr_t)eb);\n");
        sb_append(sb, "    sub_obj_set(r, \"ok\", GEN_VK_BOOL, (long long)(code == 0));\n");
        sb_append(sb, "    return r;\n}\n\n");
    }

    /* Networking builtins: the same minimal HTTP/1.1-over-sockets client the
       interpreter has, so a program using net_fetch means the same thing
       through subc as through subi. http:// only; https needs TLS and dies
       with the interpreter's message rather than returning nothing.
       The headers are emitted only when the program actually calls one of
       the builtins: unistd.h in particular declares truncate(), which
       collides with a stdlib function of the same name (conformance case
       19) when it is included for a program that never networks. */
    if (uses_net) {
        sb_append(sb, "#ifndef _WIN32\n");
        sb_append(sb, "#include <sys/types.h>\n#include <sys/socket.h>\n");
        sb_append(sb, "#include <netinet/in.h>\n#include <netdb.h>\n#include <arpa/inet.h>\n");
        if (!uses_sys && !uses_exec) sb_append(sb, "extern int close(int);\n");
        sb_append(sb, "#endif\n");
        sb_append(sb, "static char* sub_net_request(const char* method, const char* url, const char* body) {\n");
        sb_append(sb, "    if (!sub_wsa_init()) sub_die(\"net_fetch: winsock init failed\");\n");
        sb_append(sb, "    if (!url || strncmp(url, \"http://\", 7) != 0) {\n");
        sb_append(sb, "        if (url && strncmp(url, \"https://\", 8) == 0)\n");
        sb_append(sb, "            sub_die(\"https is not supported by net_fetch (no TLS in the builtin HTTP client)\");\n");
        sb_append(sb, "        sub_die(\"net_fetch needs an http:// URL\");\n");
        sb_append(sb, "    }\n");
        sb_append(sb, "    char host[256]; int port = 80; const char* path = \"/\";\n");
        sb_append(sb, "    const char* p = url + 7; const char* slash = strchr(p, '/');\n");
        sb_append(sb, "    size_t hl = slash ? (size_t)(slash - p) : strlen(p);\n");
        sb_append(sb, "    if (hl == 0 || hl >= sizeof(host)) sub_die(\"net_fetch: invalid host\");\n");
        sb_append(sb, "    memcpy(host, p, hl); host[hl] = 0;\n");
        sb_append(sb, "    if (slash) path = slash;\n");
        sb_append(sb, "    char* colon = strchr(host, ':');\n");
        sb_append(sb, "    if (colon) { *colon = 0; port = atoi(colon + 1); if (port <= 0) port = 80; }\n");
        sb_append(sb, "    struct addrinfo hints, *res = NULL;\n");
        sb_append(sb, "    memset(&hints, 0, sizeof hints);\n");
        sb_append(sb, "    hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;\n");
        sb_append(sb, "    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res)\n");
        sb_append(sb, "        sub_die(\"net_fetch: cannot resolve host\");\n");
        sb_append(sb, "    struct sockaddr_storage ss; memset(&ss, 0, sizeof ss);\n");
        sb_append(sb, "    socklen_t ss_len = (socklen_t)res->ai_addrlen;\n");
        sb_append(sb, "    memcpy(&ss, res->ai_addr, res->ai_addrlen);\n");
        sb_append(sb, "    if (ss.ss_family == AF_INET) ((struct sockaddr_in*)&ss)->sin_port = htons((uint16_t)port);\n");
        sb_append(sb, "    else ((struct sockaddr_in6*)&ss)->sin6_port = htons((uint16_t)port);\n");
        sb_append(sb, "#ifdef _WIN32\n    SOCKET _s = socket(res->ai_family, SOCK_STREAM, 0); freeaddrinfo(res);\n    if (_s == INVALID_SOCKET) sub_die(\"net_fetch: cannot create socket\");\n    int fd = (int)(intptr_t)_s;\n");
        sb_append(sb, "#else\n    int fd = socket(res->ai_family, SOCK_STREAM, 0); freeaddrinfo(res);\n    if (fd < 0) sub_die(\"net_fetch: cannot create socket\");\n#endif\n");
        sb_append(sb, "    if (connect(SUB_SOCK(fd), (struct sockaddr*)&ss, (int)ss_len) != 0) { sub_sock_close(fd); sub_die(\"net_fetch: cannot connect\"); }\n");
        sb_append(sb, "    char req[4096]; int n = snprintf(req, sizeof req,\n");
        sb_append(sb, "        \"%%s %%s HTTP/1.1\\r\\nHost: %%s\\r\\nConnection: close\\r\\nUser-Agent: SUB-lang/1.0\\r\\n\",\n");
        sb_append(sb, "        method, path, host);\n");
        sb_append(sb, "    if (body && strcmp(method, \"POST\") == 0)\n");
        sb_append(sb, "        n += snprintf(req + n, sizeof(req) - (size_t)n,\n");
        sb_append(sb, "            \"Content-Type: text/plain\\r\\nContent-Length: %%zu\\r\\n\", strlen(body));\n");
        sb_append(sb, "    n += snprintf(req + n, sizeof(req) - (size_t)n, \"\\r\\n\");\n");
        sb_append(sb, "    if (n <= 0 || (size_t)n >= sizeof(req)) { sub_sock_close(fd); sub_die(\"net_fetch: request too long\"); }\n");
        sb_append(sb, "    size_t off = 0;\n");
        sb_append(sb, "    while (off < (size_t)n) {\n");
        sb_append(sb, "        long long w = sub_sock_send(fd, req + off, (size_t)n - off, 0);\n");
        sb_append(sb, "        if (w <= 0) { sub_sock_close(fd); sub_die(\"net_fetch: send failed\"); }\n");
        sb_append(sb, "        off += (size_t)w;\n");
        sb_append(sb, "    }\n");
        sb_append(sb, "    if (body && strcmp(method, \"POST\") == 0) {\n");
        sb_append(sb, "        const char* bp = body; size_t bl = strlen(bp); off = 0;\n");
        sb_append(sb, "        while (off < bl) {\n");
        sb_append(sb, "            long long w = sub_sock_send(fd, bp + off, bl - off, 0);\n");
        sb_append(sb, "            if (w <= 0) { sub_sock_close(fd); sub_die(\"net_fetch: send failed\"); }\n");
        sb_append(sb, "            off += (size_t)w;\n");
        sb_append(sb, "        }\n");
        sb_append(sb, "    }\n");
        sb_append(sb, "    size_t cap = 65536, len = 0; char* raw = (char*)malloc(cap);\n");
        sb_append(sb, "    if (!raw) { sub_sock_close(fd); sub_die(\"net_fetch: out of memory\"); }\n");
        sb_append(sb, "    for (;;) {\n");
        sb_append(sb, "        if (len == cap) { cap *= 2; raw = (char*)realloc(raw, cap); if (!raw) { sub_sock_close(fd); sub_die(\"net_fetch: out of memory\"); } }\n");
        sb_append(sb, "        long long r = sub_sock_recv(fd, raw + len, cap - len);\n");
        sb_append(sb, "        if (r == 0) break;\n");
        sb_append(sb, "        if (r < 0) { sub_sock_close(fd); free(raw); sub_die(\"net_fetch: read failed\"); }\n");
        sb_append(sb, "        len += (size_t)r;\n");
        sb_append(sb, "    }\n");
        sb_append(sb, "    sub_sock_close(fd);\n");
        sb_append(sb, "    raw = (char*)realloc(raw, len + 1); if (!raw) sub_die(\"net_fetch: out of memory\");\n");
        sb_append(sb, "    raw[len] = 0;\n");
        sb_append(sb, "    char* hdr_end = strstr(raw, \"\\r\\n\\r\\n\");\n");
        sb_append(sb, "    if (!hdr_end) { free(raw); sub_die(\"net_fetch: malformed HTTP response\"); }\n");
        sb_append(sb, "    *hdr_end = 0;\n");
        sb_append(sb, "    char* body_start = hdr_end + 4;\n");
        sb_append(sb, "    long long content_len = -1;\n");
        sb_append(sb, "    char* line = raw;\n");
        sb_append(sb, "    while ((line = strstr(line, \"\\r\\n\")) != NULL) {\n");
        sb_append(sb, "        line += 2;\n");
        sb_append(sb, "        if (strncasecmp(line, \"Content-Length:\", 15) == 0) content_len = strtoll(line + 15, NULL, 10);\n");
        sb_append(sb, "    }\n");
        sb_append(sb, "    size_t blen = (content_len >= 0 && (size_t)content_len <= len - (size_t)(body_start - raw))\n");
        sb_append(sb, "                ? (size_t)content_len : len - (size_t)(body_start - raw);\n");
        sb_append(sb, "    char* out = (char*)malloc(blen + 1); if (!out) sub_die(\"net_fetch: out of memory\");\n");
        sb_append(sb, "    memmove(out, body_start, blen); out[blen] = 0;\n");
        sb_append(sb, "    free(raw);\n");
        sb_append(sb, "    return out;\n");
        sb_append(sb, "}\n");
        sb_append(sb, "static inline char* sub_net_fetch(const char* url) { return sub_net_request(\"GET\", url, NULL); }\n");
        sb_append(sb, "static inline char* sub_net_post(const char* url, const char* body) { return sub_net_request(\"POST\", url, body); }\n");
        sb_append(sb, "static inline long long sub_net_download(const char* url, const char* path) {\n");
        sb_append(sb, "    char* b = sub_net_request(\"GET\", url, NULL);\n");
        sb_append(sb, "    FILE* f = fopen(path, \"wb\");\n");
        sb_append(sb, "    if (!f) sub_die(\"net_download: cannot open output file\");\n");
        sb_append(sb, "    size_t n = fwrite(b, 1, strlen(b), f);\n");
        sb_append(sb, "    fclose(f); return (long long)n;\n");
        sb_append(sb, "}\n\n");
    }

    if (uses_time) {
        sb_append(sb, "#include <time.h>\n");
        sb_append(sb, "#ifdef _WIN32\n");
        sb_append(sb, "static inline long long sub_time_ms(void) {\n");
        sb_append(sb, "    FILETIME ft; ULARGE_INTEGER ul; GetSystemTimeAsFileTime(&ft);\n");
        sb_append(sb, "    ul.LowPart = ft.dwLowDateTime; ul.HighPart = ft.dwHighDateTime;\n");
        sb_append(sb, "    return (long long)((ul.QuadPart - 116444736000000000ULL) / 10000ULL);\n}\n");
        sb_append(sb, "static inline void sub_sleep_ms(long long ms) { if (ms > 0) Sleep((DWORD)ms); }\n");
        sb_append(sb, "#else\n");
        sb_append(sb, "static inline long long sub_time_ms(void) {\n");
        sb_append(sb, "    struct timespec ts; if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;\n");
        sb_append(sb, "    return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000LL);\n}\n");
        sb_append(sb, "static inline void sub_sleep_ms(long long ms) {\n");
        sb_append(sb, "    if (ms <= 0) return; struct timespec ts; ts.tv_sec = (time_t)(ms / 1000LL); ts.tv_nsec = (long)((ms %% 1000LL) * 1000000LL);\n");
        sb_append(sb, "    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}\n}\n");
        sb_append(sb, "#endif\n\n");
    }

    if (uses_tcp) {
        sb_append(sb, "#ifndef _WIN32\n");
        if (!uses_net) {
            sb_append(sb, "#include <sys/types.h>\n#include <sys/socket.h>\n");
            sb_append(sb, "#include <netinet/in.h>\n#include <netdb.h>\n#include <arpa/inet.h>\n");
            if (!uses_sys && !uses_exec) sb_append(sb, "extern int close(int);\n");
        } else {
            sb_append(sb, "#include <netinet/in.h>\n#include <arpa/inet.h>\n");
        }
        sb_append(sb, "#include <signal.h>\n");
        sb_append(sb, "static void sub_sigpipe_ign(void) { static int d = 0; if (!d) { d = 1; signal(SIGPIPE, SIG_IGN); } }\n");
        sb_append(sb, "#else\nstatic void sub_sigpipe_ign(void) {}\n#endif\n");
        sb_append(sb, "static int sub_resolve_ipv4(const char* host, int port, struct sockaddr_in* out, int for_bind) {\n");
        sb_append(sb, "    memset(out, 0, sizeof(*out)); out->sin_family = AF_INET; out->sin_port = htons((uint16_t)port);\n");
        sb_append(sb, "    if (!host || !host[0] || strcmp(host, \"0.0.0.0\") == 0) { out->sin_addr.s_addr = for_bind ? htonl(INADDR_ANY) : htonl(INADDR_LOOPBACK); return 0; }\n");
        sb_append(sb, "    if (strcmp(host, \"localhost\") == 0) { out->sin_addr.s_addr = htonl(INADDR_LOOPBACK); return 0; }\n");
        sb_append(sb, "    if (inet_pton(AF_INET, host, &out->sin_addr) == 1) return 0;\n");
        sb_append(sb, "    struct addrinfo hints, *res = NULL; memset(&hints, 0, sizeof hints);\n");
        sb_append(sb, "    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;\n");
        sb_append(sb, "    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return -1;\n");
        sb_append(sb, "    out->sin_addr = ((struct sockaddr_in*)res->ai_addr)->sin_addr; freeaddrinfo(res); return 0;\n}\n");
        sb_append(sb, "static long long sub_tcp_listen(const char* host, int port) {\n");
        sb_append(sb, "    if (port < 0 || port > 65535 || !sub_wsa_init()) return -1;\n");
        sb_append(sb, "    sub_sigpipe_ign(); struct sockaddr_in sa;\n");
        sb_append(sb, "    if (sub_resolve_ipv4(host, port, &sa, 1) != 0) return -1;\n");
        sb_append(sb, "#ifdef _WIN32\n    SOCKET _s = socket(AF_INET, SOCK_STREAM, 0); if (_s == INVALID_SOCKET) return -1; int fd = (int)(intptr_t)_s;\n");
        sb_append(sb, "#else\n    int fd = socket(AF_INET, SOCK_STREAM, 0); if (fd < 0) return -1;\n#endif\n");
        sb_append(sb, "#ifdef _WIN32\n#ifdef SO_EXCLUSIVEADDRUSE\n    { int yes = 1; setsockopt(SUB_SOCK(fd), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&yes, (int)sizeof yes); }\n#endif\n");
        sb_append(sb, "#else\n    { int yes = 1; setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof yes); }\n#endif\n");
        sb_append(sb, "    if (bind(SUB_SOCK(fd), (struct sockaddr*)&sa, (int)sizeof sa) != 0) { sub_sock_close(fd); return -1; }\n");
        sb_append(sb, "    if (listen(SUB_SOCK(fd), 128) != 0) { sub_sock_close(fd); return -1; }\n    return (long long)fd;\n}\n");
        sb_append(sb, "static long long sub_tcp_accept(int sfd) {\n");
        sb_append(sb, "    if (sfd < 0) return -1;\n");
        sb_append(sb, "#ifdef _WIN32\n    SOCKET c = accept(SUB_SOCK(sfd), NULL, NULL); return (c == INVALID_SOCKET) ? -1 : (long long)(intptr_t)c;\n");
        sb_append(sb, "#else\n    for (;;) { int c = accept(sfd, NULL, NULL); if (c >= 0) return (long long)c; if (errno == EINTR) continue; return -1; }\n#endif\n}\n");
        sb_append(sb, "static long long sub_tcp_connect(const char* host, int port) {\n");
        sb_append(sb, "    if (port <= 0 || port > 65535 || !sub_wsa_init()) return -1;\n");
        sb_append(sb, "    sub_sigpipe_ign(); struct sockaddr_in sa;\n");
        sb_append(sb, "    if (sub_resolve_ipv4(host, port, &sa, 0) != 0) return -1;\n");
        sb_append(sb, "#ifdef _WIN32\n    SOCKET _s = socket(AF_INET, SOCK_STREAM, 0); if (_s == INVALID_SOCKET) return -1; int fd = (int)(intptr_t)_s;\n");
        sb_append(sb, "#else\n    int fd = socket(AF_INET, SOCK_STREAM, 0); if (fd < 0) return -1;\n#endif\n");
        sb_append(sb, "    for (;;) { if (connect(SUB_SOCK(fd), (struct sockaddr*)&sa, (int)sizeof sa) == 0) return (long long)fd; if (sub_sock_intr()) continue; sub_sock_close(fd); return -1; }\n}\n");
        sb_append(sb, "static char* sub_tcp_read(int fd, long long max_bytes) {\n");
        sb_append(sb, "    if (fd < 0 || max_bytes <= 0) return sub_strdup(\"\");\n");
        sb_append(sb, "    if (max_bytes > 16 * 1024 * 1024) max_bytes = 16 * 1024 * 1024;\n");
        sb_append(sb, "    char* buf = (char*)malloc((size_t)max_bytes + 1); if (!buf) return sub_strdup(\"\");\n");
        sb_append(sb, "    long long n; for (;;) { n = sub_sock_recv(fd, buf, (size_t)max_bytes); if (n < 0 && sub_sock_intr()) continue; break; }\n");
        sb_append(sb, "    if (n <= 0) { free(buf); return sub_strdup(\"\"); }\n");
        sb_append(sb, "    buf[n] = 0; return buf;\n}\n");
        sb_append(sb, "static long long sub_tcp_write_n(int fd, const char* data, size_t len) {\n");
        sb_append(sb, "    if (fd < 0) return -1; if (!data || len == 0) return 0;\n");
        sb_append(sb, "    sub_sigpipe_ign(); size_t sent = 0;\n");
        sb_append(sb, "    while (sent < len) {\n");
        sb_append(sb, "#ifdef MSG_NOSIGNAL\n        long long n = sub_sock_send(fd, data + sent, len - sent, MSG_NOSIGNAL);\n#else\n        long long n = sub_sock_send(fd, data + sent, len - sent, 0);\n#endif\n");
        sb_append(sb, "        if (n < 0) { if (sub_sock_intr()) continue; return -1; }\n        if (n == 0) return -1;\n        sent += (size_t)n;\n    }\n    return (long long)sent;\n}\n");
        sb_append(sb, "static inline long long sub_tcp_write(int fd, const char* data) { return sub_tcp_write_n(fd, data, data ? strlen(data) : 0); }\n");
        sb_append(sb, "static inline int sub_tcp_close(int fd) { return (fd >= 0 && sub_sock_close(fd) == 0) ? 1 : 0; }\n");
        sb_append(sb, "static char* sub_tcp_peer(int fd) {\n");
        sb_append(sb, "    if (fd < 0) return sub_strdup(\"\"); struct sockaddr_in sa; socklen_t al = sizeof sa;\n");
        sb_append(sb, "    if (getpeername(SUB_SOCK(fd), (struct sockaddr*)&sa, &al) != 0) return sub_strdup(\"\");\n");
        sb_append(sb, "    char ip[64] = \"\"; if (!inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof ip)) return sub_strdup(\"\");\n");
        sb_append(sb, "    char out[96]; snprintf(out, sizeof out, \"%%s:%%d\", ip, (int)ntohs(sa.sin_port)); return sub_strdup(out);\n}\n");
        sb_append(sb, "static long long sub_tcp_port(int fd) {\n");
        sb_append(sb, "    if (fd < 0) return -1; struct sockaddr_in sa; socklen_t al = sizeof sa;\n");
        sb_append(sb, "    if (getsockname(SUB_SOCK(fd), (struct sockaddr*)&sa, &al) != 0) return -1;\n    return (long long)ntohs(sa.sin_port);\n}\n");
        sb_append(sb, "static const char* sub_http_reason(int st) {\n");
        sb_append(sb, "    switch (st) { case 200: return \"OK\"; case 201: return \"Created\"; case 204: return \"No Content\";\n");
        sb_append(sb, "    case 301: return \"Moved Permanently\"; case 302: return \"Found\"; case 400: return \"Bad Request\";\n");
        sb_append(sb, "    case 401: return \"Unauthorized\"; case 403: return \"Forbidden\"; case 404: return \"Not Found\";\n");
        sb_append(sb, "    case 405: return \"Method Not Allowed\"; case 500: return \"Internal Server Error\";\n");
        sb_append(sb, "    default: return (st >= 200 && st < 300) ? \"OK\" : \"Error\"; }\n}\n");
        sb_append(sb, "static SubObject* sub_http_read_request(int fd) {\n");
        sb_append(sb, "    if (fd < 0) return NULL; size_t cap = 8192, len = 0; char* buf = (char*)malloc(cap + 1);\n");
        sb_append(sb, "    if (!buf) return NULL; size_t hdr_end = 0, sep = 0; int found = 0;\n");
        sb_append(sb, "    while (!found) {\n");
        sb_append(sb, "        if (len + 2048 > cap) { if (cap >= 65536) { free(buf); return NULL; } cap *= 2; char* nb = (char*)realloc(buf, cap + 1); if (!nb) { free(buf); return NULL; } buf = nb; }\n");
        sb_append(sb, "        long long n; for (;;) { n = sub_sock_recv(fd, buf + len, cap - len); if (n < 0 && sub_sock_intr()) continue; break; }\n");
        sb_append(sb, "        if (n <= 0) break; len += (size_t)n; buf[len] = 0;\n");
        sb_append(sb, "        char* p = strstr(buf, \"\\r\\n\\r\\n\"); if (p) { hdr_end = (size_t)(p - buf); sep = 4; found = 1; }\n");
        sb_append(sb, "        else { char* p2 = strstr(buf, \"\\n\\n\"); if (p2) { hdr_end = (size_t)(p2 - buf); sep = 2; found = 1; } }\n");
        sb_append(sb, "    }\n    if (!found || len == 0) { free(buf); return NULL; }\n");
        sb_append(sb, "    size_t body_off = hdr_end + sep; buf[hdr_end] = 0;\n");
        sb_append(sb, "    char* le = strchr(buf, '\\n'); char* hs = le ? (le + 1) : (buf + hdr_end); if (le) { if (le > buf && le[-1] == '\\r') le[-1] = 0; *le = 0; }\n");
        sb_append(sb, "    char* sp1 = strchr(buf, ' '); if (!sp1) { free(buf); return NULL; } *sp1 = 0;\n");
        sb_append(sb, "    const char* method = buf; char* target = sp1 + 1; while (*target == ' ') target++;\n");
        sb_append(sb, "    char* sp2 = strchr(target, ' '); const char* ver = \"HTTP/1.1\";\n");
        sb_append(sb, "    if (sp2) { *sp2 = 0; ver = sp2 + 1; while (*ver == ' ') ver++; }\n");
        sb_append(sb, "    char* raw_path = sub_strdup(target); char* qm = strchr(target, '?'); const char* query = \"\";\n");
        sb_append(sb, "    if (qm) { *qm = 0; query = qm + 1; }\n");
        sb_append(sb, "    SubObject* hdrs = sub_object_new(); long long clen = 0; char* cur = hs;\n");
        sb_append(sb, "    while (cur < buf + hdr_end && *cur) {\n");
        sb_append(sb, "        char* nl = strchr(cur, '\\n'); char* ncur = nl ? (nl + 1) : (buf + hdr_end); if (nl) { if (nl > cur && nl[-1] == '\\r') nl[-1] = 0; *nl = 0; }\n");
        sb_append(sb, "        char* col = strchr(cur, ':');\n");
        sb_append(sb, "        if (col) {\n");
        sb_append(sb, "            *col = 0; char* k = cur; while (*k == ' ' || *k == '\\t') k++;\n");
        sb_append(sb, "            size_t kl = strlen(k); while (kl > 0 && (k[kl-1] == ' ' || k[kl-1] == '\\t')) k[--kl] = 0;\n");
        sb_append(sb, "            for (size_t i = 0; i < kl; i++) k[i] = (char)tolower((unsigned char)k[i]);\n");
        sb_append(sb, "            char* v = col + 1; while (*v == ' ' || *v == '\\t') v++;\n");
        sb_append(sb, "            size_t vl = strlen(v); while (vl > 0 && (v[vl-1] == ' ' || v[vl-1] == '\\t' || v[vl-1] == '\\r')) v[--vl] = 0;\n");
        sb_append(sb, "            sub_obj_set(hdrs, k, GEN_VK_STRING, (long long)(intptr_t)sub_strdup(v));\n");
        sb_append(sb, "            if (strcmp(k, \"content-length\") == 0) { clen = strtoll(v, NULL, 10); if (clen < 0) clen = 0; if (clen > 16*1024*1024) clen = 16*1024*1024; }\n");
        sb_append(sb, "        }\n        if (!nl) break; cur = ncur;\n    }\n");
        sb_append(sb, "    SubObject* req = sub_object_new();\n");
        sb_append(sb, "    sub_obj_set(req, \"method\", GEN_VK_STRING, (long long)(intptr_t)sub_strdup(method));\n");
        sb_append(sb, "    sub_obj_set(req, \"path\", GEN_VK_STRING, (long long)(intptr_t)sub_strdup(target));\n");
        sb_append(sb, "    sub_obj_set(req, \"raw_path\", GEN_VK_STRING, (long long)(intptr_t)raw_path);\n");
        sb_append(sb, "    sub_obj_set(req, \"query\", GEN_VK_STRING, (long long)(intptr_t)sub_strdup(query));\n");
        sb_append(sb, "    sub_obj_set(req, \"version\", GEN_VK_STRING, (long long)(intptr_t)sub_strdup(ver));\n");
        sb_append(sb, "    sub_obj_set(req, \"headers\", GEN_VK_OBJECT, (long long)(intptr_t)hdrs);\n");
        sb_append(sb, "    size_t need = body_off + (size_t)clen;\n");
        sb_append(sb, "    if (need > cap) { char* nb = (char*)realloc(buf, need + 1); if (!nb) { free(buf); return NULL; } buf = nb; cap = need; }\n");
        sb_append(sb, "    while (len < need) { long long n; for (;;) { n = sub_sock_recv(fd, buf + len, need - len); if (n < 0 && sub_sock_intr()) continue; break; } if (n <= 0) break; len += (size_t)n; }\n");
        sb_append(sb, "    size_t hb = (len > body_off) ? (len - body_off) : 0; if (hb > (size_t)clen) hb = (size_t)clen;\n");
        sb_append(sb, "    char* body = (char*)malloc(hb + 1); if (hb > 0) memcpy(body, buf + body_off, hb); body[hb] = 0;\n");
        sb_append(sb, "    sub_obj_set(req, \"body\", GEN_VK_STRING, (long long)(intptr_t)body);\n");
        sb_append(sb, "    free(buf); return req;\n}\n");
        sb_append(sb, "static long long sub_http_send_response(int fd, int st, const char* ctype, const char* body) {\n");
        sb_append(sb, "    if (fd < 0) return -1; if (!ctype || !*ctype) ctype = \"text/plain; charset=utf-8\"; if (!body) body = \"\";\n");
        sb_append(sb, "    size_t bl = strlen(body); char shdr[1024]; char* hdr = shdr;\n");
        sb_append(sb, "    int hl = snprintf(hdr, sizeof shdr, \"HTTP/1.1 %%d %%s\\r\\nContent-Type: %%s\\r\\nContent-Length: %%zu\\r\\nConnection: close\\r\\n\\r\\n\", st, sub_http_reason(st), ctype, bl);\n");
        sb_append(sb, "    if (hl < 0) return -1;\n");
        sb_append(sb, "    if ((size_t)hl >= sizeof shdr) { hdr = (char*)malloc((size_t)hl + 1); if (!hdr) return -1; snprintf(hdr, (size_t)hl + 1, \"HTTP/1.1 %%d %%s\\r\\nContent-Type: %%s\\r\\nContent-Length: %%zu\\r\\nConnection: close\\r\\n\\r\\n\", st, sub_http_reason(st), ctype, bl); }\n");
        sb_append(sb, "    long long w1 = sub_tcp_write_n(fd, hdr, (size_t)hl); if (hdr != shdr) free(hdr); if (w1 < 0) return -1;\n");
        sb_append(sb, "    long long w2 = bl > 0 ? sub_tcp_write_n(fd, body, bl) : 0; if (w2 < 0) return -1;\n    return w1 + w2;\n}\n");
        sb_append(sb, "static long long sub_http_respond(int fd, int st, SubObject* hdrs, const char* body) {\n");
        sb_append(sb, "    if (fd < 0) return -1; if (!body) body = \"\"; size_t bl = strlen(body);\n");
        sb_append(sb, "    size_t cap = 1024, len = 0; char* hdr = (char*)malloc(cap); if (!hdr) return -1;\n");
        sb_append(sb, "    len = (size_t)snprintf(hdr, cap, \"HTTP/1.1 %%d %%s\\r\\n\", st, sub_http_reason(st));\n");
        sb_append(sb, "    int has_cl = 0, has_conn = 0;\n");
        sb_append(sb, "    if (hdrs) { for (long long i = 0; i < hdrs->count; i++) {\n");
        sb_append(sb, "        const char* k = hdrs->slots[i].key; if (!k) continue;\n");
        sb_append(sb, "        if (strcasecmp(k, \"Content-Length\") == 0) has_cl = 1;\n");
        sb_append(sb, "        if (strcasecmp(k, \"Connection\") == 0) has_conn = 1;\n");
        sb_append(sb, "        char* vs = sub_val_format(hdrs->slots[i].kind, hdrs->slots[i].val);\n");
        sb_append(sb, "        size_t need = strlen(k) + strlen(vs) + 8;\n");
        sb_append(sb, "        while (len + need + 128 > cap) { cap *= 2; hdr = (char*)realloc(hdr, cap); }\n");
        sb_append(sb, "        len += (size_t)snprintf(hdr + len, cap - len, \"%%s: %%s\\r\\n\", k, vs); free(vs);\n");
        sb_append(sb, "    } }\n");
        sb_append(sb, "    if (len + 128 > cap) { cap += 256; hdr = (char*)realloc(hdr, cap); }\n");
        sb_append(sb, "    if (!has_cl) len += (size_t)snprintf(hdr + len, cap - len, \"Content-Length: %%zu\\r\\n\", bl);\n");
        sb_append(sb, "    if (!has_conn) len += (size_t)snprintf(hdr + len, cap - len, \"Connection: close\\r\\n\");\n");
        sb_append(sb, "    len += (size_t)snprintf(hdr + len, cap - len, \"\\r\\n\");\n");
        sb_append(sb, "    long long w1 = sub_tcp_write_n(fd, hdr, len); free(hdr); if (w1 < 0) return -1;\n");
        sb_append(sb, "    long long w2 = bl > 0 ? sub_tcp_write_n(fd, body, bl) : 0; if (w2 < 0) return -1;\n    return w1 + w2;\n}\n\n");
    }

    if (uses_tls || uses_db) {
        sb_append(sb, "static char g_tls_err[512] = \"\";\n");
        sb_append(sb, "static void sub_tls_set_err(const char* m) { snprintf(g_tls_err, sizeof g_tls_err, \"%%s\", m ? m : \"\"); }\n");
        sb_append(sb, "static size_t sub_tls_san(const char* s, char* d, size_t cap) {\n");
        sb_append(sb, "    if (!d || cap == 0) return 0; if (!s) { d[0] = 0; return 0; }\n");
        sb_append(sb, "    size_t j = 0; for (size_t i = 0; s[i] && j + 1 < cap; i++) {\n");
        sb_append(sb, "        unsigned char c = (unsigned char)s[i]; if (c == '\\r' || c == '\\n' || (c < 0x20 && c != '\\t') || c == 0x7f) continue; d[j++] = (char)c;\n");
        sb_append(sb, "    } d[j] = 0; return j;\n}\n");
        sb_append(sb, "static const char* sub_https_reason(int st) {\n");
        sb_append(sb, "    switch (st) { case 200: return \"OK\"; case 201: return \"Created\"; case 204: return \"No Content\";\n");
        sb_append(sb, "    case 301: return \"Moved Permanently\"; case 302: return \"Found\"; case 400: return \"Bad Request\";\n");
        sb_append(sb, "    case 401: return \"Unauthorized\"; case 403: return \"Forbidden\"; case 404: return \"Not Found\";\n");
        sb_append(sb, "    case 405: return \"Method Not Allowed\"; case 500: return \"Internal Server Error\";\n");
        sb_append(sb, "    default: return (st >= 200 && st < 300) ? \"OK\" : \"Error\"; }\n}\n");
        sb_append(sb, "#ifndef _WIN32\n");
        if (!uses_tcp && !uses_net) {
            sb_append(sb, "#include <sys/types.h>\n#include <sys/socket.h>\n#include <netinet/in.h>\n#include <netdb.h>\n#include <arpa/inet.h>\n");
            if (!uses_sys && !uses_exec) sb_append(sb, "extern int close(int);\n");
        }
        sb_append(sb, "#include <sys/time.h>\n#include <signal.h>\n#include <dlfcn.h>\n");
        sb_append(sb, "static void* sub_tls_dlopen(const char* p) { return dlopen(p, RTLD_NOW|RTLD_LOCAL); }\n");
        sb_append(sb, "static void* sub_tls_dlsym(void* h, const char* s) { return dlsym(h, s); }\n");
        sb_append(sb, "#else\n");
        sb_append(sb, "static void* sub_tls_dlopen(const char* p) { return (void*)LoadLibraryA(p); }\n");
        sb_append(sb, "static void* sub_tls_dlsym(void* h, const char* s) { return (void*)(uintptr_t)GetProcAddress((HMODULE)h, s); }\n");
        sb_append(sb, "#endif\n");
        sb_append(sb, "typedef struct { int loaded, tried; void *hs, *hc; char ver[128];\n");
        sb_append(sb, "    const void*(*srv_m)(void); const void*(*cli_m)(void); void*(*ctx_new)(const void*); void(*ctx_free)(void*);\n");
        sb_append(sb, "    int(*use_chain)(void*,const char*); int(*use_key)(void*,const char*,int); int(*chk_key)(void*);\n");
        sb_append(sb, "    int(*def_ca)(void*); int(*load_ca)(void*,const char*,const char*); void(*set_ver)(void*,int,void*);\n");
        sb_append(sb, "    long(*ctx_ctrl)(void*,int,long,void*); void*(*ssl_new)(void*); void(*ssl_free)(void*); int(*set_fd)(void*,int);\n");
        sb_append(sb, "    int(*ssl_acc)(void*); int(*ssl_con)(void*); int(*ssl_rd)(void*,void*,int); int(*ssl_wr)(void*,const void*,int);\n");
        sb_append(sb, "    int(*ssl_sd)(void*); int(*ssl_err)(const void*,int); long(*ssl_ctrl)(void*,int,long,void*);\n");
        sb_append(sb, "    const char*(*ssl_ver)(const void*); const void*(*cur_ciph)(const void*); const char*(*ciph_name)(const void*);\n");
        sb_append(sb, "    long(*ver_res)(const void*); void*(*get_param)(void*); int(*set1_host)(void*,const char*);\n");
        sb_append(sb, "    unsigned long(*err_get)(void); void(*err_str)(unsigned long,char*,size_t);\n");
        sb_append(sb, "    int(*vp_host)(void*,const char*,size_t); int(*vp_ip)(void*,const char*); const char*(*ossl_ver)(int);\n");
        sb_append(sb, "} SubOssl; static SubOssl g_ssl;\n");
        sb_append(sb, "typedef struct { int kind, fd, owns; void *ctx, *ssl; } SubTlsSlot; static SubTlsSlot g_tls[1024];\n");
        sb_append(sb, "static void sub_tls_ossl_err(const char* p) {\n");
        sb_append(sb, "    unsigned long e = g_ssl.err_get ? g_ssl.err_get() : 0;\n");
        sb_append(sb, "    if (e && g_ssl.err_str) { char b[256]=\"\"; g_ssl.err_str(e,b,sizeof b); snprintf(g_tls_err,sizeof g_tls_err,\"%%s: %%s\",p,b); }\n");
        sb_append(sb, "    else sub_tls_set_err(p); if (g_ssl.err_get) while (g_ssl.err_get()) {}\n}\n");
        sb_append(sb, "static int sub_tls_load(void) {\n");
        sb_append(sb, "    if (g_ssl.loaded) return 1; if (g_ssl.tried) return 0; g_ssl.tried = 1;\n");
        sb_append(sb, "#ifdef _WIN32\n");
        sb_append(sb, "    static const char* sn[] = { \"libssl-4-x64.dll\",\"libssl-4.dll\",\"libssl-3-x64.dll\",\"libssl-3.dll\",\"libssl-3-arm64.dll\",\"libssl-1_1-x64.dll\",\"libssl-1_1.dll\",NULL };\n");
        sb_append(sb, "    static const char* cn[] = { \"libcrypto-4-x64.dll\",\"libcrypto-4.dll\",\"libcrypto-3-x64.dll\",\"libcrypto-3.dll\",\"libcrypto-3-arm64.dll\",\"libcrypto-1_1-x64.dll\",\"libcrypto-1_1.dll\",NULL };\n");
        sb_append(sb, "#elif defined(__APPLE__)\n");
        sb_append(sb, "    static const char* sn[] = { \"libssl.3.dylib\",\"/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib\",\"/usr/local/opt/openssl@3/lib/libssl.3.dylib\",\"libssl.1.1.dylib\",\"libssl.dylib\",NULL };\n");
        sb_append(sb, "    static const char* cn[] = { \"libcrypto.3.dylib\",\"/opt/homebrew/opt/openssl@3/lib/libcrypto.3.dylib\",\"/usr/local/opt/openssl@3/lib/libcrypto.3.dylib\",\"libcrypto.1.1.dylib\",\"libcrypto.dylib\",NULL };\n");
        sb_append(sb, "#else\n");
        sb_append(sb, "    static const char* sn[] = { \"libssl.so.3\",\"libssl.so.30\",\"libssl.so.111\",\"libssl.so.1.1\",\"libssl.so\",\"/usr/local/lib/libssl.so.3\",\"/usr/local/lib/libssl.so\",\"/usr/pkg/lib/libssl.so\",NULL };\n");
        sb_append(sb, "    static const char* cn[] = { \"libcrypto.so.3\",\"libcrypto.so.30\",\"libcrypto.so.111\",\"libcrypto.so.1.1\",\"libcrypto.so\",\"/usr/local/lib/libcrypto.so.3\",\"/usr/local/lib/libcrypto.so\",\"/usr/pkg/lib/libcrypto.so\",NULL };\n");
        sb_append(sb, "#endif\n");
        sb_append(sb, "    for (int i=0; cn[i] && !g_ssl.hc; i++) g_ssl.hc = sub_tls_dlopen(cn[i]);\n");
        sb_append(sb, "    for (int i=0; sn[i] && !g_ssl.hs; i++) g_ssl.hs = sub_tls_dlopen(sn[i]);\n");
        sb_append(sb, "    if (!g_ssl.hs) { sub_tls_set_err(\"libssl not found\"); return 0; } if (!g_ssl.hc) g_ssl.hc = g_ssl.hs;\n");
        sb_append(sb, "#define SL(f,s) do{ void*_p=sub_tls_dlsym(g_ssl.hs,s); memcpy(&g_ssl.f,&_p,sizeof _p); }while(0)\n");
        sb_append(sb, "#define SC(f,s) do{ void*_p=sub_tls_dlsym(g_ssl.hc,s); if(!_p)_p=sub_tls_dlsym(g_ssl.hs,s); memcpy(&g_ssl.f,&_p,sizeof _p); }while(0)\n");
        sb_append(sb, "    SL(srv_m,\"TLS_server_method\"); SL(cli_m,\"TLS_client_method\"); SL(ctx_new,\"SSL_CTX_new\"); SL(ctx_free,\"SSL_CTX_free\");\n");
        sb_append(sb, "    SL(use_chain,\"SSL_CTX_use_certificate_chain_file\"); SL(use_key,\"SSL_CTX_use_PrivateKey_file\"); SL(chk_key,\"SSL_CTX_check_private_key\");\n");
        sb_append(sb, "    SL(def_ca,\"SSL_CTX_set_default_verify_paths\"); SL(load_ca,\"SSL_CTX_load_verify_locations\"); SL(set_ver,\"SSL_CTX_set_verify\"); SL(ctx_ctrl,\"SSL_CTX_ctrl\");\n");
        sb_append(sb, "    SL(ssl_new,\"SSL_new\"); SL(ssl_free,\"SSL_free\"); SL(set_fd,\"SSL_set_fd\"); SL(ssl_acc,\"SSL_accept\"); SL(ssl_con,\"SSL_connect\");\n");
        sb_append(sb, "    SL(ssl_rd,\"SSL_read\"); SL(ssl_wr,\"SSL_write\"); SL(ssl_sd,\"SSL_shutdown\"); SL(ssl_err,\"SSL_get_error\"); SL(ssl_ctrl,\"SSL_ctrl\");\n");
        sb_append(sb, "    SL(ssl_ver,\"SSL_get_version\"); SL(cur_ciph,\"SSL_get_current_cipher\"); SL(ciph_name,\"SSL_CIPHER_get_name\");\n");
        sb_append(sb, "    SL(ver_res,\"SSL_get_verify_result\"); SL(get_param,\"SSL_get0_param\"); SL(set1_host,\"SSL_set1_host\");\n");
        sb_append(sb, "    SC(err_get,\"ERR_get_error\"); SC(err_str,\"ERR_error_string_n\"); SC(vp_host,\"X509_VERIFY_PARAM_set1_host\"); SC(vp_ip,\"X509_VERIFY_PARAM_set1_ip_asc\"); SC(ossl_ver,\"OpenSSL_version\");\n");
        sb_append(sb, "#undef SL\n#undef SC\n");
        sb_append(sb, "    if (!g_ssl.srv_m||!g_ssl.cli_m||!g_ssl.ctx_new||!g_ssl.ssl_new||!g_ssl.ssl_acc||!g_ssl.ssl_con||!g_ssl.ssl_rd||!g_ssl.ssl_wr) return 0;\n");
        sb_append(sb, "    if (g_ssl.ossl_ver) { const char* v = g_ssl.ossl_ver(0); if (v) snprintf(g_ssl.ver, sizeof g_ssl.ver, \"%%s\", v); }\n");
        sb_append(sb, "    if (!g_ssl.ver[0]) snprintf(g_ssl.ver, sizeof g_ssl.ver, \"OpenSSL\"); g_ssl.loaded = 1; return 1;\n}\n");
        sb_append(sb, "static void sub_tls_load_default_cas(void* ctx) {\n");
        sb_append(sb, "    if (g_ssl.def_ca) g_ssl.def_ca(ctx);\n");
        sb_append(sb, "    if (!g_ssl.load_ca) return;\n");
        sb_append(sb, "    const char* env_ca = getenv(\"SSL_CERT_FILE\"); if (!env_ca || !*env_ca) env_ca = getenv(\"CURL_CA_BUNDLE\");\n");
        sb_append(sb, "    if (env_ca && *env_ca && g_ssl.load_ca(ctx, env_ca, NULL) == 1) return;\n");
        sb_append(sb, "#ifdef _WIN32\n");
        sb_append(sb, "    static const char* cas[] = { \"C:\\\\msys64\\\\mingw64\\\\etc\\\\ssl\\\\cert.pem\",\"C:\\\\msys64\\\\mingw64\\\\etc\\\\ssl\\\\certs\\\\ca-bundle.crt\",\"C:\\\\msys64\\\\ucrt64\\\\etc\\\\ssl\\\\cert.pem\",\"C:\\\\Program Files\\\\Git\\\\mingw64\\\\ssl\\\\certs\\\\ca-bundle.crt\",NULL };\n");
        sb_append(sb, "#else\n");
        sb_append(sb, "    static const char* cas[] = { \"/etc/ssl/cert.pem\",\"/usr/local/share/certs/ca-root-nss.crt\",\"/etc/openssl/certs/ca-certificates.crt\",\"/etc/ssl/certs/ca-certificates.crt\",\"/etc/pki/tls/certs/ca-bundle.crt\",NULL };\n");
        sb_append(sb, "#endif\n");
        sb_append(sb, "    for (int i=0; cas[i]; i++) { FILE* f = fopen(cas[i], \"rb\"); if (f) { fclose(f); if (g_ssl.load_ca(ctx, cas[i], NULL) == 1) return; } }\n}\n");
        sb_append(sb, "static int sub_tls_available(void) { return sub_tls_load(); }\n");
        sb_append(sb, "static const char* sub_tls_version(void) { return sub_tls_load() ? g_ssl.ver : \"\"; }\n");
        sb_append(sb, "static const char* sub_tls_last_error(void) { return g_tls_err; }\n");
        sb_append(sb, "static int sub_tls_resv(const char* h, int p, struct sockaddr_in* o, int any) {\n");
        sb_append(sb, "    memset(o,0,sizeof *o); o->sin_family=AF_INET; o->sin_port=htons((uint16_t)p);\n");
        sb_append(sb, "    if (!h||!h[0]||(any && strcmp(h,\"0.0.0.0\")==0)) { o->sin_addr.s_addr=htonl(INADDR_ANY); return 0; }\n");
        sb_append(sb, "    if (inet_pton(AF_INET,h,&o->sin_addr)==1) return 0;\n");
        sb_append(sb, "    struct addrinfo hi,*re=NULL; memset(&hi,0,sizeof hi); hi.ai_family=AF_INET; hi.ai_socktype=SOCK_STREAM;\n");
        sb_append(sb, "    if (getaddrinfo(h,NULL,&hi,&re)!=0||!re) return -1; o->sin_addr=((struct sockaddr_in*)re->ai_addr)->sin_addr; freeaddrinfo(re); return 0;\n}\n");
        sb_append(sb, "static int sub_tls_slot(void) { for (int i=1;i<1024;i++) if (!g_tls[i].kind) return i; return -1; }\n");
        sb_append(sb, "#ifndef _WIN32\nstatic void sub_tls_sigp(void) { static int d=0; if(!d){d=1; signal(SIGPIPE,SIG_IGN);} }\n");
        sb_append(sb, "static void sub_tls_tmo(int fd) { struct timeval tv={30,0}; setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof tv); setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof tv); }\n");
        sb_append(sb, "#else\nstatic void sub_tls_sigp(void) {}\n");
        sb_append(sb, "static void sub_tls_tmo(int fd) { DWORD ms=30000; setsockopt((SOCKET)(intptr_t)fd,SOL_SOCKET,SO_RCVTIMEO,(const char*)&ms,sizeof ms); setsockopt((SOCKET)(intptr_t)fd,SOL_SOCKET,SO_SNDTIMEO,(const char*)&ms,sizeof ms); }\n#endif\n");
        sb_append(sb, "static long long sub_tls_listen(const char* h, int p, const char* cert, const char* key, const char* ca) {\n");
        sb_append(sb, "    if (!sub_wsa_init()||!sub_tls_load()||p<0||p>65535||!cert||!*cert||!key||!*key) return -1; sub_tls_sigp();\n");
        sb_append(sb, "    int id=sub_tls_slot(); if (id<0) return -1; void* ctx=g_ssl.ctx_new(g_ssl.srv_m()); if (!ctx) return -1;\n");
        sb_append(sb, "    if (g_ssl.ctx_ctrl) g_ssl.ctx_ctrl(ctx,123,0x0303,NULL);\n");
        sb_append(sb, "    if (g_ssl.use_chain(ctx,cert)!=1||g_ssl.use_key(ctx,key,1)!=1||g_ssl.chk_key(ctx)!=1) { sub_tls_ossl_err(\"tls_listen cert/key\"); g_ssl.ctx_free(ctx); return -1; }\n");
        sb_append(sb, "    if (ca&&*ca) { if (!g_ssl.load_ca||g_ssl.load_ca(ctx,ca,NULL)!=1) { sub_tls_ossl_err(\"tls_listen ca\"); g_ssl.ctx_free(ctx); return -1; } if (g_ssl.set_ver) g_ssl.set_ver(ctx,3,NULL); }\n");
        sb_append(sb, "    struct sockaddr_in sa; if (sub_tls_resv(h,p,&sa,1)!=0) { g_ssl.ctx_free(ctx); return -1; }\n");
        sb_append(sb, "#ifdef _WIN32\n    SOCKET _s=socket(AF_INET,SOCK_STREAM,0); if (_s==INVALID_SOCKET){ g_ssl.ctx_free(ctx); return -1; } int fd=(int)(intptr_t)_s;\n");
        sb_append(sb, "#else\n    int fd=socket(AF_INET,SOCK_STREAM,0); if (fd<0) { g_ssl.ctx_free(ctx); return -1; }\n#endif\n");
        sb_append(sb, "#ifdef _WIN32\n#ifdef SO_EXCLUSIVEADDRUSE\n    { int y=1; setsockopt(SUB_SOCK(fd),SOL_SOCKET,SO_EXCLUSIVEADDRUSE,(const char*)&y,(int)sizeof y); }\n#endif\n");
        sb_append(sb, "#else\n    { int y=1; setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,(const char*)&y,sizeof y); }\n#endif\n");
        sb_append(sb, "    if (bind(SUB_SOCK(fd),(struct sockaddr*)&sa,(int)sizeof sa)!=0||listen(SUB_SOCK(fd),128)!=0) { sub_sock_close(fd); g_ssl.ctx_free(ctx); return -1; }\n");
        sb_append(sb, "    g_tls[id]=(SubTlsSlot){1,fd,1,ctx,NULL}; return id;\n}\n");
        sb_append(sb, "static long long sub_tls_accept(int sid) {\n");
        sb_append(sb, "    if (!sub_tls_load()||sid<1||sid>=1024||g_tls[sid].kind!=1) return -1;\n");
        sb_append(sb, "#ifdef _WIN32\n    SOCKET _c=accept(SUB_SOCK(g_tls[sid].fd),NULL,NULL); if (_c==INVALID_SOCKET) return -1; int cfd=(int)(intptr_t)_c;\n");
        sb_append(sb, "#else\n    int cfd; for(;;){ cfd=accept(g_tls[sid].fd,NULL,NULL); if(cfd>=0)break; if(errno==EINTR)continue; return -1; }\n#endif\n");
        sb_append(sb, "    sub_tls_tmo(cfd); int id=sub_tls_slot(); if (id<0){ sub_sock_close(cfd); return -1; }\n");
        sb_append(sb, "    void* s=g_ssl.ssl_new(g_tls[sid].ctx); if(!s||g_ssl.set_fd(s,cfd)!=1||g_ssl.ssl_acc(s)!=1){ sub_tls_ossl_err(\"tls_accept\"); if(s)g_ssl.ssl_free(s); sub_sock_close(cfd); return -1; }\n");
        sb_append(sb, "    g_tls[id]=(SubTlsSlot){2,cfd,0,g_tls[sid].ctx,s}; return id;\n}\n");
        sb_append(sb, "static long long sub_tls_wrap_fd(int fd, const char* h, int ver, const char* ca) {\n");
        sb_append(sb, "    if (!sub_tls_load()||fd<0) return -1; sub_tls_sigp(); int id=sub_tls_slot(); if (id<0) return -1;\n");
        sb_append(sb, "    void* ctx=g_ssl.ctx_new(g_ssl.cli_m()); if(!ctx) return -1;\n");
        sb_append(sb, "    if (g_ssl.ctx_ctrl) g_ssl.ctx_ctrl(ctx,123,0x0303,NULL);\n");
        sb_append(sb, "    if (ver) { if (ca&&*ca) { if(!g_ssl.load_ca||g_ssl.load_ca(ctx,ca,NULL)!=1){ g_ssl.ctx_free(ctx); return -1; } } else sub_tls_load_default_cas(ctx); if(g_ssl.set_ver) g_ssl.set_ver(ctx,1,NULL); }\n");
        sb_append(sb, "    else if (g_ssl.set_ver) g_ssl.set_ver(ctx,0,NULL);\n");
        sb_append(sb, "    void* s=g_ssl.ssl_new(ctx); if(!s){ g_ssl.ctx_free(ctx); return -1; }\n");
        sb_append(sb, "    struct in_addr a4; struct in6_addr a6; int is_ip=(!h||!*h)?1:(inet_pton(AF_INET,h,&a4)==1||inet_pton(AF_INET6,h,&a6)==1);\n");
        sb_append(sb, "    if (h && *h && !is_ip && g_ssl.ssl_ctrl) g_ssl.ssl_ctrl(s,55,0,(void*)h);\n");
        sb_append(sb, "    if (ver && h && *h) { if(is_ip && g_ssl.get_param && g_ssl.vp_ip) { void* pm=g_ssl.get_param(s); if(pm) g_ssl.vp_ip(pm,h); }\n");
        sb_append(sb, "               else if(!is_ip && g_ssl.set1_host) g_ssl.set1_host(s,h); }\n");
        sb_append(sb, "    if (g_ssl.set_fd(s,fd)!=1||g_ssl.ssl_con(s)!=1||(ver && g_ssl.ver_res && g_ssl.ver_res(s)!=0)) { sub_tls_ossl_err(\"tls_connect\"); g_ssl.ssl_free(s); g_ssl.ctx_free(ctx); return -1; }\n");
        sb_append(sb, "    g_tls[id]=(SubTlsSlot){2,fd,1,ctx,s}; return id;\n}\n");
        sb_append(sb, "static long long sub_tls_connect(const char* h, int p, int ver, const char* ca) {\n");
        sb_append(sb, "    if (!sub_wsa_init()||!sub_tls_load()||!h||!*h||p<=0||p>65535) return -1; sub_tls_sigp();\n");
        sb_append(sb, "    struct sockaddr_in sa; if (sub_tls_resv(h,p,&sa,0)!=0) return -1;\n");
        sb_append(sb, "#ifdef _WIN32\n    SOCKET _s=socket(AF_INET,SOCK_STREAM,0); if (_s==INVALID_SOCKET) return -1; int fd=(int)(intptr_t)_s;\n");
        sb_append(sb, "#else\n    int fd=socket(AF_INET,SOCK_STREAM,0); if (fd<0) return -1;\n#endif\n    sub_tls_tmo(fd);\n");
        sb_append(sb, "    for(;;){ if(connect(SUB_SOCK(fd),(struct sockaddr*)&sa,(int)sizeof sa)==0)break; if(sub_sock_intr())continue; sub_sock_close(fd); return -1; }\n");
        sb_append(sb, "    long long id=sub_tls_wrap_fd(fd,h,ver,ca); if(id<1){ sub_sock_close(fd); return -1; } return id;\n}\n");
        sb_append(sb, "static long long sub_tls_read_raw(int id, char* b, size_t m) {\n");
        sb_append(sb, "    if (id<1||id>=1024||g_tls[id].kind!=2||!g_tls[id].ssl||!b||!m) return -1;\n");
        sb_append(sb, "    int tr=(m>0x7fffffffULL)?0x7fffffff:(int)m;\n");
        sb_append(sb, "    for(;;){ int n=g_ssl.ssl_rd(g_tls[id].ssl,b,tr); if(n>0)return n; int e=g_ssl.ssl_err?g_ssl.ssl_err(g_tls[id].ssl,n):5; if(e==2||e==3||(e==5&&sub_sock_intr()))continue; if(e==6||n==0)return 0; return -1; }\n}\n");
        sb_append(sb, "static char* sub_tls_read_str(int id, long long m) {\n");
        sb_append(sb, "    if (m<=0) return sub_strdup(\"\"); if (m>16*1024*1024) m=16*1024*1024;\n");
        sb_append(sb, "    char* b=(char*)malloc((size_t)m+1); if(!b) return sub_strdup(\"\");\n");
        sb_append(sb, "    long long n=sub_tls_read_raw(id,b,(size_t)m); if(n<=0){ free(b); return sub_strdup(\"\"); } b[n]=0; return b;\n}\n");
        sb_append(sb, "static long long sub_tls_write_raw(int id, const char* d, size_t l) {\n");
        sb_append(sb, "    if (id<1||id>=1024||g_tls[id].kind!=2||!g_tls[id].ssl) return -1; if(!d||!l)return 0; sub_tls_sigp(); size_t s=0;\n");
        sb_append(sb, "    while(s<l){ int ch=(l-s>16384)?16384:(int)(l-s); int n=g_ssl.ssl_wr(g_tls[id].ssl,d+s,ch); if(n>0){s+=(size_t)n;continue;} int e=g_ssl.ssl_err?g_ssl.ssl_err(g_tls[id].ssl,n):5; if(e==2||e==3||(e==5&&sub_sock_intr()))continue; return -1; }\n    return (long long)s;\n}\n");
        sb_append(sb, "static long long sub_tls_write_str(int id, const char* d) { return sub_tls_write_raw(id, d, d ? strlen(d) : 0); }\n");
        sb_append(sb, "static int sub_tls_close(int id) {\n");
        sb_append(sb, "    if (id<1||id>=1024||!g_tls[id].kind) return 0;\n");
        sb_append(sb, "    if (g_tls[id].ssl){ g_ssl.ssl_sd(g_tls[id].ssl); g_ssl.ssl_free(g_tls[id].ssl); }\n");
        sb_append(sb, "    if (g_tls[id].owns && g_tls[id].ctx) g_ssl.ctx_free(g_tls[id].ctx);\n");
        sb_append(sb, "    if (g_tls[id].fd>=0) sub_sock_close(g_tls[id].fd); memset(&g_tls[id],0,sizeof g_tls[id]); return 1;\n}\n");
        sb_append(sb, "static int sub_tls_port(int id) {\n");
        sb_append(sb, "    if (id<1||id>=1024||!g_tls[id].kind) return -1; struct sockaddr_in sa; socklen_t al=sizeof sa;\n");
        sb_append(sb, "    return getsockname(SUB_SOCK(g_tls[id].fd),(struct sockaddr*)&sa,&al)==0 ? (int)ntohs(sa.sin_port) : -1;\n}\n");
        sb_append(sb, "static char* sub_tls_peer_str(int id) {\n");
        sb_append(sb, "    if (id<1||id>=1024||!g_tls[id].kind) return sub_strdup(\"\"); struct sockaddr_in sa; socklen_t al=sizeof sa;\n");
        sb_append(sb, "    if (getpeername(SUB_SOCK(g_tls[id].fd),(struct sockaddr*)&sa,&al)!=0) return sub_strdup(\"\");\n");
        sb_append(sb, "    char ip[64]=\"\", out[96]; if(!inet_ntop(AF_INET,&sa.sin_addr,ip,sizeof ip)) return sub_strdup(\"\");\n");
        sb_append(sb, "    snprintf(out,sizeof out,\"%%s:%%d\",ip,(int)ntohs(sa.sin_port)); return sub_strdup(out);\n}\n");
        sb_append(sb, "static SubObject* sub_tls_info_obj(int id) {\n");
        sb_append(sb, "    SubObject* o = sub_object_new(); const char *p=\"\", *c=\"\";\n");
        sb_append(sb, "    if (id>=1&&id<1024&&g_tls[id].kind==2&&g_tls[id].ssl) {\n");
        sb_append(sb, "        if (g_ssl.ssl_ver) { const char* t=g_ssl.ssl_ver(g_tls[id].ssl); if(t) p=t; }\n");
        sb_append(sb, "        if (g_ssl.cur_ciph && g_ssl.ciph_name) { const void* ci=g_ssl.cur_ciph(g_tls[id].ssl); if(ci){ const char* t=g_ssl.ciph_name(ci); if(t) c=t; } }\n");
        sb_append(sb, "    }\n");
        sb_append(sb, "    sub_obj_set(o,\"protocol\",GEN_VK_STRING,(long long)(intptr_t)sub_strdup(p));\n");
        sb_append(sb, "    sub_obj_set(o,\"cipher\",GEN_VK_STRING,(long long)(intptr_t)sub_strdup(c));\n");
        sb_append(sb, "    sub_obj_set(o,\"peer\",GEN_VK_STRING,(long long)(intptr_t)sub_tls_peer_str(id));\n    return o;\n}\n");
        sb_append(sb, "static SubObject* sub_https_read_request(int id) {\n");
        sb_append(sb, "    if (id<1) return NULL; size_t cap=8192, len=0; char* buf=(char*)malloc(cap+1); if(!buf)return NULL;\n");
        sb_append(sb, "    size_t he=0, sep=0; int found=0;\n");
        sb_append(sb, "    while (!found) {\n");
        sb_append(sb, "        if (len+2048>cap){ if(cap>=65536){free(buf);return NULL;} cap*=2; char* nb=(char*)realloc(buf,cap+1); if(!nb){free(buf);return NULL;} buf=nb; }\n");
        sb_append(sb, "        long long n=sub_tls_read_raw(id,buf+len,cap-len); if(n<=0)break; len+=(size_t)n; buf[len]=0;\n");
        sb_append(sb, "        char* p=strstr(buf,\"\\r\\n\\r\\n\"); if(p){he=(size_t)(p-buf);sep=4;found=1;}\n");
        sb_append(sb, "        else { char* p2=strstr(buf,\"\\n\\n\"); if(p2){he=(size_t)(p2-buf);sep=2;found=1;} }\n");
        sb_append(sb, "    }\n    if (!found||!len){free(buf);return NULL;}\n");
        sb_append(sb, "    size_t bo=he+sep; buf[he]=0;\n");
        sb_append(sb, "    char* le=strchr(buf,'\\n'); char* hs=le?(le+1):(buf+he); if(le){if(le>buf&&le[-1]=='\\r')le[-1]=0;*le=0;}\n");
        sb_append(sb, "    char* sp1=strchr(buf,' '); if(!sp1){free(buf);return NULL;} *sp1=0;\n");
        sb_append(sb, "    const char* m=buf; char* tgt=sp1+1; while(*tgt==' ')tgt++;\n");
        sb_append(sb, "    char* sp2=strchr(tgt,' '); const char* ver=\"HTTP/1.1\"; if(sp2){*sp2=0; ver=sp2+1; while(*ver==' ')ver++;}\n");
        sb_append(sb, "    char* rp=sub_strdup(tgt); char* qm=strchr(tgt,'?'); const char* q=\"\"; if(qm){*qm=0; q=qm+1;}\n");
        sb_append(sb, "    SubObject* hdrs=sub_object_new(); long long clen=0; int scl=0; char* cur=hs;\n");
        sb_append(sb, "    while (cur<buf+he&&*cur) {\n");
        sb_append(sb, "        char* nl=strchr(cur,'\\n'); char* nc=nl?(nl+1):(buf+he); if(nl){if(nl>cur&&nl[-1]=='\\r')nl[-1]=0;*nl=0;}\n");
        sb_append(sb, "        char* col=strchr(cur,':');\n");
        sb_append(sb, "        if (col) {\n");
        sb_append(sb, "            *col=0; char* k=cur; while(*k==' '||*k=='\\t')k++; size_t kl=strlen(k); while(kl>0&&(k[kl-1]==' '||k[kl-1]=='\\t'))k[--kl]=0;\n");
        sb_append(sb, "            for(size_t i=0;i<kl;i++) k[i]=(char)tolower((unsigned char)k[i]);\n");
        sb_append(sb, "            char* v=col+1; while(*v==' '||*v=='\\t')v++; size_t vl=strlen(v); while(vl>0&&(v[vl-1]==' '||v[vl-1]=='\\t'||v[vl-1]=='\\r'))v[--vl]=0;\n");
        sb_append(sb, "            if (strcmp(k,\"content-length\")==0) { char* ep=NULL; long long pcl=strtoll(v,&ep,10); if(!ep||*ep||pcl<0||pcl>16*1024*1024||(scl&&pcl!=clen)){free(rp);free(buf);return NULL;} scl=1; clen=pcl; }\n");
        sb_append(sb, "            sub_obj_set(hdrs,k,GEN_VK_STRING,(long long)(intptr_t)sub_strdup(v));\n");
        sb_append(sb, "        }\n        if(!nl)break; cur=nc;\n    }\n");
        sb_append(sb, "    char* ms=sub_strdup(m); char* ps=sub_strdup(tgt); char* qs=sub_strdup(q); char* vs=sub_strdup(ver);\n");
        sb_append(sb, "    size_t need=bo+(size_t)clen; if(need>cap){char* nb=(char*)realloc(buf,need+1); if(!nb){free(ms);free(ps);free(qs);free(vs);free(rp);free(buf);return NULL;} buf=nb; cap=need;}\n");
        sb_append(sb, "    while(len<need){ long long n=sub_tls_read_raw(id,buf+len,need-len); if(n<=0)break; len+=(size_t)n; }\n");
        sb_append(sb, "    size_t hb=(len>bo)?(len-bo):0; if(hb>(size_t)clen)hb=(size_t)clen;\n");
        sb_append(sb, "    char* body=(char*)malloc(hb+1); if(hb>0)memcpy(body,buf+bo,hb); body[hb]=0;\n");
        sb_append(sb, "    const char *pr=\"\", *ci=\"\";\n");
        sb_append(sb, "    if (id>=1&&id<1024&&g_tls[id].ssl){ if(g_ssl.ssl_ver){const char* t=g_ssl.ssl_ver(g_tls[id].ssl); if(t)pr=t;} if(g_ssl.cur_ciph&&g_ssl.ciph_name){const void* x=g_ssl.cur_ciph(g_tls[id].ssl); if(x){const char* t=g_ssl.ciph_name(x); if(t)ci=t;}} }\n");
        sb_append(sb, "    SubObject* req=sub_object_new();\n");
        sb_append(sb, "    sub_obj_set(req,\"method\",GEN_VK_STRING,(long long)(intptr_t)ms);\n");
        sb_append(sb, "    sub_obj_set(req,\"path\",GEN_VK_STRING,(long long)(intptr_t)ps);\n");
        sb_append(sb, "    sub_obj_set(req,\"raw_path\",GEN_VK_STRING,(long long)(intptr_t)rp);\n");
        sb_append(sb, "    sub_obj_set(req,\"query\",GEN_VK_STRING,(long long)(intptr_t)qs);\n");
        sb_append(sb, "    sub_obj_set(req,\"version\",GEN_VK_STRING,(long long)(intptr_t)vs);\n");
        sb_append(sb, "    sub_obj_set(req,\"headers\",GEN_VK_OBJECT,(long long)(intptr_t)hdrs);\n");
        sb_append(sb, "    sub_obj_set(req,\"body\",GEN_VK_STRING,(long long)(intptr_t)body);\n");
        sb_append(sb, "    sub_obj_set(req,\"tls_protocol\",GEN_VK_STRING,(long long)(intptr_t)sub_strdup(pr));\n");
        sb_append(sb, "    sub_obj_set(req,\"tls_cipher\",GEN_VK_STRING,(long long)(intptr_t)sub_strdup(ci));\n");
        sb_append(sb, "    sub_obj_set(req,\"peer\",GEN_VK_STRING,(long long)(intptr_t)sub_tls_peer_str(id));\n");
        sb_append(sb, "    free(buf); return req;\n}\n");
        sb_append(sb, "static long long sub_https_send_response(int id, int st, const char* ct, const char* body) {\n");
        sb_append(sb, "    if (id<1) return -1; if(!ct||!*ct) ct=\"text/plain; charset=utf-8\"; if(!body) body=\"\";\n");
        sb_append(sb, "    char sct[512]; sub_tls_san(ct,sct,sizeof sct); if(!sct[0]) snprintf(sct,sizeof sct,\"text/plain; charset=utf-8\");\n");
        sb_append(sb, "    size_t bl=strlen(body); char hdr[1024];\n");
        sb_append(sb, "    int hl=snprintf(hdr,sizeof hdr,\"HTTP/1.1 %%d %%s\\r\\nContent-Type: %%s\\r\\nContent-Length: %%zu\\r\\nConnection: close\\r\\n\\r\\n\",st,sub_https_reason(st),sct,bl);\n");
        sb_append(sb, "    if (hl<0||(size_t)hl>=sizeof hdr) return -1;\n");
        sb_append(sb, "    long long w1=sub_tls_write_raw(id,hdr,(size_t)hl); if(w1<0)return -1;\n");
        sb_append(sb, "    long long w2=bl>0?sub_tls_write_raw(id,body,bl):0; return w2<0?-1:w1+w2;\n}\n");
        sb_append(sb, "static long long sub_https_respond(int id, int st, SubObject* hdrs, const char* body) {\n");
        sb_append(sb, "    if (id<1) return -1; if(!body) body=\"\"; size_t bl=strlen(body);\n");
        sb_append(sb, "    size_t cap=1024, len=0; char* hdr=(char*)malloc(cap); if(!hdr)return -1;\n");
        sb_append(sb, "    len=(size_t)snprintf(hdr,cap,\"HTTP/1.1 %%d %%s\\r\\n\",st,sub_https_reason(st));\n");
        sb_append(sb, "    int hcl=0, hco=0;\n");
        sb_append(sb, "    if (hdrs) { for (long long i=0;i<hdrs->count;i++) {\n");
        sb_append(sb, "        const char* k=hdrs->slots[i].key; if(!k||!*k)continue; char sk[256]; sub_tls_san(k,sk,sizeof sk); if(!sk[0]||strchr(sk,':'))continue;\n");
        sb_append(sb, "        if(strcasecmp(sk,\"Content-Length\")==0)hcl=1; if(strcasecmp(sk,\"Connection\")==0)hco=1;\n");
        sb_append(sb, "        char* rv=sub_val_format(hdrs->slots[i].kind,hdrs->slots[i].val); size_t vl=strlen(rv); char* sv=(char*)malloc(vl+1); sub_tls_san(rv,sv,vl+1); free(rv);\n");
        sb_append(sb, "        size_t nd=strlen(sk)+strlen(sv)+8; while(len+nd+128>cap){cap*=2; hdr=(char*)realloc(hdr,cap);}\n");
        sb_append(sb, "        len+=(size_t)snprintf(hdr+len,cap-len,\"%%s: %%s\\r\\n\",sk,sv); free(sv);\n    } }\n");
        sb_append(sb, "    if(len+128>cap){cap+=256; hdr=(char*)realloc(hdr,cap);}\n");
        sb_append(sb, "    if(!hcl) len+=(size_t)snprintf(hdr+len,cap-len,\"Content-Length: %%zu\\r\\n\",bl);\n");
        sb_append(sb, "    if(!hco) len+=(size_t)snprintf(hdr+len,cap-len,\"Connection: close\\r\\n\");\n");
        sb_append(sb, "    len+=(size_t)snprintf(hdr+len,cap-len,\"\\r\\n\");\n");
        sb_append(sb, "    long long w1=sub_tls_write_raw(id,hdr,len); free(hdr); if(w1<0)return -1;\n");
        sb_append(sb, "    long long w2=bl>0?sub_tls_write_raw(id,body,bl):0; return w2<0?-1:w1+w2;\n}\n");
        sb_append(sb, "static int sub_https_parse_url(const char* url, int* is_h, char* host, size_t hc, int* port, char* path, size_t pc) {\n");
        sb_append(sb, "    if (!url||!*url) return 0; int h=0; const char* rest=NULL;\n");
        sb_append(sb, "    if (strncmp(url,\"https://\",8)==0){h=1;rest=url+8;} else if (strncmp(url,\"http://\",7)==0){h=0;rest=url+7;} else return 0;\n");
        sb_append(sb, "    const char* sl=strchr(rest,'/'); const char* qm=strchr(rest,'?'); const char* end=rest+strlen(rest);\n");
        sb_append(sb, "    if (sl&&sl<end) end=sl; if (qm&&qm<end) end=qm;\n");
        sb_append(sb, "    size_t hpl=(size_t)(end-rest); if (!hpl||hpl>=256||hpl>=hc) return 0;\n");
        sb_append(sb, "    char hp[256]; memcpy(hp,rest,hpl); hp[hpl]=0; int p=h?443:80; char* col=strrchr(hp,':'); if(col){*col=0; p=atoi(col+1);}\n");
        sb_append(sb, "    if (!hp[0]||p<=0||p>65535) return 0; snprintf(host,hc,\"%%s\",hp); *is_h=h; *port=p;\n");
        sb_append(sb, "    if (*end=='/') snprintf(path,pc,\"%%s\",end); else if (*end=='?') snprintf(path,pc,\"/%%s\",end); else snprintf(path,pc,\"/\");\n");
        sb_append(sb, "    return 1;\n}\n");
        sb_append(sb, "static int sub_https_resolve_redir(const char* cur, const char* loc, char* out, size_t oc, int* xo) {\n");
        sb_append(sb, "    if (!cur||!loc||!*loc||!out||oc<16) return 0;\n");
        sb_append(sb, "    for (const char* p=loc; *p; p++) if (*p=='\\r'||*p=='\\n') return 0;\n");
        sb_append(sb, "    int ch=0, cp=0; char cho[256], cpa[2048]; if (!sub_https_parse_url(cur,&ch,cho,sizeof cho,&cp,cpa,sizeof cpa)) return 0;\n");
        sb_append(sb, "    if (strncmp(loc,\"https://\",8)==0||strncmp(loc,\"http://\",7)==0) { if (strlen(loc)>=oc) return 0; snprintf(out,oc,\"%%s\",loc); }\n");
        sb_append(sb, "    else if (strncmp(loc,\"//\",2)==0) { int n=snprintf(out,oc,\"%%s:%%s\",ch?\"https\":\"http\",loc); if(n<=0||(size_t)n>=oc) return 0; }\n");
        sb_append(sb, "    else if (loc[0]=='/') { int dp=ch?443:80; int n=(cp==dp)?snprintf(out,oc,\"%%s://%%s%%s\",ch?\"https\":\"http\",cho,loc):snprintf(out,oc,\"%%s://%%s:%%d%%s\",ch?\"https\":\"http\",cho,cp,loc); if(n<=0||(size_t)n>=oc) return 0; }\n");
        sb_append(sb, "    else { const char* col=strchr(loc,':'); const char* sl=strchr(loc,'/'); if (col&&(!sl||col<sl)) return 0;\n");
        sb_append(sb, "        char dir[2048]; snprintf(dir,sizeof dir,\"%%s\",cpa); char* ls=strrchr(dir,'/'); if(ls) ls[1]=0; else snprintf(dir,sizeof dir,\"/\");\n");
        sb_append(sb, "        int dp=ch?443:80; int n=(cp==dp)?snprintf(out,oc,\"%%s://%%s%%s%%s\",ch?\"https\":\"http\",cho,dir,loc):snprintf(out,oc,\"%%s://%%s:%%d%%s%%s\",ch?\"https\":\"http\",cho,cp,dir,loc); if(n<=0||(size_t)n>=oc) return 0; }\n");
        sb_append(sb, "    int nh=0, np=0; char nho[256], npa[2048]; if (!sub_https_parse_url(out,&nh,nho,sizeof nho,&np,npa,sizeof npa)) return 0;\n");
        sb_append(sb, "    if (xo) *xo = (nh!=ch || np!=cp || strcasecmp(nho,cho)!=0) ? 1 : 0; return 1;\n}\n");
        sb_append(sb, "static size_t sub_https_find_hend(const char* b, size_t n, size_t* sep) {\n");
        sb_append(sb, "    for (size_t i=0;i+3<n;i++) if (b[i]=='\\r'&&b[i+1]=='\\n'&&b[i+2]=='\\r'&&b[i+3]=='\\n'){*sep=4;return i;}\n");
        sb_append(sb, "    for (size_t i=0;i+1<n;i++) if (b[i]=='\\n'&&b[i+1]=='\\n'){*sep=2;return i;}\n");
        sb_append(sb, "    *sep=0; return SIZE_MAX;\n}\n");
        sb_append(sb, "static char* sub_https_dechunk(const char* src, size_t slen, size_t* olen) {\n");
        sb_append(sb, "    char* out=(char*)malloc(slen+1); if(!out){if(olen)*olen=0; return sub_strdup(\"\");}\n");
        sb_append(sb, "    size_t pos=0, w=0;\n");
        sb_append(sb, "    while (pos<slen) { const char* le=(const char*)memchr(src+pos,'\\n',slen-pos); if(!le)break;\n");
        sb_append(sb, "        size_t ll=(size_t)(le-(src+pos)); char sb2[32]; size_t cl=ll<31?ll:31; memcpy(sb2,src+pos,cl); sb2[cl]=0;\n");
        sb_append(sb, "        char* sm=strchr(sb2,';'); if(sm)*sm=0; unsigned long cs=strtoul(sb2,NULL,16); pos+=ll+1; if(cs==0)break;\n");
        sb_append(sb, "        if (pos+cs>slen) cs=(unsigned long)(slen-pos); memcpy(out+w,src+pos,cs); w+=cs; pos+=cs;\n");
        sb_append(sb, "        if (pos<slen&&src[pos]=='\\r')pos++; if (pos<slen&&src[pos]=='\\n')pos++; }\n");
        sb_append(sb, "    out[w]=0; if(olen)*olen=w; return out;\n}\n");
        sb_append(sb, "static int sub_https_plain_conn(const char* host, int port) {\n");
        sb_append(sb, "    if (!sub_wsa_init()) return -1; sub_tls_sigp(); struct sockaddr_in sa; if (sub_tls_resv(host,port,&sa,0)!=0) return -1;\n");
        sb_append(sb, "#ifdef _WIN32\n    SOCKET _s=socket(AF_INET,SOCK_STREAM,0); if(_s==INVALID_SOCKET) return -1; int fd=(int)(intptr_t)_s;\n");
        sb_append(sb, "#else\n    int fd=socket(AF_INET,SOCK_STREAM,0); if(fd<0) return -1;\n#endif\n");
        sb_append(sb, "    if (connect(SUB_SOCK(fd),(struct sockaddr*)&sa,(int)sizeof sa)!=0) { sub_sock_close(fd); return -1; } return fd;\n}\n");
        sb_append(sb, "static long long sub_https_plain_write(int fd, const void* buf, size_t len) {\n");
        sb_append(sb, "    const char* p=(const char*)buf; size_t off=0; while (off<len) { long long w=sub_sock_send(fd,p+off,len-off,0); if(w<=0)return -1; off+=(size_t)w; } return (long long)off;\n}\n");
        sb_append(sb, "static SubObject* sub_https_request(const char* method, const char* url, SubObject* hdrs, const char* body, int ver, const char* ca) {\n");
        sb_append(sb, "    if (!method||!*method||!url||!*url) return NULL;\n");
        sb_append(sb, "    char curl[4096]; snprintf(curl,sizeof curl,\"%%s\",url);\n");
        sb_append(sb, "    char sm[32]; sub_tls_san(method,sm,sizeof sm); if(!sm[0]) snprintf(sm,sizeof sm,\"GET\");\n");
        sb_append(sb, "    const char* cbody=body?body:\"\"; int sauth=0;\n");
        sb_append(sb, "    for (int hop=0; hop<=5; hop++) {\n");
        sb_append(sb, "        int ish=0, port=0; char hp[256], pa[2048]; if (!sub_https_parse_url(curl,&ish,hp,sizeof hp,&port,pa,sizeof pa)) return NULL;\n");
        sb_append(sb, "        char sp[2048]; sub_tls_san(pa,sp,sizeof sp);\n");
        sb_append(sb, "        int id = ish ? (int)sub_tls_connect(hp,port,ver,ca) : sub_https_plain_conn(hp,port);\n");
        sb_append(sb, "        if (id < (ish?1:0)) return NULL;\n");
        sb_append(sb, "        size_t bl=strlen(cbody), rcap=1024, rlen=0; char* rb=(char*)malloc(rcap);\n");
        sb_append(sb, "        int dp=ish?443:80;\n");
        sb_append(sb, "        rlen=(size_t)snprintf(rb,rcap,port==dp?\"%%s %%s HTTP/1.1\\r\\nHost: %%s\\r\\n\":\"%%s %%s HTTP/1.1\\r\\nHost: %%s:%%d\\r\\n\",sm,sp,hp,port);\n");
        sb_append(sb, "        int hua=0, hco=0, hcl=0;\n");
        sb_append(sb, "        if (hdrs) { for (long long i=0;i<hdrs->count;i++) {\n");
        sb_append(sb, "            const char* k=hdrs->slots[i].key; if(!k||!*k)continue; char sk[256]; sub_tls_san(k,sk,sizeof sk);\n");
        sb_append(sb, "            if(!sk[0]||strchr(sk,':')||strcasecmp(sk,\"Host\")==0)continue;\n");
        sb_append(sb, "            if(sauth&&(strcasecmp(sk,\"Authorization\")==0||strcasecmp(sk,\"Proxy-Authorization\")==0||strcasecmp(sk,\"Cookie\")==0))continue;\n");
        sb_append(sb, "            if(strcasecmp(sk,\"User-Agent\")==0)hua=1; if(strcasecmp(sk,\"Connection\")==0)hco=1; if(strcasecmp(sk,\"Content-Length\")==0)hcl=1;\n");
        sb_append(sb, "            char* rv=sub_val_format(hdrs->slots[i].kind,hdrs->slots[i].val); size_t vl=strlen(rv); char* sv=(char*)malloc(vl+1); sub_tls_san(rv,sv,vl+1); free(rv);\n");
        sb_append(sb, "            while(rlen+strlen(sk)+strlen(sv)+128>rcap){rcap*=2; rb=(char*)realloc(rb,rcap);}\n");
        sb_append(sb, "            rlen+=(size_t)snprintf(rb+rlen,rcap-rlen,\"%%s: %%s\\r\\n\",sk,sv); free(sv);\n        } }\n");
        sb_append(sb, "        if(!hua) rlen+=(size_t)snprintf(rb+rlen,rcap-rlen,\"User-Agent: SUB-HTTPS/1.0\\r\\n\");\n");
        sb_append(sb, "        if(!hco) rlen+=(size_t)snprintf(rb+rlen,rcap-rlen,\"Connection: close\\r\\n\");\n");
        sb_append(sb, "        if(!hcl&&bl>0) rlen+=(size_t)snprintf(rb+rlen,rcap-rlen,\"Content-Length: %%zu\\r\\n\",bl);\n");
        sb_append(sb, "        rlen+=(size_t)snprintf(rb+rlen,rcap-rlen,\"\\r\\n\");\n");
        sb_append(sb, "        long long w1 = ish ? sub_tls_write_raw(id,rb,rlen) : sub_https_plain_write(id,rb,rlen); free(rb);\n");
        sb_append(sb, "        long long w2 = (w1>=0&&bl>0) ? (ish ? sub_tls_write_raw(id,cbody,bl) : sub_https_plain_write(id,cbody,bl)) : 0;\n");
        sb_append(sb, "        if(w1<0||w2<0){ if(ish)sub_tls_close(id); else sub_sock_close(id); return NULL; }\n");
        sb_append(sb, "        const char *pr=\"\", *ci=\"\";\n");
        sb_append(sb, "        if (ish && g_tls[id].ssl){ if(g_ssl.ssl_ver){const char* t=g_ssl.ssl_ver(g_tls[id].ssl); if(t)pr=t;} if(g_ssl.cur_ciph&&g_ssl.ciph_name){const void* x=g_ssl.cur_ciph(g_tls[id].ssl); if(x){const char* t=g_ssl.ciph_name(x); if(t)ci=t;}} }\n");
        sb_append(sb, "        size_t cap=8192, len=0; char* resp=(char*)malloc(cap+1);\n");
        sb_append(sb, "        for(;;){ if(len+4096>cap){ if(cap>=16*1024*1024)break; cap*=2; resp=(char*)realloc(resp,cap+1); } long long n = ish ? sub_tls_read_raw(id,resp+len,cap-len) : sub_sock_recv(id,resp+len,cap-len); if(n<=0)break; len+=(size_t)n; }\n");
        sb_append(sb, "        resp[len]=0; if(ish)sub_tls_close(id); else sub_sock_close(id); if(len==0){free(resp);return NULL;}\n");
        sb_append(sb, "        size_t sep=0, he=sub_https_find_hend(resp,len,&sep); if(he==SIZE_MAX){free(resp);return NULL;}\n");
        sb_append(sb, "        size_t bo=he+sep; resp[he]=0; char* le=strchr(resp,'\\n'); char* hs=le?(le+1):(resp+he); if(le){if(le>resp&&le[-1]=='\\r')le[-1]=0;*le=0;}\n");
        sb_append(sb, "        int status=0; char* spc=strchr(resp,' '); if(spc) status=atoi(spc+1);\n");
        sb_append(sb, "        SubObject* rh=sub_object_new(); long long clen=-1; int is_ch=0; char loc[2048]=\"\"; char* cur=hs;\n");
        sb_append(sb, "        while(cur<resp+he&&*cur){ char* nl=strchr(cur,'\\n'); char* nc=nl?(nl+1):(resp+he); if(nl){if(nl>cur&&nl[-1]=='\\r')nl[-1]=0;*nl=0;}\n");
        sb_append(sb, "            char* c=strchr(cur,':'); if(c){ *c=0; char* k=cur; while(*k==' '||*k=='\\t')k++; size_t kl=strlen(k); while(kl>0&&(k[kl-1]==' '||k[kl-1]=='\\t'))k[--kl]=0; for(size_t i=0;i<kl;i++)k[i]=(char)tolower((unsigned char)k[i]);\n");
        sb_append(sb, "            char* v=c+1; while(*v==' '||*v=='\\t')v++; size_t vl=strlen(v); while(vl>0&&(v[vl-1]==' '||v[vl-1]=='\\t'||v[vl-1]=='\\r'))v[--vl]=0;\n");
        sb_append(sb, "            sub_obj_set(rh,k,GEN_VK_STRING,(long long)(intptr_t)sub_strdup(v)); if(strcmp(k,\"content-length\")==0) clen=strtoll(v,NULL,10); if(strcmp(k,\"transfer-encoding\")==0&&strstr(v,\"chunked\")) is_ch=1; if(strcmp(k,\"location\")==0) snprintf(loc,sizeof loc,\"%%s\",v); }\n            if(!nl)break; cur=nc; }\n");
        sb_append(sb, "        if ((status==301||status==302||status==303||status==307||status==308)&&loc[0]&&hop<5) {\n");
        sb_append(sb, "            char nu[4096]; int xo=0; if (sub_https_resolve_redir(curl,loc,nu,sizeof nu,&xo)) {\n");
        sb_append(sb, "                if (xo) sauth=1; if (status==303||((status==301||status==302)&&strcasecmp(sm,\"POST\")==0)){snprintf(sm,sizeof sm,\"GET\"); cbody=\"\";}\n");
        sb_append(sb, "                snprintf(curl,sizeof curl,\"%%s\",nu); free(resp); continue; } }\n");
        sb_append(sb, "        size_t rbl=(len>bo)?(len-bo):0; char* rb2=NULL;\n");
        sb_append(sb, "        if (is_ch) { rb2=sub_https_dechunk(resp+bo,rbl,NULL); } else { if(clen>=0&&(size_t)clen<rbl)rbl=(size_t)clen; rb2=(char*)malloc(rbl+1); if(rbl>0)memcpy(rb2,resp+bo,rbl); rb2[rbl]=0; }\n");
        sb_append(sb, "        free(resp); SubObject* out=sub_object_new();\n");
        sb_append(sb, "        sub_obj_set(out,\"status\",GEN_VK_INT,(long long)status);\n");
        sb_append(sb, "        sub_obj_set(out,\"ok\",GEN_VK_BOOL,(long long)(status>=200&&status<300));\n");
        sb_append(sb, "        sub_obj_set(out,\"headers\",GEN_VK_OBJECT,(long long)(intptr_t)rh);\n");
        sb_append(sb, "        sub_obj_set(out,\"body\",GEN_VK_STRING,(long long)(intptr_t)rb2);\n");
        sb_append(sb, "        sub_obj_set(out,\"protocol\",GEN_VK_STRING,(long long)(intptr_t)sub_strdup(pr));\n");
        sb_append(sb, "        sub_obj_set(out,\"cipher\",GEN_VK_STRING,(long long)(intptr_t)sub_strdup(ci)); return out;\n    }\n    return NULL;\n}\n");
        sb_append(sb, "static SubObject* sub_https_dl_res(int ok, int st, long long bytes, const char* sha, const char* err) {\n");
        sb_append(sb, "    SubObject* o=sub_object_new();\n");
        sb_append(sb, "    sub_obj_set(o,\"ok\",GEN_VK_BOOL,(long long)(ok!=0)); sub_obj_set(o,\"status\",GEN_VK_INT,(long long)st);\n");
        sb_append(sb, "    sub_obj_set(o,\"bytes\",GEN_VK_INT,bytes); sub_obj_set(o,\"sha256\",GEN_VK_STRING,(long long)(intptr_t)sub_strdup(sha?sha:\"\"));\n");
        sb_append(sb, "    sub_obj_set(o,\"error\",GEN_VK_STRING,(long long)(intptr_t)sub_strdup(err?err:\"\")); return o;\n}\n");
        sb_append(sb, "static SubObject* sub_https_download(const char* url, const char* dest, SubObject* hdrs, int ver, const char* ca) {\n");
        sb_append(sb, "    if (!url||!*url) return sub_https_dl_res(0,0,0,\"\",\"empty URL\");\n");
        sb_append(sb, "    if (!dest||!*dest) return sub_https_dl_res(0,0,0,\"\",\"empty destination path\");\n");
        sb_append(sb, "    char curl[4096]; snprintf(curl,sizeof curl,\"%%s\",url); int sauth=0;\n");
        sb_append(sb, "    for (int hop=0; hop<=5; hop++) {\n");
        sb_append(sb, "        int ish=0, port=0; char hp[256], pa[2048]; if (!sub_https_parse_url(curl,&ish,hp,sizeof hp,&port,pa,sizeof pa)) return sub_https_dl_res(0,0,0,\"\",\"invalid URL\");\n");
        sb_append(sb, "        char sp[2048]; sub_tls_san(pa,sp,sizeof sp);\n");
        sb_append(sb, "        int id = ish ? (int)sub_tls_connect(hp,port,ver,ca) : sub_https_plain_conn(hp,port);\n");
        sb_append(sb, "        if (id < (ish?1:0)) return sub_https_dl_res(0,0,0,\"\",ish&&g_tls_err[0]?g_tls_err:\"connect failed\");\n");
        sb_append(sb, "        size_t rcap=1024, rlen=0; char* rb=(char*)malloc(rcap); int dp=ish?443:80;\n");
        sb_append(sb, "        rlen=(size_t)snprintf(rb,rcap,port==dp?\"GET %%s HTTP/1.1\\r\\nHost: %%s\\r\\n\":\"GET %%s HTTP/1.1\\r\\nHost: %%s:%%d\\r\\n\",sp,hp,port);\n");
        sb_append(sb, "        int hua=0, hco=0;\n");
        sb_append(sb, "        if (hdrs) { for (long long i=0;i<hdrs->count;i++) {\n");
        sb_append(sb, "            const char* k=hdrs->slots[i].key; if(!k||!*k)continue; char sk[256]; sub_tls_san(k,sk,sizeof sk);\n");
        sb_append(sb, "            if(!sk[0]||strchr(sk,':')||strcasecmp(sk,\"Host\")==0)continue;\n");
        sb_append(sb, "            if(sauth&&(strcasecmp(sk,\"Authorization\")==0||strcasecmp(sk,\"Proxy-Authorization\")==0||strcasecmp(sk,\"Cookie\")==0))continue;\n");
        sb_append(sb, "            if(strcasecmp(sk,\"User-Agent\")==0)hua=1; if(strcasecmp(sk,\"Connection\")==0)hco=1;\n");
        sb_append(sb, "            char* rv=sub_val_format(hdrs->slots[i].kind,hdrs->slots[i].val); size_t vl=strlen(rv); char* sv=(char*)malloc(vl+1); sub_tls_san(rv,sv,vl+1); free(rv);\n");
        sb_append(sb, "            while(rlen+strlen(sk)+strlen(sv)+128>rcap){rcap*=2; rb=(char*)realloc(rb,rcap);}\n");
        sb_append(sb, "            rlen+=(size_t)snprintf(rb+rlen,rcap-rlen,\"%%s: %%s\\r\\n\",sk,sv); free(sv);\n        } }\n");
        sb_append(sb, "        if(!hua) rlen+=(size_t)snprintf(rb+rlen,rcap-rlen,\"User-Agent: SUB-HTTPS/1.0\\r\\n\");\n");
        sb_append(sb, "        if(!hco) rlen+=(size_t)snprintf(rb+rlen,rcap-rlen,\"Connection: close\\r\\n\");\n");
        sb_append(sb, "        rlen+=(size_t)snprintf(rb+rlen,rcap-rlen,\"\\r\\n\");\n");
        sb_append(sb, "        long long w1 = ish ? sub_tls_write_raw(id,rb,rlen) : sub_https_plain_write(id,rb,rlen); free(rb);\n");
        sb_append(sb, "        if (w1<0) { if(ish)sub_tls_close(id); else sub_sock_close(id); return sub_https_dl_res(0,0,0,\"\",\"send failed\"); }\n");
        sb_append(sb, "        size_t cap=16384, len=0, mdl=64*1024*1024; char* resp=(char*)malloc(cap+1);\n");
        sb_append(sb, "        for(;;){ if(len+8192>cap){ if(cap>=mdl)break; size_t nc=cap*2; if(nc>mdl)nc=mdl; resp=(char*)realloc(resp,nc+1); cap=nc; } long long n = ish ? sub_tls_read_raw(id,resp+len,cap-len) : sub_sock_recv(id,resp+len,cap-len); if(n<=0)break; len+=(size_t)n; }\n");
        sb_append(sb, "        resp[len]=0; if(ish)sub_tls_close(id); else sub_sock_close(id); if(len==0){free(resp);return sub_https_dl_res(0,0,0,\"\",\"empty response\");}\n");
        sb_append(sb, "        size_t sep=0, he=sub_https_find_hend(resp,len,&sep); if(he==SIZE_MAX){free(resp);return sub_https_dl_res(0,0,0,\"\",\"malformed HTTP\");}\n");
        sb_append(sb, "        size_t bo=he+sep; resp[he]=0; char* le=strchr(resp,'\\n'); char* hs=le?(le+1):(resp+he); if(le){if(le>resp&&le[-1]=='\\r')le[-1]=0;*le=0;}\n");
        sb_append(sb, "        int status=0; char* spc=strchr(resp,' '); if(spc) status=atoi(spc+1);\n");
        sb_append(sb, "        long long clen=-1; int is_ch=0; char loc[2048]=\"\"; char* cur=hs;\n");
        sb_append(sb, "        while(cur<resp+he&&*cur){ char* nl=strchr(cur,'\\n'); char* nc=nl?(nl+1):(resp+he); if(nl){if(nl>cur&&nl[-1]=='\\r')nl[-1]=0;*nl=0;}\n");
        sb_append(sb, "            char* c=strchr(cur,':'); if(c){ *c=0; char* k=cur; while(*k==' '||*k=='\\t')k++; size_t kl=strlen(k); while(kl>0&&(k[kl-1]==' '||k[kl-1]=='\\t'))k[--kl]=0; for(size_t i=0;i<kl;i++)k[i]=(char)tolower((unsigned char)k[i]);\n");
        sb_append(sb, "            char* v=c+1; while(*v==' '||*v=='\\t')v++; size_t vl=strlen(v); while(vl>0&&(v[vl-1]==' '||v[vl-1]=='\\t'||v[vl-1]=='\\r'))v[--vl]=0;\n");
        sb_append(sb, "            if(strcmp(k,\"content-length\")==0) clen=strtoll(v,NULL,10); if(strcmp(k,\"transfer-encoding\")==0&&strstr(v,\"chunked\")) is_ch=1; if(strcmp(k,\"location\")==0) snprintf(loc,sizeof loc,\"%%s\",v); }\n            if(!nl)break; cur=nc; }\n");
        sb_append(sb, "        if ((status==301||status==302||status==303||status==307||status==308)&&loc[0]&&hop<5) {\n");
        sb_append(sb, "            char nu[4096]; int xo=0; if (sub_https_resolve_redir(curl,loc,nu,sizeof nu,&xo)) {\n");
        sb_append(sb, "                if (xo) sauth=1; snprintf(curl,sizeof curl,\"%%s\",nu); free(resp); continue; } }\n");
        sb_append(sb, "        if (status<200||status>=300) { free(resp); char em[64]; snprintf(em,sizeof em,\"HTTP status %%d\",status); return sub_https_dl_res(0,status,0,\"\",em); }\n");
        sb_append(sb, "        size_t rbl=(len>bo)?(len-bo):0; const char* wp=resp+bo; size_t wl=rbl; char* dec=NULL;\n");
        sb_append(sb, "        if (is_ch) { dec=sub_https_dechunk(resp+bo,rbl,&wl); wp=dec; } else if (clen>=0&&(size_t)clen<wl) wl=(size_t)clen;\n");
        sb_append(sb, "        FILE* fp=fopen(dest,\"wb\"); if(!fp){free(dec);free(resp);return sub_https_dl_res(0,status,0,\"\",strerror(errno));}\n");
        sb_append(sb, "        size_t wr=wl>0?fwrite(wp,1,wl,fp):0; int ce=fclose(fp);\n");
        sb_append(sb, "        if(wr!=wl||ce!=0){free(dec);free(resp);return sub_https_dl_res(0,status,0,\"\",\"file write failed\");}\n");
        sb_append(sb, "        char* sha=sub_sha256_bytes((const unsigned char*)(wl>0?wp:\"\"),wl);\n");
        sb_append(sb, "        SubObject* res=sub_https_dl_res(1,status,(long long)wl,sha,\"\"); free(sha); free(dec); free(resp); return res;\n    }\n");
        sb_append(sb, "    return sub_https_dl_res(0,0,0,\"\",\"too many redirects\");\n}\n\n");
    }

    if (ast_uses_json_builtin(ast)) {
        codegen_emit_json_runtime(sb_append_raw, sb);
    }

    if (uses_db) {
        codegen_emit_db_runtime(sb_append_raw, sb);
    }

    if (uses_ffi) {
        sb_append(sb, "#ifndef _WIN32\n#include <dlfcn.h>\n#endif\n");
        sb_append(sb, "typedef struct { void* h; int open; int self; } SubFfiLib;\n");
        sb_append(sb, "static SubFfiLib* g_ffi_libs = NULL; static int g_ffi_lc = 0, g_ffi_lcap = 0;\n");
        sb_append(sb, "static void** g_ffi_syms = NULL; static int g_ffi_sc = 0, g_ffi_scap = 0;\n");
        sb_append(sb, "static char g_ffi_err[512] = \"\";\n");
        sb_append(sb, "static inline const char* sub_ffi_error(void) { return g_ffi_err; }\n");
        sb_append(sb, "static long long sub_ffi_open(const char* path) {\n");
        sb_append(sb, "    void* h = NULL;\n");
        sb_append(sb, "#ifndef _WIN32\n    dlerror(); h = dlopen(path && path[0] ? path : NULL, RTLD_LAZY);\n");
        sb_append(sb, "    if (!h) { const char* e = dlerror(); snprintf(g_ffi_err, sizeof g_ffi_err, \"%%s\", e ? e : \"dlopen failed\"); return -1; }\n");
        sb_append(sb, "#else\n    if (!path || !path[0]) { h = (void*)GetModuleHandleA(NULL); if (!h) { snprintf(g_ffi_err, sizeof g_ffi_err, \"GetModuleHandleA failed\"); return -1; } }\n");
        sb_append(sb, "    else { h = (void*)LoadLibraryA(path); if (!h) { snprintf(g_ffi_err, sizeof g_ffi_err, \"LoadLibraryA failed\"); return -1; } }\n#endif\n");
        sb_append(sb, "    g_ffi_err[0] = 0;\n");
        sb_append(sb, "    if (g_ffi_lc >= g_ffi_lcap) { g_ffi_lcap = g_ffi_lcap ? g_ffi_lcap * 2 : 16; g_ffi_libs = (SubFfiLib*)realloc(g_ffi_libs, sizeof(SubFfiLib) * (size_t)g_ffi_lcap); }\n");
        sb_append(sb, "    int id = g_ffi_lc++; g_ffi_libs[id].h = h; g_ffi_libs[id].open = 1; g_ffi_libs[id].self = (!path || !path[0]); return (long long)id;\n}\n");
        sb_append(sb, "static long long sub_ffi_sym(long long lid, const char* name) {\n");
        sb_append(sb, "    if (lid < 0 || lid >= g_ffi_lc || !g_ffi_libs[lid].open || !name || !name[0]) { snprintf(g_ffi_err, sizeof g_ffi_err, \"invalid handle or name\"); return -1; }\n");
        sb_append(sb, "    void* p = NULL;\n#ifndef _WIN32\n    dlerror(); p = dlsym(g_ffi_libs[lid].h, name); const char* e = dlerror();\n");
        sb_append(sb, "    if (e) { snprintf(g_ffi_err, sizeof g_ffi_err, \"%%s\", e); return -1; }\n");
        sb_append(sb, "#else\n    p = (void*)(uintptr_t)GetProcAddress((HMODULE)g_ffi_libs[lid].h, name); if (!p) { snprintf(g_ffi_err, sizeof g_ffi_err, \"GetProcAddress failed\"); return -1; }\n#endif\n");
        sb_append(sb, "    g_ffi_err[0] = 0;\n");
        sb_append(sb, "    if (g_ffi_sc >= g_ffi_scap) { g_ffi_scap = g_ffi_scap ? g_ffi_scap * 2 : 32; g_ffi_syms = (void**)realloc(g_ffi_syms, sizeof(void*) * (size_t)g_ffi_scap); }\n");
        sb_append(sb, "    int id = g_ffi_sc++; g_ffi_syms[id] = p; return (long long)id;\n}\n");
        sb_append(sb, "static int sub_ffi_close(long long lid) {\n");
        sb_append(sb, "    if (lid < 0 || lid >= g_ffi_lc || !g_ffi_libs[lid].open) return 0;\n");
        sb_append(sb, "    if (!g_ffi_libs[lid].self && g_ffi_libs[lid].h) { \n#ifndef _WIN32\n        dlclose(g_ffi_libs[lid].h);\n#else\n        FreeLibrary((HMODULE)g_ffi_libs[lid].h);\n#endif\n    }\n");
        sb_append(sb, "    g_ffi_libs[lid].open = 0; g_ffi_libs[lid].h = NULL; return 1;\n}\n");
        sb_append(sb, "static void sub_ffi_invoke(long long sid, SubArray* a, int want_flt, intptr_t* out_i, double* out_f) {\n");
        sb_append(sb, "    if (sid < 0 || sid >= g_ffi_sc || !g_ffi_syms[sid]) sub_die(\"ffi: invalid symbol handle\");\n");
        sb_append(sb, "    void* fn = g_ffi_syms[sid]; int argc = a ? (int)a->count : 0; if (argc > 8) sub_die(\"ffi: max 8 args\");\n");
        sb_append(sb, "    int has_flt = 0, fmask = 0; intptr_t ia[8] = {0}; double da[8] = {0.0};\n");
        sb_append(sb, "    for (int i = 0; i < argc; i++) {\n");
        sb_append(sb, "        int k = (a->kind == GEN_VK_DYNAMIC) ? a->kinds[i] : a->kind; long long v = a->items[i];\n");
        sb_append(sb, "        if (k == GEN_VK_FLOAT) { has_flt = 1; fmask |= (1 << i); da[i] = sub_dbl(v); }\n");
        sb_append(sb, "        else if (k == GEN_VK_NULL) { ia[i] = 0; }\n");
        sb_append(sb, "        else if (k == GEN_VK_STRING) { ia[i] = (intptr_t)(v ? (const char*)(intptr_t)v : \"\"); }\n");
        sb_append(sb, "        else { ia[i] = (intptr_t)v; da[i] = (double)v; }\n    }\n");
        sb_append(sb, "    if (has_flt && argc > 4) sub_die(\"ffi: max 4 args when using float\");\n");
        sb_append(sb, "#define SUB_FFI_CALL(TI, TF, ARGS) do { if (want_flt) { TF fp; memcpy(&fp, &fn, sizeof fp); *out_f = fp ARGS; } else { TI fp; memcpy(&fp, &fn, sizeof fp); *out_i = fp ARGS; } } while (0)\n");
        sb_append(sb, "    if (!has_flt) { typedef intptr_t (*ti)(intptr_t,intptr_t,intptr_t,intptr_t,intptr_t,intptr_t,intptr_t,intptr_t); typedef double (*tf)(intptr_t,intptr_t,intptr_t,intptr_t,intptr_t,intptr_t,intptr_t,intptr_t);\n");
        sb_append(sb, "        SUB_FFI_CALL(ti, tf, (ia[0], ia[1], ia[2], ia[3], ia[4], ia[5], ia[6], ia[7])); }\n");
        sb_append(sb, "    else switch (fmask & 0xF) {\n");
        sb_append(sb, "        case 0x1: { typedef intptr_t (*ti)(double,intptr_t,intptr_t,intptr_t); typedef double (*tf)(double,intptr_t,intptr_t,intptr_t); SUB_FFI_CALL(ti,tf,(da[0],ia[1],ia[2],ia[3])); break; }\n");
        sb_append(sb, "        case 0x2: { typedef intptr_t (*ti)(intptr_t,double,intptr_t,intptr_t); typedef double (*tf)(intptr_t,double,intptr_t,intptr_t); SUB_FFI_CALL(ti,tf,(ia[0],da[1],ia[2],ia[3])); break; }\n");
        sb_append(sb, "        case 0x3: { typedef intptr_t (*ti)(double,double,intptr_t,intptr_t); typedef double (*tf)(double,double,intptr_t,intptr_t); SUB_FFI_CALL(ti,tf,(da[0],da[1],ia[2],ia[3])); break; }\n");
        sb_append(sb, "        case 0x4: { typedef intptr_t (*ti)(intptr_t,intptr_t,double,intptr_t); typedef double (*tf)(intptr_t,intptr_t,double,intptr_t); SUB_FFI_CALL(ti,tf,(ia[0],ia[1],da[2],ia[3])); break; }\n");
        sb_append(sb, "        case 0x5: { typedef intptr_t (*ti)(double,intptr_t,double,intptr_t); typedef double (*tf)(double,intptr_t,double,intptr_t); SUB_FFI_CALL(ti,tf,(da[0],ia[1],da[2],ia[3])); break; }\n");
        sb_append(sb, "        case 0x6: { typedef intptr_t (*ti)(intptr_t,double,double,intptr_t); typedef double (*tf)(intptr_t,double,double,intptr_t); SUB_FFI_CALL(ti,tf,(ia[0],da[1],da[2],ia[3])); break; }\n");
        sb_append(sb, "        case 0x7: { typedef intptr_t (*ti)(double,double,double,intptr_t); typedef double (*tf)(double,double,double,intptr_t); SUB_FFI_CALL(ti,tf,(da[0],da[1],da[2],ia[3])); break; }\n");
        sb_append(sb, "        case 0x8: { typedef intptr_t (*ti)(intptr_t,intptr_t,intptr_t,double); typedef double (*tf)(intptr_t,intptr_t,intptr_t,double); SUB_FFI_CALL(ti,tf,(ia[0],ia[1],ia[2],da[3])); break; }\n");
        sb_append(sb, "        case 0x9: { typedef intptr_t (*ti)(double,intptr_t,intptr_t,double); typedef double (*tf)(double,intptr_t,intptr_t,double); SUB_FFI_CALL(ti,tf,(da[0],ia[1],ia[2],da[3])); break; }\n");
        sb_append(sb, "        case 0xA: { typedef intptr_t (*ti)(intptr_t,double,intptr_t,double); typedef double (*tf)(intptr_t,double,intptr_t,double); SUB_FFI_CALL(ti,tf,(ia[0],da[1],ia[2],da[3])); break; }\n");
        sb_append(sb, "        case 0xB: { typedef intptr_t (*ti)(double,double,intptr_t,double); typedef double (*tf)(double,double,intptr_t,double); SUB_FFI_CALL(ti,tf,(da[0],da[1],ia[2],da[3])); break; }\n");
        sb_append(sb, "        case 0xC: { typedef intptr_t (*ti)(intptr_t,intptr_t,double,double); typedef double (*tf)(intptr_t,intptr_t,double,double); SUB_FFI_CALL(ti,tf,(ia[0],ia[1],da[2],da[3])); break; }\n");
        sb_append(sb, "        case 0xD: { typedef intptr_t (*ti)(double,intptr_t,double,double); typedef double (*tf)(double,intptr_t,double,double); SUB_FFI_CALL(ti,tf,(da[0],ia[1],da[2],da[3])); break; }\n");
        sb_append(sb, "        case 0xE: { typedef intptr_t (*ti)(intptr_t,double,double,double); typedef double (*tf)(intptr_t,double,double,double); SUB_FFI_CALL(ti,tf,(ia[0],da[1],da[2],da[3])); break; }\n");
        sb_append(sb, "        default:  { typedef intptr_t (*ti)(double,double,double,double); typedef double (*tf)(double,double,double,double); SUB_FFI_CALL(ti,tf,(da[0],da[1],da[2],da[3])); break; }\n    }\n");
        sb_append(sb, "#undef SUB_FFI_CALL\n}\n");
        sb_append(sb, "static inline long long sub_ffi_call_int(long long s, SubArray* a) { intptr_t r = 0; double f = 0; sub_ffi_invoke(s, a, 0, &r, &f); return (long long)r; }\n");
        sb_append(sb, "static inline bool sub_ffi_call_bool(long long s, SubArray* a) { intptr_t r = 0; double f = 0; sub_ffi_invoke(s, a, 0, &r, &f); return r != 0; }\n");
        sb_append(sb, "static inline double sub_ffi_call_float(long long s, SubArray* a) { intptr_t r = 0; double f = 0; sub_ffi_invoke(s, a, 1, &r, &f); return f; }\n");
        sb_append(sb, "static inline char* sub_ffi_call_str(long long s, SubArray* a) { intptr_t r = 0; double f = 0; sub_ffi_invoke(s, a, 0, &r, &f); return sub_strdup(r ? (const char*)r : \"\"); }\n");
        sb_append(sb, "static inline void sub_ffi_call_void(long long s, SubArray* a) { intptr_t r = 0; double f = 0; sub_ffi_invoke(s, a, 0, &r, &f); }\n");
        sb_append(sb, "static inline long long sub_ffi_call_dyn_int(long long s, const char* rt, SubArray* a) {\n");
        sb_append(sb, "    intptr_t r = 0; double f = 0;\n");
        sb_append(sb, "    if (rt && (strcmp(rt, \"float\") == 0 || strcmp(rt, \"double\") == 0)) { sub_ffi_invoke(s, a, 1, &r, &f); return (long long)f; }\n");
        sb_append(sb, "    sub_ffi_invoke(s, a, 0, &r, &f);\n");
        sb_append(sb, "    if (rt && strcmp(rt, \"bool\") == 0) return r != 0 ? 1LL : 0LL;\n");
        sb_append(sb, "    if (rt && strcmp(rt, \"void\") == 0) return 0LL;\n");
        sb_append(sb, "    return (long long)r;\n}\n");
        sb_append(sb, "static inline long long sub_ffi_alloc(long long sz) { return sz > 0 ? (long long)(intptr_t)calloc(1, (size_t)sz) : 0; }\n");
        sb_append(sb, "static inline void sub_ffi_free(long long ptr) { if (ptr) free((void*)(intptr_t)ptr); }\n");
        sb_append(sb, "static inline char* sub_ffi_read_str(long long ptr) { return sub_strdup(ptr ? (const char*)(intptr_t)ptr : \"\"); }\n");
        sb_append(sb, "static inline long long sub_ffi_write_bytes(long long ptr, const char* s) { if (!ptr || !s) return 0; size_t l = strlen(s); memcpy((void*)(intptr_t)ptr, s, l + 1); return (long long)l; }\n");
        sb_append(sb, "static inline long long sub_ffi_write_bytes_arr(long long ptr, SubArray* a) {\n");
        sb_append(sb, "    if (!ptr || !a) return 0; unsigned char* dst = (unsigned char*)(intptr_t)ptr;\n");
        sb_append(sb, "    for (long long i = 0; i < a->count; i++) {\n");
        sb_append(sb, "        int k = (a->kind == GEN_VK_DYNAMIC) ? a->kinds[i] : a->kind; long long v = a->items[i];\n");
        sb_append(sb, "        long long bv = (k == GEN_VK_FLOAT) ? (long long)sub_dbl(v) : v;\n");
        sb_append(sb, "        dst[i] = (unsigned char)(bv & 0xFF);\n    }\n    return a->count;\n}\n\n");
    }
    
    /* Pass 1: top-level variables at file scope. */
    globals_collect(&g_globals, ast);
    for (int i = 0; i < g_globals.count; i++) {
        if (!globals_is_first(&g_globals, i)) continue;
        ASTNode *d = g_globals.decls[i];
        char id_buf[128];
        const char *gname = sanitize_c_identifier(d->value, id_buf, sizeof(id_buf));
        sb_append(sb, "static %s%s;\n", c_decl_type(d), gname);
    }
    if (g_globals.count > 0) sb_append(sb, "\n");

    /* Pass 1.5: forward prototypes so mutually recursive functions compile in C. */
    if (ast && (ast->type == AST_PROGRAM || ast->type == AST_BLOCK)) {
        for (ASTNode *stmt = block_first(ast); stmt != NULL; stmt = stmt->next) {
            if (stmt->type == AST_FUNCTION_DECL) {
                if (is_json_stdlib_fn(stmt->value)) continue;
                ASTNode *prev_fn = infer_enter_function(stmt);
                emit_c_fn_signature(sb, stmt);
                sb_append(sb, ";\n");
                infer_enter_function(prev_fn);
            } else if (stmt->type == AST_FFI_DECL) {
                for (int i = 0; i < stmt->child_count; i++) {
                    ASTNode *fc = stmt->children[i];
                    if (fc && fc->type == AST_FUNCTION_DECL) {
                        emit_c_fn_signature_prefixed(sb, fc, "_sub_ffi_fn_");
                        sb_append(sb, ";\n");
                    }
                }
            }
        }
        sb_append(sb, "\n");
    }

    /* Pass 2: Generate function declarations at file scope */
    if (ast && (ast->type == AST_PROGRAM || ast->type == AST_BLOCK)) {
        int ffi_seq = 0;
        for (ASTNode *stmt = block_first(ast); stmt != NULL; stmt = stmt->next) {
            if (stmt->type == AST_FUNCTION_DECL) {
                if (is_json_stdlib_fn(stmt->value)) continue;
                generate_node(sb, stmt, 0);
            } else if (stmt->type == AST_FFI_DECL) {
                int lid = ffi_seq++;
                char *esc_lib = escape_c_string_literal(stmt->value ? stmt->value : "");
                sb_append(sb, "static void* _sub_ffi_lib_%d = NULL;\n", lid);
                for (int i = 0; i < stmt->child_count; i++) {
                    ASTNode *fc = stmt->children[i];
                    if (!fc || fc->type != AST_FUNCTION_DECL || !fc->value) continue;
                    char fn_buf[128];
                    const char *cname = sanitize_c_identifier(fc->value, fn_buf, sizeof(fn_buf));
                    const char *ret_t = c_ffi_sig_type(fc->data_type, 0, 1);
                    emit_c_fn_signature_prefixed(sb, fc, "_sub_ffi_fn_");
                    sb_append(sb, " {\n");
                    sb_append(sb, "    static %s (*_fn)(", ret_t);
                    if (fc->child_count == 0) sb_append(sb, "void");
                    else {
                        for (int p = 0; p < fc->child_count; p++) {
                            if (p > 0) sb_append(sb, ", ");
                            sb_append(sb, "%s", c_ffi_sig_type(fc->children[p]->data_type, 1, 0));
                        }
                    }
                    sb_append(sb, ") = NULL;\n");
                    sb_append(sb, "    if (!_fn) {\n");
                    sb_append(sb, "        if (!_sub_ffi_lib_%d) {\n", lid);
                    if (esc_lib[0]) {
                        sb_append(sb, "#ifndef _WIN32\n            _sub_ffi_lib_%d = dlopen(\"%s\", RTLD_LAZY);\n", lid, esc_lib);
                        sb_append(sb, "#else\n            _sub_ffi_lib_%d = (void*)LoadLibraryA(\"%s\");\n#endif\n", lid, esc_lib);
                    } else {
                        sb_append(sb, "#ifndef _WIN32\n            _sub_ffi_lib_%d = dlopen(NULL, RTLD_LAZY);\n", lid);
                        sb_append(sb, "#else\n            _sub_ffi_lib_%d = (void*)GetModuleHandleA(NULL);\n#endif\n", lid);
                    }
                    sb_append(sb, "            if (!_sub_ffi_lib_%d) sub_die(\"ffi: cannot open library\");\n", lid);
                    sb_append(sb, "        }\n");
                    sb_append(sb, "        void* _sym = NULL;\n");
                    sb_append(sb, "#ifndef _WIN32\n        _sym = dlsym(_sub_ffi_lib_%d, \"%s\");\n#else\n        _sym = (void*)(uintptr_t)GetProcAddress((HMODULE)_sub_ffi_lib_%d, \"%s\");\n#endif\n",
                              lid, fc->value, lid, fc->value);
                    sb_append(sb, "        if (!_sym) sub_die(\"ffi: symbol '%s' not found\");\n", fc->value);
                    sb_append(sb, "        memcpy(&_fn, &_sym, sizeof(_fn));\n");
                    sb_append(sb, "    }\n");
                    if (fc->data_type == TYPE_VOID) sb_append(sb, "    _fn(");
                    else if (fc->data_type == TYPE_STRING) sb_append(sb, "    char* _r = _fn(");
                    else sb_append(sb, "    return _fn(");
                    for (int p = 0; p < fc->child_count; p++) {
                        if (p > 0) sb_append(sb, ", ");
                        char pbuf[128];
                        const char *pname = fc->children[p]->value
                            ? sanitize_c_identifier(fc->children[p]->value, pbuf, sizeof(pbuf))
                            : "arg";
                        sb_append(sb, "%s", pname);
                    }
                    sb_append(sb, ");\n");
                    if (fc->data_type == TYPE_STRING) sb_append(sb, "    return sub_strdup(_r ? _r : \"\");\n");
                    sb_append(sb, "}\n\n");
                    (void)cname;
                }
                free(esc_lib);
            }
        }
    }
    
    /* Pass 3: Wrap non-function top-level statements in main() */
    sb_append(sb, "int main(int sub_c_argc, char *sub_c_argv[]) {\n");
    sb_append(sb, "    g_sub_argc = sub_c_argc;\n");
    sb_append(sb, "    g_sub_argv = sub_c_argv;\n");
    
    if (ast && (ast->type == AST_PROGRAM || ast->type == AST_BLOCK)) {
        for (ASTNode *stmt = block_first(ast); stmt != NULL; stmt = stmt->next) {
            if (stmt->type != AST_FUNCTION_DECL && stmt->type != AST_FFI_DECL) {
                generate_node(sb, stmt, 1);
            }
        }
    }
    
    sb_append(sb, "    return EXIT_SUCCESS;\n");
    sb_append(sb, "}\n");
    g_program_ast = NULL;
    fn_hash_rebuild(NULL);
    
    return sb_to_string(sb);
}

/* Platform-specific code generation */
extern char* codegen_javascript(ASTNode *ast, const char *source);
extern char* codegen_css(ASTNode *ast, const char *source);
extern char* codegen_java(ASTNode *ast, const char *source);
extern char* codegen_swift(ASTNode *ast, const char *source);

static char* generate_android(ASTNode *ast) {
    infer_function_signatures(ast);
    return codegen_java(ast, "");
}

static char* generate_ios(ASTNode *ast) {
    infer_function_signatures(ast);
    return codegen_swift(ast, "");
}

static char* generate_web(ASTNode *ast) {
    infer_function_signatures(ast);
    char *js_code = codegen_javascript(ast, "");
    if (!js_code) return NULL;
    char *css_code = codegen_css(ast, "");

    StringBuilder *sb = sb_create();
    if (!sb) {
        free(js_code);
        free(css_code);
        return NULL;
    }

    sb_append(sb, "<!DOCTYPE html>\n");
    sb_append(sb, "<html lang=\"en\">\n<head>\n");
    sb_append(sb, "    <meta charset=\"UTF-8\">\n");
    sb_append(sb, "    <meta name=\"viewport\" content=\"width=device-width, initial-scale=1.0\">\n");
    sb_append(sb, "    <title>SUB Language App</title>\n");
    sb_append(sb, "    <style>\n");
    if (css_code) {
        sb_append(sb, "%s\n", css_code);
        free(css_code);
    }
    sb_append(sb, "#output {\n");
    sb_append(sb, "    background: #1a1a2e;\n");
    sb_append(sb, "    color: #e0e0e0;\n");
    sb_append(sb, "    padding: 20px;\n");
    sb_append(sb, "    border-radius: 8px;\n");
    sb_append(sb, "    font-family: ui-monospace, SFMono-Regular, Menlo, monospace;\n");
    sb_append(sb, "    white-space: pre-wrap;\n");
    sb_append(sb, "    margin-top: 16px;\n");
    sb_append(sb, "}\n");
    sb_append(sb, "    </style>\n");
    sb_append(sb, "</head>\n<body>\n");
    sb_append(sb, "    <h1>SUB Language Application</h1>\n");
    sb_append(sb, "    <pre id=\"output\"></pre>\n");
    sb_append(sb, "    <script>\n");
    sb_append(sb, "    const _out = (typeof document !== 'undefined') ? document.getElementById('output') : null;\n");
    sb_append(sb, "    const _origLog = console.log;\n");
    sb_append(sb, "    const _origErr = console.error;\n");
    sb_append(sb, "    console.log = function(...args) {\n");
    sb_append(sb, "        if (_out) _out.textContent += args.join(' ') + '\\n';\n");
    sb_append(sb, "        _origLog.apply(console, args);\n");
    sb_append(sb, "    };\n");
    sb_append(sb, "    console.error = function(...args) {\n");
    sb_append(sb, "        if (_out) _out.textContent += args.join(' ') + '\\n';\n");
    sb_append(sb, "        _origErr.apply(console, args);\n");
    sb_append(sb, "    };\n");
    sb_append(sb, "    if (typeof process === 'undefined') {\n");
    sb_append(sb, "        globalThis.process = { exit(code) { throw new Error('SUB exited with code ' + code); } };\n");
    sb_append(sb, "    }\n\n");
    sb_append(sb, "%s\n", js_code);
    sb_append(sb, "    </script>\n");
    sb_append(sb, "</body>\n</html>\n");

    free(js_code);
    return sb_to_string(sb);
}

static char* generate_windows(ASTNode *ast) {
    /* For Windows, generate standard C console application */
    return generate_c_code(ast);
}

static char* generate_linux(ASTNode *ast) {
    // For Linux, just generate standard C code
    return generate_c_code(ast);
}

static char* generate_macos(ASTNode *ast) {
    // For macOS, generate standard C code (can be enhanced with Cocoa later)
    return generate_c_code(ast);
}

/* Main code generation entry point */
char* codegen_generate(ASTNode *ast, Platform platform) {
    if (!ast) {
        fprintf(stderr, "Error: NULL AST node\n");
        return NULL;
    }
    if (contains_why(ast)) {
        fprintf(stderr, "Error: 'why' provenance is supported by subi only; "
                        "the C backend cannot preserve runtime value history\n");
        return NULL;
    }
    
    switch (platform) {
        case PLATFORM_ANDROID:
            return generate_android(ast);
        case PLATFORM_IOS:
            return generate_ios(ast);
        case PLATFORM_WEB:
            return generate_web(ast);
        case PLATFORM_WINDOWS:
            return generate_windows(ast);
        case PLATFORM_MACOS:
            return generate_macos(ast);
        case PLATFORM_LINUX:
            return generate_linux(ast);
        default:
            fprintf(stderr, "Error: Unknown platform, using C code generation\n");
            return generate_c_code(ast);
    }
}

/* Generate regular C code */
char* codegen_generate_c(ASTNode *ast, Platform platform) {
    (void)platform;
    return generate_c_code(ast);
}
