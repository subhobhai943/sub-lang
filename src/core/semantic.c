/* ========================================
   SUB Language Semantic Analyzer
   File: semantic.c
   ======================================== */

#define _GNU_SOURCE
#include "sub_compiler.h"
#include "type_system.h"
#include "windows_compat.h"

// Error tracking for semantic_analyze return value
static int g_semantic_error_count = 0;

// Semantic error reporting wrappers that track error count
static void semantic_report_error_ex(const char *msg, int line, int col, int span_len, const char *help) {
    g_semantic_error_count++;
    if (col > 0) {
        fprintf(stderr, "[line %d, col %d] Semantic error: %s\n", line, col, msg);
    } else {
        fprintf(stderr, "[line %d] Semantic error: %s\n", line, msg);
    }
    diag_print_snippet(line, col, span_len, help);
}

static void semantic_report_error(const char *msg, int line) {
    semantic_report_error_ex(msg, line, 0, 1, NULL);
}

static void semantic_report_error_with_col(const char *msg, int line, int col) {
    semantic_report_error_ex(msg, line, col, 1, NULL);
}

#define compile_error(msg, line) semantic_report_error(msg, line)
#define compile_error_with_col(msg, line, col) semantic_report_error_with_col(msg, line, col)

#define SEM_HASH_BUCKETS 1024

// Symbol table entry (local) - enhanced with DataType
typedef struct LocalSymbolEntry {
    char *name;
    char *type_str;      
    DataType data_type;  
    DataType return_type;
    DataType *param_types;
    int param_count;
    int scope_level;
    bool is_initialized;
    bool is_constant;
    bool is_function;
    unsigned int bucket;
    struct LocalSymbolEntry *next;
    struct LocalSymbolEntry *hash_next;
} LocalSymbolEntry;

// Symbol table (local) - hash-indexed + scope-ordered chain
typedef struct {
    LocalSymbolEntry *head;
    LocalSymbolEntry *buckets[SEM_HASH_BUCKETS];
    int current_scope;
} LocalSymbolTable;

static unsigned int sem_hash(const char *s) {
    unsigned int h = 2166136261U;
    while (*s) h = (h ^ (unsigned char)*s++) * 16777619U;
    return h & (SEM_HASH_BUCKETS - 1);
}

// Forward declaration
static DataType check_expression_type(ASTNode *node, LocalSymbolTable *table);
static void check_statement_type(ASTNode *node, LocalSymbolTable *table, LocalSymbolEntry *current_function);
/* static DataType get_symbol_type(LocalSymbolTable *table, const char *name); */
/* static void set_symbol_type(LocalSymbolTable *table, const char *name, DataType type); */
static LocalSymbolEntry* lookup_symbol_entry(LocalSymbolTable *table, const char *name);

/* Find the closest matching symbol or builtin name for "did you mean?" hints. */
static const char* find_similar_symbol(LocalSymbolTable *table, const char *name, bool functions_only) {
    if (!name || !name[0]) return NULL;
    size_t len = strlen(name);
    if (len < 2 || len > 48) return NULL;
    int max_dist = (len <= 3) ? 1 : (len <= 6 ? 2 : 3);
    int best_dist = max_dist + 1;
    const char *best = NULL;

    if (table) {
        for (LocalSymbolEntry *e = table->head; e; e = e->next) {
            if (!e->name || strcmp(e->name, name) == 0) continue;
            if (functions_only && !e->is_function) continue;
            int d = sub_edit_distance(name, e->name);
            if (d < best_dist) {
                best_dist = d;
                best = e->name;
            }
        }
    }

    static const char *common_builtins[] = {
        "print", "println", "show", "input", "str", "to_string",
        "int", "float", "bool", "len", "length", "type", "range",
        "abs", "sqrt", "pow", "min", "max", "floor", "ceil", "round",
        "sin", "cos", "tan", "log", "exp",
        "push", "append", "pop", "keys", "values", "contains",
        "split", "join", "trim", "upper", "lower", "replace",
        "substring", "char_at", "ord", "chr", "starts_with", "ends_with", "index_of",
        "read_file", "write_file", "file_exists", "mkdir", "list_dir",
        "env_get", "env_set", "cwd", "exec", "exec_argv",
        "json_parse", "json_stringify", "net_fetch", "net_post",
        "tcp_listen", "tcp_accept", "tls_listen",
        "http_read_request", "http_respond", "http_respond_json",
        "db_open", "db_exec", "db_query", "db_close",
        "sha256", "sha256_file", "time_ms", "sleep_ms", "exit", "assert",
        NULL
    };

    for (int i = 0; common_builtins[i]; i++) {
        if (strcmp(common_builtins[i], name) == 0) continue;
        int d = sub_edit_distance(name, common_builtins[i]);
        if (d < best_dist) {
            best_dist = d;
            best = common_builtins[i];
        }
    }
    return best;
}

// ========================================
// Symbol Table Management
// ========================================

static LocalSymbolTable* create_symbol_table(void) {
    LocalSymbolTable *table = calloc(1, sizeof(LocalSymbolTable));
    if (!table) {
        fprintf(stderr, "Semantic error: Failed to allocate symbol table\n");
        return NULL;
    }
    return table;
}

static LocalSymbolEntry* add_symbol(LocalSymbolTable *table, const char *name, const char *type_str, DataType data_type) {
    if (!table || !name) return NULL;
    LocalSymbolEntry *entry = calloc(1, sizeof(LocalSymbolEntry));
    if (!entry) {
        fprintf(stderr, "Semantic error: Failed to allocate symbol entry\n");
        return NULL;
    }
    entry->name = strdup(name);
    if (!entry->name) {
        free(entry);
        fprintf(stderr, "Semantic error: Failed to allocate symbol name\n");
        return NULL;
    }
    entry->type_str = type_str ? strdup(type_str) : NULL;
    if (type_str && !entry->type_str) {
        free(entry->name);
        free(entry);
        fprintf(stderr, "Semantic error: Failed to allocate symbol type string\n");
        return NULL;
    }
    entry->data_type = data_type;
    entry->return_type = TYPE_UNKNOWN;
    entry->param_types = NULL;
    entry->param_count = 0;
    entry->scope_level = table->current_scope;
    entry->is_initialized = false;
    entry->is_constant = false;
    entry->is_function = false;
    entry->next = table->head;
    table->head = entry;
    unsigned int b = sem_hash(name);
    entry->bucket = b;
    entry->hash_next = table->buckets[b];
    table->buckets[b] = entry;
    return entry;
}

static LocalSymbolEntry* lookup_symbol_entry(LocalSymbolTable *table, const char *name) {
    if (!table || !name) return NULL;
    LocalSymbolEntry *current = table->buckets[sem_hash(name)];
    while (current) {
        if (strcmp(current->name, name) == 0) {
            return current;
        }
        current = current->hash_next;
    }
    return NULL;
}

static LocalSymbolEntry* lookup_symbol(LocalSymbolTable *table, const char *name) {
    return lookup_symbol_entry(table, name);
}

static void free_symbol_table(LocalSymbolTable *table) {
    LocalSymbolEntry *current = table->head;
    while (current) {
        LocalSymbolEntry *next = current->next;
        free(current->name);
        free(current->type_str);
        free(current->param_types);
        free(current);
        current = next;
    }
    free(table);
}

static void enter_scope(LocalSymbolTable *table) {
    if (!table) return;
    table->current_scope++;
}

/* Entries are pushed at the head of both the scope chain and their hash
   bucket, and deeper scopes always exit first, so every leaving entry sits
   at the head of its bucket and unlinks in O(1). */
static void exit_scope(LocalSymbolTable *table) {
    if (!table) return;
    int scope = table->current_scope;
    while (table->head && table->head->scope_level == scope) {
        LocalSymbolEntry *to_remove = table->head;
        table->head = to_remove->next;
        unsigned int b = to_remove->bucket;
        if (table->buckets[b] == to_remove) {
            table->buckets[b] = to_remove->hash_next;
        } else {
            LocalSymbolEntry *prev = table->buckets[b];
            while (prev && prev->hash_next != to_remove) prev = prev->hash_next;
            if (prev) prev->hash_next = to_remove->hash_next;
        }
        free(to_remove->name);
        free(to_remove->type_str);
        free(to_remove->param_types);
        free(to_remove);
    }
    table->current_scope--;
}

// ========================================
// Type Conversion Utilities
// ========================================

static const char* data_type_to_string(DataType type) {
    switch (type) {
        case TYPE_INT: return "int";
        case TYPE_FLOAT: return "float";
        case TYPE_STRING: return "string";
        case TYPE_BOOL: return "bool";
        case TYPE_ARRAY: return "array";
        case TYPE_OBJECT: return "object";
        case TYPE_FUNCTION: return "function";
        case TYPE_NULL: return "null";
        case TYPE_VOID: return "void";
        case TYPE_AUTO: return "auto";
        default: return "unknown";
    }
}

static DataType data_type_from_string(const char *name) {
    if (!name) return TYPE_UNKNOWN;
    if (strcmp(name, "int") == 0) return TYPE_INT;
    if (strcmp(name, "float") == 0) return TYPE_FLOAT;
    if (strcmp(name, "string") == 0) return TYPE_STRING;
    if (strcmp(name, "bool") == 0) return TYPE_BOOL;
    if (strcmp(name, "array") == 0) return TYPE_ARRAY;
    if (strcmp(name, "object") == 0) return TYPE_OBJECT;
    if (strcmp(name, "null") == 0) return TYPE_NULL;
    if (strcmp(name, "void") == 0) return TYPE_VOID;
    if (strcmp(name, "auto") == 0) return TYPE_AUTO;
    return TYPE_UNKNOWN;
}

static bool data_types_are_compatible(DataType expected, DataType actual) {
    if (expected == TYPE_AUTO || actual == TYPE_AUTO) return true;
    if (expected == TYPE_UNKNOWN || actual == TYPE_UNKNOWN) return false;
    if (expected == actual) return true;
    
    // Numeric types are compatible (int can be promoted to float)
    if (expected == TYPE_FLOAT && actual == TYPE_INT) return true;
    if (expected == TYPE_INT && actual == TYPE_FLOAT) return true;
    
    // null is compatible with any type (dynamic typing)
    if (expected == TYPE_NULL || actual == TYPE_NULL) return true;
    
    return false;
}

// ========================================
// Expression Type Checking
// ========================================

static DataType check_expression_type(ASTNode *node, LocalSymbolTable *table) {
    if (!node) return TYPE_UNKNOWN;
    
    DataType left_type, right_type, result_type;
    
    switch (node->type) {
        case AST_LITERAL:
            if (!node->value) {
                compile_error_with_col("Literal has no value", node->line, node->column);
                return TYPE_UNKNOWN;
            }
            
            if (node->data_type == TYPE_STRING) {
                return TYPE_STRING;
            }
            
            if (strcmp(node->value, "true") == 0 || strcmp(node->value, "false") == 0) {
                node->data_type = TYPE_BOOL;
                return TYPE_BOOL;
            }
            
            if (strcmp(node->value, "null") == 0 || strcmp(node->value, "nil") == 0) {
                node->data_type = TYPE_NULL;
                return TYPE_NULL;
            }
            
            // Check if numeric (decimal int/float, 0x hex, 0b bin, 0o oct)
            bool is_float = false;
            if (sub_classify_number_literal(node->value, &is_float, NULL)) {
                node->data_type = is_float ? TYPE_FLOAT : TYPE_INT;
                return node->data_type;
            }
            
            node->data_type = TYPE_STRING;
            return TYPE_STRING;
            
        case AST_IDENTIFIER:
            if (!node->value) {
                compile_error("Identifier has no name", node->line);
                return TYPE_UNKNOWN;
            }
            
            {
                LocalSymbolEntry *entry = lookup_symbol(table, node->value);
                if (!entry) {
                    const char *suggestion = find_similar_symbol(table, node->value, false);
                    char error_msg[256];
                    char help_msg[256];
                    if (suggestion) {
                        snprintf(error_msg, sizeof(error_msg),
                                 "Undefined variable '%s' (did you mean '%s'?)",
                                 node->value, suggestion);
                        snprintf(help_msg, sizeof(help_msg),
                                 "did you mean '%s'?", suggestion);
                        semantic_report_error_ex(error_msg, node->line, node->column,
                                                 (int)strlen(node->value), help_msg);
                    } else {
                        snprintf(error_msg, sizeof(error_msg),
                                 "Undefined variable '%s'", node->value);
                        snprintf(help_msg, sizeof(help_msg),
                                 "declare '%s' with 'let %s = ...' before using it",
                                 node->value, node->value);
                        semantic_report_error_ex(error_msg, node->line, node->column,
                                                 (int)strlen(node->value), help_msg);
                    }
                    return TYPE_UNKNOWN;
                }
                if (!entry->is_initialized) {
                    char error_msg[256];
                    snprintf(error_msg, sizeof(error_msg),
                             "Variable '%s' used before initialization", node->value);
                    semantic_report_error_ex(error_msg, node->line, node->column,
                                             (int)strlen(node->value), NULL);
                }
                
                node->data_type = entry->data_type;
                return entry->data_type;
            }
            
        case AST_BINARY_EXPR:
            if (!node->value) {
                compile_error("Binary expression has no operator", node->line);
                return TYPE_UNKNOWN;
            }
            
            left_type = check_expression_type(node->left, table);
            right_type = check_expression_type(node->right, table);
            
            const char *op = node->value;
            
            // Arithmetic operators
            if (strcmp(op, "+") == 0 || strcmp(op, "-") == 0 ||
                strcmp(op, "*") == 0 || strcmp(op, "/") == 0 ||
                strcmp(op, "%") == 0 || strcmp(op, "**") == 0) {
                
                // String concatenation
                if (strcmp(op, "+") == 0) {
                    if (left_type == TYPE_STRING || right_type == TYPE_STRING) {
                        if (left_type != TYPE_STRING && left_type != TYPE_INT &&
                            left_type != TYPE_FLOAT && left_type != TYPE_BOOL &&
                            left_type != TYPE_AUTO && left_type != TYPE_UNKNOWN &&
                            left_type != TYPE_NULL) {
                            char error_msg[512];
                            snprintf(error_msg, sizeof(error_msg),
                                     "Type error: Cannot convert %s to string for concatenation",
                                     data_type_to_string(left_type));
                            compile_error(error_msg, node->line);
                        }
                        node->data_type = TYPE_STRING;
                        return TYPE_STRING;
                    }
                }
                
                // Numeric operations
                if (left_type == TYPE_INT || left_type == TYPE_FLOAT) {
                    if (right_type == TYPE_INT || right_type == TYPE_FLOAT) {
                        node->data_type = (left_type == TYPE_FLOAT || right_type == TYPE_FLOAT) ? TYPE_FLOAT : TYPE_INT;
                        return node->data_type;
                    }
                }
                
                // If either type is unknown/auto, allow the operation (dynamic typing)
                if (left_type == TYPE_UNKNOWN || left_type == TYPE_AUTO ||
                    right_type == TYPE_UNKNOWN || right_type == TYPE_AUTO) {
                    /* Cannot determine types at compile time; keep unresolved until inference */
                    node->data_type = TYPE_AUTO;
                    return TYPE_AUTO;
                }
                
                // Type mismatch for arithmetic
                char error_msg[512];
                snprintf(error_msg, sizeof(error_msg),
                         "Type error: Cannot apply operator '%s' to %s and %s",
                         op, data_type_to_string(left_type), data_type_to_string(right_type));
                compile_error(error_msg, node->line);
                node->data_type = TYPE_UNKNOWN;
                return TYPE_UNKNOWN;
            }
            
            // Comparison operators
            if (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
                strcmp(op, "<") == 0 || strcmp(op, ">") == 0 ||
                strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0) {
                
                // String comparison
                if (left_type == TYPE_STRING && right_type == TYPE_STRING) {
                    node->data_type = TYPE_BOOL;
                    return TYPE_BOOL;
                }
                
                // Numeric comparison
                if ((left_type == TYPE_INT || left_type == TYPE_FLOAT) &&
                    (right_type == TYPE_INT || right_type == TYPE_FLOAT)) {
                    node->data_type = TYPE_BOOL;
                    return TYPE_BOOL;
                }
                
                // Auto/unknown types - allow comparison (dynamic typing)
                if (left_type == TYPE_UNKNOWN || left_type == TYPE_AUTO ||
                    right_type == TYPE_UNKNOWN || right_type == TYPE_AUTO) {
                    node->data_type = TYPE_BOOL;
                    return TYPE_BOOL;
                }
                
                // Null comparison - allow comparing anything with null
                if (left_type == TYPE_NULL || right_type == TYPE_NULL) {
                    node->data_type = TYPE_BOOL;
                    return TYPE_BOOL;
                }
                
                // Bool comparison
                if (left_type == TYPE_BOOL && right_type == TYPE_BOOL) {
                    node->data_type = TYPE_BOOL;
                    return TYPE_BOOL;
                }
                
                // Type mismatch for comparison
                char error_msg[512];
                snprintf(error_msg, sizeof(error_msg),
                         "Type error: Cannot compare %s with %s",
                         data_type_to_string(left_type), data_type_to_string(right_type));
                compile_error(error_msg, node->line);
                node->data_type = TYPE_UNKNOWN;
                return TYPE_UNKNOWN;
            }
            
            // Logical operators
            if (strcmp(op, "&&") == 0 || strcmp(op, "||") == 0 ||
                strcmp(op, "and") == 0 || strcmp(op, "or") == 0) {
                
                if (left_type != TYPE_BOOL && left_type != TYPE_UNKNOWN && left_type != TYPE_AUTO) {
                    char error_msg[512];
                    snprintf(error_msg, sizeof(error_msg),
                             "Type error: Logical operator '%s' requires boolean, got %s on left side",
                             op, data_type_to_string(left_type));
                    compile_error(error_msg, node->line);
                }
                
                if (right_type != TYPE_BOOL && right_type != TYPE_UNKNOWN && right_type != TYPE_AUTO) {
                    char error_msg[512];
                    snprintf(error_msg, sizeof(error_msg),
                             "Type error: Logical operator '%s' requires boolean, got %s on right side",
                             op, data_type_to_string(right_type));
                    compile_error(error_msg, node->line);
                }
                
                node->data_type = TYPE_BOOL;
                return TYPE_BOOL;
            }
            
            // Bitwise operators (int only)
            if (strcmp(op, "&") == 0 || strcmp(op, "|") == 0 ||
                strcmp(op, "^") == 0 || strcmp(op, "<<") == 0 ||
                strcmp(op, ">>") == 0) {
                if (left_type == TYPE_INT && right_type == TYPE_INT) {
                    node->data_type = TYPE_INT;
                    return TYPE_INT;
                }
                if (left_type == TYPE_UNKNOWN || left_type == TYPE_AUTO ||
                    right_type == TYPE_UNKNOWN || right_type == TYPE_AUTO) {
                    node->data_type = TYPE_AUTO;
                    return TYPE_AUTO;
                }
                char error_msg[512];
                snprintf(error_msg, sizeof(error_msg),
                         "Type error: Bitwise operator '%s' requires integer types, got %s and %s",
                         op, data_type_to_string(left_type), data_type_to_string(right_type));
                compile_error(error_msg, node->line);
                node->data_type = TYPE_UNKNOWN;
                return TYPE_UNKNOWN;
            }

            // Compound assignment operators (binary expression context)
            if (strcmp(op, "+=") == 0 || strcmp(op, "-=") == 0 ||
                strcmp(op, "*=") == 0 || strcmp(op, "/=") == 0 ||
                strcmp(op, "%=") == 0 || strcmp(op, "**=") == 0) {
                if (strcmp(op, "+=") == 0 && left_type == TYPE_STRING) {
                    node->data_type = TYPE_STRING;
                    return TYPE_STRING;
                }
                if (left_type == TYPE_INT || left_type == TYPE_FLOAT) {
                    if (right_type == TYPE_INT || right_type == TYPE_FLOAT) {
                        node->data_type = (left_type == TYPE_FLOAT || right_type == TYPE_FLOAT) ? TYPE_FLOAT : TYPE_INT;
                        return node->data_type;
                    }
                }
                if (left_type == TYPE_UNKNOWN || left_type == TYPE_AUTO ||
                    right_type == TYPE_UNKNOWN || right_type == TYPE_AUTO) {
                    node->data_type = TYPE_AUTO;
                    return TYPE_AUTO;
                }
                char error_msg[512];
                snprintf(error_msg, sizeof(error_msg),
                         "Type error: Cannot apply compound operator '%s' to %s and %s",
                         op, data_type_to_string(left_type), data_type_to_string(right_type));
                compile_error(error_msg, node->line);
                node->data_type = TYPE_UNKNOWN;
                return TYPE_UNKNOWN;
            }
            if (strcmp(op, "&=") == 0 || strcmp(op, "|=") == 0 ||
                strcmp(op, "^=") == 0 || strcmp(op, "<<=") == 0 ||
                strcmp(op, ">>=") == 0) {
                if ((left_type == TYPE_INT || left_type == TYPE_UNKNOWN || left_type == TYPE_AUTO) &&
                    (right_type == TYPE_INT || right_type == TYPE_UNKNOWN || right_type == TYPE_AUTO)) {
                    node->data_type = TYPE_INT;
                    return TYPE_INT;
                }
                char error_msg[512];
                snprintf(error_msg, sizeof(error_msg),
                         "Type error: Bitwise compound operator '%s' requires integer types, got %s and %s",
                         op, data_type_to_string(left_type), data_type_to_string(right_type));
                compile_error(error_msg, node->line);
                node->data_type = TYPE_UNKNOWN;
                return TYPE_UNKNOWN;
            }

            compile_error("Unknown binary operator", node->line);
            node->data_type = TYPE_UNKNOWN;
            return TYPE_UNKNOWN;
            
        case AST_UNARY_EXPR:
            if (!node->value) {
                compile_error("Unary expression has no operator", node->line);
                return TYPE_UNKNOWN;
            }
            
            right_type = check_expression_type(node->right ? node->right : node->left, table);
            
            if (strcmp(node->value, "!") == 0 || strcmp(node->value, "not") == 0) {
                if (right_type != TYPE_BOOL && right_type != TYPE_UNKNOWN && right_type != TYPE_AUTO) {
                    char error_msg[512];
                    snprintf(error_msg, sizeof(error_msg),
                             "Type error: Logical NOT requires boolean, got %s",
                             data_type_to_string(right_type));
                    compile_error(error_msg, node->line);
                }
                node->data_type = TYPE_BOOL;
                return TYPE_BOOL;
            }
            
            if (strcmp(node->value, "-") == 0 || strcmp(node->value, "+") == 0) {
                if (right_type != TYPE_INT && right_type != TYPE_FLOAT && right_type != TYPE_UNKNOWN && right_type != TYPE_AUTO) {
                    char error_msg[512];
                    snprintf(error_msg, sizeof(error_msg),
                             "Type error: Unary %s requires numeric type, got %s",
                             node->value,
                             data_type_to_string(right_type));
                    compile_error(error_msg, node->line);
                }
                node->data_type = right_type;
                return right_type;
            }

            if (strcmp(node->value, "++") == 0 || strcmp(node->value, "--") == 0 ||
                strcmp(node->value, "post++") == 0 || strcmp(node->value, "post--") == 0) {
                node->data_type = (right_type != TYPE_UNKNOWN) ? right_type : TYPE_INT;
                return node->data_type;
            }
            
            // Bitwise NOT (int only)
            if (strcmp(node->value, "~") == 0) {
                if (right_type != TYPE_INT && right_type != TYPE_UNKNOWN && right_type != TYPE_AUTO) {
                    char error_msg[512];
                    snprintf(error_msg, sizeof(error_msg),
                             "Type error: Bitwise NOT requires integer type, got %s",
                             data_type_to_string(right_type));
                    compile_error(error_msg, node->line);
                }
                node->data_type = TYPE_INT;
                return TYPE_INT;
            }

            node->data_type = right_type;
            return right_type;
            
        case AST_CALL_EXPR:
            if (!node->value && (!node->left || node->left->type != AST_IDENTIFIER)) {
                node->data_type = TYPE_UNKNOWN;
                return TYPE_UNKNOWN;
            }
            {
                const char *fn_name = node->value ? node->value : node->left->value;
                
                /* Handle builtin functions */
                if (fn_name && (strcmp(fn_name, "print") == 0 || strcmp(fn_name, "println") == 0 ||
                                 strcmp(fn_name, "show") == 0 || strcmp(fn_name, "eprint") == 0 ||
                                 strcmp(fn_name, "eprintln") == 0)) {
                    /* print() is a builtin - type-check its arguments */
                    for (int i = 0; i < node->child_count; i++) {
                        check_expression_type(node->children[i], table);
                    }
                    node->data_type = TYPE_VOID;
                    return TYPE_VOID;
                }
                if (fn_name && (strcmp(fn_name, "input") == 0 || strcmp(fn_name, "chr") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_STRING;
                    return TYPE_STRING;
                }
                if (fn_name && (strcmp(fn_name, "len") == 0 || strcmp(fn_name, "int") == 0 ||
                                strcmp(fn_name, "sizeof") == 0 ||
                                strcmp(fn_name, "ord") == 0 ||
                                strcmp(fn_name, "net_download") == 0 ||
                                strcmp(fn_name, "write_file") == 0 ||
                                strcmp(fn_name, "append_file") == 0 ||
                                strcmp(fn_name, "write_bytes") == 0 ||
                                strcmp(fn_name, "gc_collect") == 0 ||
                                strcmp(fn_name, "gc_threshold") == 0 ||
                                strcmp(fn_name, "tcp_listen") == 0 ||
                                strcmp(fn_name, "tcp_accept") == 0 ||
                                strcmp(fn_name, "tcp_connect") == 0 ||
                                strcmp(fn_name, "tcp_write") == 0 ||
                                strcmp(fn_name, "tcp_port") == 0 ||
                                strcmp(fn_name, "http_send_response") == 0 ||
                                strcmp(fn_name, "http_respond") == 0 ||
                                strcmp(fn_name, "tls_listen") == 0 ||
                                strcmp(fn_name, "tls_accept") == 0 ||
                                strcmp(fn_name, "tls_connect") == 0 ||
                                strcmp(fn_name, "tls_write") == 0 ||
                                strcmp(fn_name, "tls_port") == 0 ||
                                strcmp(fn_name, "https_send_response") == 0 ||
                                strcmp(fn_name, "https_respond") == 0 ||
                                strcmp(fn_name, "db_open") == 0 ||
                                strcmp(fn_name, "sqlite_open") == 0 ||
                                strcmp(fn_name, "pg_connect") == 0 ||
                                strcmp(fn_name, "time_ms") == 0 ||
                                strcmp(fn_name, "ffi_open") == 0 ||
                                strcmp(fn_name, "ffi_sym") == 0 ||
                                strcmp(fn_name, "ffi_call_int") == 0 ||
                                strcmp(fn_name, "ffi_alloc") == 0 ||
                                strcmp(fn_name, "ffi_write_bytes") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_INT;
                    return TYPE_INT;
                }
                if (fn_name && (strcmp(fn_name, "str") == 0 || strcmp(fn_name, "type") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_STRING;
                    return TYPE_STRING;
                }
                if (fn_name && strcmp(fn_name, "read_file") == 0) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_STRING;
                    return TYPE_STRING;
                }
                if (fn_name && (strcmp(fn_name, "sha256") == 0 ||
                                strcmp(fn_name, "sha256_file") == 0 ||
                                strcmp(fn_name, "cwd") == 0 ||
                                strcmp(fn_name, "hmac_sha256") == 0 ||
                                strcmp(fn_name, "fast_backend") == 0 ||
                                strcmp(fn_name, "fast_base64_encode") == 0 ||
                                strcmp(fn_name, "fast_base64_decode") == 0 ||
                                strcmp(fn_name, "fast_hex_encode") == 0 ||
                                strcmp(fn_name, "fast_hex_decode") == 0 ||
                                strcmp(fn_name, "fast_url_encode") == 0 ||
                                strcmp(fn_name, "fast_url_decode") == 0 ||
                                strcmp(fn_name, "tls_version") == 0 ||
                                strcmp(fn_name, "tls_last_error") == 0 ||
                                strcmp(fn_name, "tls_read") == 0 ||
                                strcmp(fn_name, "tls_peer") == 0 ||
                                strcmp(fn_name, "db_sqlite_version") == 0 ||
                                strcmp(fn_name, "db_last_error") == 0 ||
                                strcmp(fn_name, "db_driver") == 0 ||
                                strcmp(fn_name, "fingerprint") == 0 ||
                                strcmp(fn_name, "foreign_type") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_STRING;
                    return TYPE_STRING;
                }
                if (fn_name && (strcmp(fn_name, "file_exists") == 0 ||
                                strcmp(fn_name, "is_dir") == 0 ||
                                strcmp(fn_name, "mkdir") == 0 ||
                                strcmp(fn_name, "remove") == 0 ||
                                strcmp(fn_name, "rename") == 0 ||
                                strcmp(fn_name, "chmod") == 0 ||
                                strcmp(fn_name, "has_key") == 0 ||
                                strcmp(fn_name, "is_frozen") == 0 ||
                                strcmp(fn_name, "undo") == 0 ||
                                strcmp(fn_name, "redo") == 0 ||
                                strcmp(fn_name, "tcp_close") == 0 ||
                                strcmp(fn_name, "tls_available") == 0 ||
                                strcmp(fn_name, "tls_close") == 0 ||
                                strcmp(fn_name, "db_sqlite_available") == 0 ||
                                strcmp(fn_name, "db_close") == 0 ||
                                strcmp(fn_name, "db_begin") == 0 ||
                                strcmp(fn_name, "db_commit") == 0 ||
                                strcmp(fn_name, "db_rollback") == 0 ||
                                strcmp(fn_name, "ffi_close") == 0 ||
                                strcmp(fn_name, "foreign_install") == 0 ||
                                strcmp(fn_name, "foreign_bind") == 0 ||
                                strcmp(fn_name, "ct_equal") == 0 ||
                                strcmp(fn_name, "json_valid") == 0 ||
                                strcmp(fn_name, "regex_match") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_BOOL;
                    return TYPE_BOOL;
                }
                if (fn_name && (strcmp(fn_name, "vec_dot") == 0 ||
                                strcmp(fn_name, "vec_norm") == 0 ||
                                strcmp(fn_name, "vec_cosine") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_FLOAT;
                    return TYPE_FLOAT;
                }
                if (fn_name && (strcmp(fn_name, "list_dir") == 0 ||
                                strcmp(fn_name, "read_bytes") == 0 ||
                                strcmp(fn_name, "fast_sort") == 0 ||
                                strcmp(fn_name, "vec_softmax") == 0 ||
                                strcmp(fn_name, "matmul") == 0 ||
                                strcmp(fn_name, "diff") == 0 ||
                                strcmp(fn_name, "guards") == 0 ||
                                strcmp(fn_name, "history") == 0 ||
                                strcmp(fn_name, "db_query") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_ARRAY;
                    return TYPE_ARRAY;
                }
                if (fn_name && (strcmp(fn_name, "snapshot") == 0 ||
                                strcmp(fn_name, "restore") == 0 ||
                                strcmp(fn_name, "guard") == 0 ||
                                strcmp(fn_name, "freeze") == 0 ||
                                strcmp(fn_name, "timeline") == 0 ||
                                strcmp(fn_name, "ffi_call") == 0 ||
                                strcmp(fn_name, "foreign_import") == 0 ||
                                strcmp(fn_name, "foreign_eval") == 0 ||
                                strcmp(fn_name, "foreign_call") == 0 ||
                                strcmp(fn_name, "foreign_new") == 0 ||
                                strcmp(fn_name, "foreign_call_c") == 0 ||
                                strcmp(fn_name, "foreign_rust_crate") == 0 ||
                                strcmp(fn_name, "fast_runtime_info") == 0 ||
                                strcmp(fn_name, "fast_http_parse") == 0 ||
                                strcmp(fn_name, "regex_find") == 0 ||
                                strcmp(fn_name, "vec_stats") == 0 ||
                                strcmp(fn_name, "kw") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_AUTO;
                    return TYPE_AUTO;
                }
                if (fn_name && strcmp(fn_name, "env") == 0) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_STRING;
                    return TYPE_STRING;
                }
                if (fn_name && strcmp(fn_name, "args") == 0) {
                    node->data_type = TYPE_ARRAY;
                    return TYPE_ARRAY;
                }
                if (fn_name && (strcmp(fn_name, "object_keys") == 0 ||
                                strcmp(fn_name, "keys") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_ARRAY;
                    return TYPE_ARRAY;
                }
                if (fn_name && (strcmp(fn_name, "exec") == 0 ||
                                strcmp(fn_name, "exec_argv") == 0 ||
                                strcmp(fn_name, "gc_stats") == 0 ||
                                strcmp(fn_name, "http_read_request") == 0 ||
                                strcmp(fn_name, "tls_info") == 0 ||
                                strcmp(fn_name, "https_read_request") == 0 ||
                                strcmp(fn_name, "https_request") == 0 ||
                                strcmp(fn_name, "https_download") == 0 ||
                                strcmp(fn_name, "db_exec") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_OBJECT;
                    return TYPE_OBJECT;
                }
                if (fn_name && (strcmp(fn_name, "exit") == 0 ||
                                strcmp(fn_name, "sleep_ms") == 0 ||
                                strcmp(fn_name, "ffi_call_void") == 0 ||
                                strcmp(fn_name, "ffi_free") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_VOID;
                    return TYPE_VOID;
                }
                if (fn_name && (strcmp(fn_name, "float") == 0 ||
                                strcmp(fn_name, "ffi_call_float") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_FLOAT;
                    return TYPE_FLOAT;
                }
                if (fn_name && strcmp(fn_name, "range") == 0) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_ARRAY;
                    return TYPE_ARRAY;
                }
                /* sqrt always widens to a float. */
                if (fn_name && strcmp(fn_name, "sqrt") == 0) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_FLOAT;
                    return TYPE_FLOAT;
                }
                /* abs/min/max keep the shape of their arguments: abs of an
                   int is an int. Typing them as float made every backend
                   declare `let m = min(3, 9)` as a double. */
                if (fn_name && (strcmp(fn_name, "abs") == 0 ||
                                strcmp(fn_name, "min") == 0 ||
                                strcmp(fn_name, "max") == 0)) {
                    DataType t = TYPE_UNKNOWN;
                    for (int i = 0; i < node->child_count; i++) {
                        DataType a = check_expression_type(node->children[i], table);
                        if (a == TYPE_FLOAT || t == TYPE_FLOAT) t = TYPE_FLOAT;
                        else if (t == TYPE_UNKNOWN) t = a;
                    }
                    if (t != TYPE_FLOAT) t = TYPE_INT;
                    node->data_type = t;
                    return t;
                }
                /* Math built-ins returning int */
                if (fn_name && (strcmp(fn_name, "floor") == 0 || strcmp(fn_name, "ceil") == 0 ||
                                strcmp(fn_name, "round") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_INT;
                    return TYPE_INT;
                }
                /* String built-ins. upper/lower/replace/substring exist as
                   methods but were missing here, so calling them in function
                   form failed with "Undefined function". */
                if (fn_name && (strcmp(fn_name, "trim") == 0 || strcmp(fn_name, "char_at") == 0 ||
                                strcmp(fn_name, "join") == 0 || strcmp(fn_name, "to_string") == 0 ||
                                strcmp(fn_name, "upper") == 0 || strcmp(fn_name, "lower") == 0 ||
                                strcmp(fn_name, "replace") == 0 || strcmp(fn_name, "substring") == 0 ||
                                /* Networking builtins return the response body. */
                                strcmp(fn_name, "net_fetch") == 0 ||
                                strcmp(fn_name, "net_post") == 0 ||
                                strcmp(fn_name, "tcp_read") == 0 ||
                                strcmp(fn_name, "tcp_peer") == 0 ||
                                strcmp(fn_name, "ffi_error") == 0 ||
                                strcmp(fn_name, "ffi_call_str") == 0 ||
                                strcmp(fn_name, "ffi_read_str") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_STRING;
                    return TYPE_STRING;
                }
                /* `contains` answers a question, so it is a bool rather
                   than a string -- typing it with the group above made every
                   statically typed backend declare `let hit = contains(s, x)`
                   as a string and then compare it to `true`. */
                if (fn_name && strcmp(fn_name, "contains") == 0) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_BOOL;
                    return TYPE_BOOL;
                }
                /* split() hands back the pieces, not a string. */
                if (fn_name && strcmp(fn_name, "split") == 0) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_ARRAY;
                    return TYPE_ARRAY;
                }
                /* Array mutation built-ins */
                if (fn_name && (strcmp(fn_name, "push") == 0 || strcmp(fn_name, "append") == 0)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_VOID;
                    return TYPE_VOID;
                }
                if (fn_name && strcmp(fn_name, "pop") == 0) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_AUTO;
                    return TYPE_AUTO;
                }
                
                LocalSymbolEntry *entry = lookup_symbol(table, fn_name);
                if (entry && !entry->is_function &&
                    (entry->data_type == TYPE_AUTO || entry->data_type == TYPE_FUNCTION)) {
                    for (int i = 0; i < node->child_count; i++)
                        check_expression_type(node->children[i], table);
                    node->data_type = TYPE_AUTO;
                    return TYPE_AUTO;
                }
                if (!entry || !entry->is_function) {
                    const char *suggestion = fn_name ? find_similar_symbol(table, fn_name, true) : NULL;
                    char error_msg[256];
                    char help_msg[256];
                    int span = fn_name ? (int)strlen(fn_name) : 1;
                    if (suggestion) {
                        snprintf(error_msg, sizeof(error_msg),
                                 "Undefined function '%s' (did you mean '%s'?)",
                                 fn_name, suggestion);
                        snprintf(help_msg, sizeof(help_msg),
                                 "did you mean '%s'?", suggestion);
                        semantic_report_error_ex(error_msg, node->line, node->column, span, help_msg);
                    } else {
                        snprintf(error_msg, sizeof(error_msg),
                                 "Undefined function '%s'", fn_name ? fn_name : "<anonymous>");
                        semantic_report_error_ex(error_msg, node->line, node->column, span, NULL);
                    }
                    node->data_type = TYPE_UNKNOWN;
                    return TYPE_UNKNOWN;
                }

                if (entry->param_count >= 0 && entry->param_types) {
                    if (node->child_count != entry->param_count) {
                        char error_msg[256];
                        snprintf(error_msg, sizeof(error_msg),
                                 "Function '%s' expects %d arguments, got %d",
                                 fn_name, entry->param_count, node->child_count);
                        semantic_report_error_ex(error_msg, node->line, node->column,
                                                 fn_name ? (int)strlen(fn_name) : 1, NULL);
                    } else {
                        for (int i = 0; i < node->child_count; i++) {
                            DataType arg_type = check_expression_type(node->children[i], table);
                            DataType param_type = entry->param_types[i];
                            if (param_type != TYPE_UNKNOWN && param_type != TYPE_AUTO &&
                                !data_types_are_compatible(param_type, arg_type) &&
                                arg_type != TYPE_UNKNOWN) {
                                char error_msg[512];
                                snprintf(error_msg, sizeof(error_msg),
                                         "Type error: Argument %d to '%s' expects %s, got %s",
                                         i + 1, fn_name,
                                         data_type_to_string(param_type),
                                         data_type_to_string(arg_type));
                                semantic_report_error_ex(error_msg,
                                                         node->children[i]->line ? node->children[i]->line : node->line,
                                                         node->children[i]->column ? node->children[i]->column : node->column,
                                                         1, NULL);
                            }
                        }
                    }
                } else {
                    for (int i = 0; i < node->child_count; i++) {
                        check_expression_type(node->children[i], table);
                    }
                }

                node->data_type = entry->return_type != TYPE_UNKNOWN ? entry->return_type : TYPE_AUTO;
                return node->data_type;
            }
            
        case AST_ARRAY_LITERAL:
            node->data_type = TYPE_ARRAY;
            if (node->child_count > 0 && node->children) {
                for (int i = 0; i < node->child_count; i++) {
                    check_expression_type(node->children[i], table);
                }
            }
            return TYPE_ARRAY;
            
        case AST_OBJECT_LITERAL:
            node->data_type = TYPE_OBJECT;
            if (node->children) {
                for (int i = 0; i < node->child_count; i++) {
                    ASTNode *pair = node->children[i];
                    if (pair && pair->right) {
                        check_expression_type(pair->right, table);
                    }
                }
            }
            return TYPE_OBJECT;
            
        case AST_ARRAY_ACCESS:
            left_type = check_expression_type(node->left, table);
            right_type = check_expression_type(node->right, table);
            
            if (left_type != TYPE_ARRAY && left_type != TYPE_STRING && left_type != TYPE_OBJECT &&
                left_type != TYPE_UNKNOWN && left_type != TYPE_AUTO) {
                char error_msg[512];
                snprintf(error_msg, sizeof(error_msg),
                         "Type error: Cannot index into non-array type %s",
                         data_type_to_string(left_type));
                compile_error(error_msg, node->line);
            }
            
            if (left_type == TYPE_OBJECT) {
                if (right_type != TYPE_STRING && right_type != TYPE_UNKNOWN && right_type != TYPE_AUTO) {
                    char error_msg[512];
                    snprintf(error_msg, sizeof(error_msg),
                             "Type error: Object key must be string, got %s",
                             data_type_to_string(right_type));
                    compile_error(error_msg, node->line);
                }
            } else if (left_type == TYPE_ARRAY || left_type == TYPE_STRING) {
                if (right_type != TYPE_INT && right_type != TYPE_UNKNOWN && right_type != TYPE_AUTO) {
                    char error_msg[512];
                    snprintf(error_msg, sizeof(error_msg),
                             "Type error: Array index must be integer, got %s",
                             data_type_to_string(right_type));
                    compile_error(error_msg, node->line);
                }
            }
            
            node->data_type = (left_type == TYPE_STRING) ? TYPE_STRING : TYPE_AUTO;
            return node->data_type;
            
        case AST_MEMBER_ACCESS:
            if (node->left) {
                check_expression_type(node->left, table);
            }
            if (node->value && strcmp(node->value, "length") == 0) {
                node->data_type = TYPE_INT;
                return TYPE_INT;
            }
            if (node->value && strcmp(node->value, "new") == 0) {
                node->data_type = TYPE_OBJECT;
                return TYPE_OBJECT;
            }
            // Object property access
            node->data_type = TYPE_AUTO;
            return TYPE_AUTO;
            
        case AST_TERNARY_EXPR:
            if (!node->condition) {
                compile_error("Ternary expression missing condition", node->line);
                return TYPE_UNKNOWN;
            }
            
            result_type = check_expression_type(node->condition, table);
            if (result_type != TYPE_BOOL && result_type != TYPE_UNKNOWN) {
                char error_msg[512];
                snprintf(error_msg, sizeof(error_msg),
                         "Type error: Ternary condition must be boolean, got %s",
                         data_type_to_string(result_type));
                compile_error(error_msg, node->line);
            }
            
            left_type = check_expression_type(node->left, table);
            right_type = check_expression_type(node->right, table);
            
            if (!data_types_are_compatible(left_type, right_type) && 
                left_type != TYPE_UNKNOWN && right_type != TYPE_UNKNOWN) {
                char error_msg[512];
                snprintf(error_msg, sizeof(error_msg),
                         "Type error: Ternary branches have incompatible types %s and %s",
                         data_type_to_string(left_type), data_type_to_string(right_type));
                compile_error(error_msg, node->line);
            }
            
            node->data_type = left_type;
            return left_type;
            
        default:
            node->data_type = TYPE_UNKNOWN;
            return TYPE_UNKNOWN;
    }
}

// ========================================
// Statement Type Checking
// ========================================

/* What `for x in <collection>` binds x to.

   Iterating a string yields its characters and a range yields integers; an
   array yields whatever it holds, which is only knowable here for a literal
   and for split(), the one builtin that builds an array of something other
   than numbers. Anything else answers TYPE_AUTO -- "not known" -- because the
   alternative, assuming int, reported `for w in split(s, ",")` as an integer
   and every use of w as a type error. */
static DataType loop_element_type(ASTNode *collection) {
    if (!collection) return TYPE_AUTO;

    if (collection->type == AST_RANGE_EXPR) return TYPE_INT;

    if (collection->data_type == TYPE_STRING ||
        (collection->type == AST_LITERAL && collection->value &&
         !isdigit((unsigned char)collection->value[0])))
        return TYPE_STRING;

    if (collection->type == AST_ARRAY_LITERAL) {
        DataType t = TYPE_AUTO;
        for (int i = 0; i < collection->child_count; i++) {
            ASTNode *e = collection->children[i];
            if (!e || e->data_type == TYPE_UNKNOWN) return TYPE_AUTO;
            if (t == TYPE_AUTO) t = e->data_type;
            else if (t != e->data_type) return TYPE_AUTO;
        }
        return t;
    }

    if (collection->type == AST_CALL_EXPR) {
        const char *fn = collection->value;
        if (!fn && collection->left && collection->left->type == AST_MEMBER_ACCESS)
            fn = collection->left->value;
        if (fn && (strcmp(fn, "split") == 0 || strcmp(fn, "list_dir") == 0 ||
                   strcmp(fn, "keys") == 0 || strcmp(fn, "object_keys") == 0 ||
                   strcmp(fn, "args") == 0)) return TYPE_STRING;
        if (fn && (strcmp(fn, "range") == 0 || strcmp(fn, "read_bytes") == 0)) return TYPE_INT;
    }

    return TYPE_AUTO;
}

/* Register top-level function/class signatures before bodies are checked so
   mutually recursive functions and forward-referenced classes resolve. */
static LocalSymbolEntry* register_function_symbol(LocalSymbolTable *table, ASTNode *node) {
    if (!table || !node || !node->value) return NULL;
    LocalSymbolEntry *func_entry = lookup_symbol_entry(table, node->value);
    if (func_entry && func_entry->scope_level == table->current_scope && func_entry->is_function) {
        return func_entry;
    }
    func_entry = add_symbol(table, node->value, "function", TYPE_FUNCTION);
    if (!func_entry) return NULL;
    func_entry->is_function = true;
    func_entry->is_initialized = true;
    DataType ret_t = node->data_type != TYPE_UNKNOWN ? node->data_type : TYPE_UNKNOWN;
    if (ret_t == TYPE_UNKNOWN && node->metadata) {
        ret_t = data_type_from_string(node->metadata);
    }
    func_entry->return_type = ret_t;
    func_entry->param_count = node->child_count;
    if (node->child_count > 0) {
        func_entry->param_types = calloc(node->child_count, sizeof(DataType));
        if (!func_entry->param_types) {
            compile_error("Failed to allocate function parameter types", node->line);
        }
    }
    for (int i = 0; i < node->child_count; i++) {
        ASTNode *param = node->children[i];
        DataType param_type = param ? param->data_type : TYPE_UNKNOWN;
        if (param && param_type == TYPE_UNKNOWN && param->metadata) {
            param_type = data_type_from_string(param->metadata);
        }
        if (func_entry->param_types) {
            func_entry->param_types[i] = param_type;
        }
    }
    return func_entry;
}

static void predeclare_program_symbols(ASTNode *program, LocalSymbolTable *table) {
    if (!program || !table) return;
    ASTNode *stmt = program->body ? program->body : (program->children ? program->children[0] : NULL);
    while (stmt) {
        if (stmt->type == AST_FUNCTION_DECL) {
            register_function_symbol(table, stmt);
        } else if (stmt->type == AST_FFI_DECL) {
            for (int i = 0; i < stmt->child_count; i++) {
                if (stmt->children[i] && stmt->children[i]->type == AST_FUNCTION_DECL) {
                    register_function_symbol(table, stmt->children[i]);
                }
            }
        } else if (stmt->type == AST_CLASS_DECL && stmt->value) {
            LocalSymbolEntry *cls = lookup_symbol_entry(table, stmt->value);
            if (!cls || cls->scope_level != table->current_scope) {
                cls = add_symbol(table, stmt->value, "class", TYPE_OBJECT);
                if (cls) cls->is_initialized = true;
            }
        }
        stmt = stmt->next;
    }
}

static void check_statement_type(ASTNode *node, LocalSymbolTable *table, LocalSymbolEntry *current_function) {
    if (!node) return;
    
    DataType expr_type;
    LocalSymbolEntry *entry;
    
    switch (node->type) {
        case AST_VAR_DECL:
        case AST_CONST_DECL:
            if (!node->value) {
                compile_error("Variable declaration missing name", node->line);
                return;
            }
            
            entry = lookup_symbol_entry(table, node->value);
            if (entry && entry->scope_level == table->current_scope) {
                char error_msg[256];
                snprintf(error_msg, sizeof(error_msg),
                         "Variable '%s' already declared in this scope",
                         node->value);
                compile_error(error_msg, node->line);
                return;
            }
            
            // Add symbol to table
            bool has_explicit = (node->metadata != NULL || node->explicit_type);
            DataType declared = node->data_type != TYPE_UNKNOWN ? node->data_type : TYPE_AUTO;
            if (declared == TYPE_AUTO && node->metadata) {
                DataType meta_dt = data_type_from_string(node->metadata);
                if (meta_dt != TYPE_UNKNOWN) declared = meta_dt;
            }
            add_symbol(table, node->value, NULL, declared);
            
            // Check initializer if present
            if (node->right) {
                expr_type = check_expression_type(node->right, table);
                
                // Update the symbol's type (unless explicitly annotated)
                entry = lookup_symbol_entry(table, node->value);
                if (entry) {
                    if (has_explicit && declared != TYPE_AUTO) {
                        if (!data_types_are_compatible(declared, expr_type) &&
                            expr_type != TYPE_UNKNOWN) {
                            char error_msg[512];
                            snprintf(error_msg, sizeof(error_msg),
                                     "Type error: Cannot initialize %s variable '%s' with %s",
                                     data_type_to_string(declared), node->value,
                                     data_type_to_string(expr_type));
                            compile_error(error_msg, node->line);
                        }
                        entry->data_type = declared;
                        node->data_type = declared;
                    } else {
                        DataType init_type = (expr_type == TYPE_UNKNOWN) ? TYPE_AUTO : expr_type;
                        entry->data_type = init_type;
                        node->data_type = init_type;
                    }
                    entry->is_initialized = true;
                    entry->is_constant = (node->type == AST_CONST_DECL);
                }
            } else if (node->type == AST_CONST_DECL) {
                compile_error("Const declaration requires initializer", node->line);
            }
            break;
            
        case AST_ASSIGN_STMT:
            if (!node->left) {
                compile_error("Assignment missing target", node->line);
                return;
            }

            if (node->left->type == AST_IDENTIFIER) {
                entry = lookup_symbol(table, node->left->value);
                if (!entry) {
                    entry = add_symbol(table, node->left->value, NULL, TYPE_AUTO);
                    if (entry) {
                        entry->is_initialized = true;
                    }
                    node->type = AST_VAR_DECL;
                    node->value = strdup(node->left->value);
                    node->left = NULL;
                    if (node->right) {
                        expr_type = check_expression_type(node->right, table);
                        if (entry) {
                            entry->data_type = expr_type;
                            node->data_type = expr_type;
                        }
                    }
                    break;
                }
            } else if (node->left->type == AST_MEMBER_ACCESS || node->left->type == AST_ARRAY_ACCESS) {
                check_expression_type(node->left, table);
                entry = NULL;
            } else {
                compile_error("Assignment target must be identifier or member access", node->line);
                return;
            }
            
            if (entry && entry->is_constant) {
                char error_msg[256];
                char help_msg[256];
                snprintf(error_msg, sizeof(error_msg),
                         "Cannot assign to const variable '%s'",
                         node->left->value);
                snprintf(help_msg, sizeof(help_msg),
                         "declare '%s' with 'let' instead of 'const' if it needs to be reassigned",
                         node->left->value);
                semantic_report_error_ex(error_msg, node->line,
                                         node->left->column ? node->left->column : node->column,
                                         node->left->value ? (int)strlen(node->left->value) : 1,
                                         help_msg);
                return;
            }
            
            expr_type = check_expression_type(node->right, table);
            
            // Check type compatibility
            if (entry) {
                bool is_str_concat_assign = (node->value && strcmp(node->value, "+=") == 0 &&
                                             entry->data_type == TYPE_STRING);
                if (!is_str_concat_assign &&
                    !data_types_are_compatible(entry->data_type, expr_type) &&
                    entry->data_type != TYPE_AUTO && entry->data_type != TYPE_UNKNOWN &&
                    expr_type != TYPE_UNKNOWN) {
                    char error_msg[512];
                    snprintf(error_msg, sizeof(error_msg),
                             "Type error: Cannot assign %s to variable of type %s",
                             data_type_to_string(expr_type), data_type_to_string(entry->data_type));
                    semantic_report_error_ex(error_msg, node->line,
                                             node->right && node->right->column ? node->right->column : node->column,
                                             1, NULL);
                    return;
                }
            }
            
            // Update variable type if it was auto or null
            if (entry) {
                if ((entry->data_type == TYPE_AUTO || entry->data_type == TYPE_NULL ||
                     entry->data_type == TYPE_UNKNOWN) &&
                    expr_type != TYPE_NULL && expr_type != TYPE_UNKNOWN) {
                    entry->data_type = expr_type;
                }
                entry->is_initialized = true;
            }
            node->data_type = expr_type;
            break;
            
        case AST_IF_STMT:
            if (!node->condition) {
                compile_error("If statement missing condition", node->line);
                return;
            }
            
            expr_type = check_expression_type(node->condition, table);
            // Relaxed if condition check to allow any truthy type
            
            check_statement_type(node->body, table, current_function);
            if (node->right) check_statement_type(node->right, table, current_function);  // else/elif
            break;
            
        case AST_WHILE_STMT:
        case AST_DO_WHILE_STMT:
            if (!node->condition) {
                compile_error("While statement missing condition", node->line);
                return;
            }
            
            expr_type = check_expression_type(node->condition, table);
            // Relaxed while condition check to allow any truthy type
            
            check_statement_type(node->body, table, current_function);
            break;
            
        case AST_FOR_STMT:
            enter_scope(table);

            if (node->condition) {
                check_expression_type(node->condition, table);
            }

            if (node->value) {
                /* A `for i in 0..n` keeps its range in children[0]; a
                   collection loop keeps it in condition. */
                ASTNode *collection = node->condition;
                if (!collection && node->child_count > 0 && node->children)
                    collection = node->children[0];
                DataType loop_var_type = loop_element_type(collection);
                LocalSymbolEntry *loop_var = add_symbol(table, node->value, NULL, loop_var_type);
                if (loop_var) {
                    loop_var->is_initialized = true;
                }
            }

            if (node->children && node->child_count > 0) {
                ASTNode *range = node->children[0];
                if (range && range->type == AST_RANGE_EXPR) {
                    if (range->left) check_expression_type(range->left, table);
                    if (range->right) check_expression_type(range->right, table);
                }
            }

            check_statement_type(node->body, table, current_function);
            exit_scope(table);
            break;
            
        case AST_RETURN_STMT:
            // Would need to check against function return type
            if (node->right) {
                DataType return_type = check_expression_type(node->right, table);
                if (current_function) {
                    if (current_function->return_type == TYPE_UNKNOWN || current_function->return_type == TYPE_AUTO || current_function->return_type == TYPE_NULL) {
                        if (return_type != TYPE_NULL || current_function->return_type == TYPE_UNKNOWN || current_function->return_type == TYPE_AUTO) {
                            current_function->return_type = return_type;
                        }
                    } else if (!data_types_are_compatible(current_function->return_type, return_type) &&
                               return_type != TYPE_UNKNOWN) {
                        char error_msg[512];
                        snprintf(error_msg, sizeof(error_msg),
                                 "Type error: Return type %s does not match function return type %s",
                                 data_type_to_string(return_type),
                                 data_type_to_string(current_function->return_type));
                        compile_error(error_msg, node->line);
                    }
                }
            } else if (current_function && current_function->return_type == TYPE_UNKNOWN) {
                current_function->return_type = TYPE_VOID;
            }
            break;
            
        case AST_FUNCTION_DECL:
            if (node->value) {
                LocalSymbolEntry *func_entry = register_function_symbol(table, node);

                enter_scope(table);
                if (node->children) {
                    for (int i = 0; i < node->child_count; i++) {
                        ASTNode *param = node->children[i];
                        if (param && param->value) {
                            DataType pt = param->data_type != TYPE_UNKNOWN ? param->data_type : TYPE_AUTO;
                            if (pt == TYPE_AUTO && param->metadata) {
                                DataType mdt = data_type_from_string(param->metadata);
                                if (mdt != TYPE_UNKNOWN) pt = mdt;
                            }
                            LocalSymbolEntry *param_entry = add_symbol(table, param->value, NULL, pt);
                            if (param_entry) {
                                param_entry->is_initialized = true;
                            }
                        }
                    }
                }

                if (node->body) {
                    check_statement_type(node->body, table, func_entry);
                }
                exit_scope(table);
            }
            break;
            
        case AST_BLOCK:
            enter_scope(table);
            {
                ASTNode *child = node->body ? node->body : ((node->children && node->child_count > 0) ? node->children[0] : NULL);
                while (child) {
                    check_statement_type(child, table, current_function);
                    child = child->next;
                }
            }
            exit_scope(table);
            break;
            
        case AST_PROGRAM:
            {
                predeclare_program_symbols(node, table);
                ASTNode *stmt = node->body ? node->body : ((node->children && node->child_count > 0) ? node->children[0] : NULL);
                while (stmt) {
                    check_statement_type(stmt, table, current_function);
                    stmt = stmt->next;
                }
            }
            break;
            
        case AST_TRY_STMT:
            if (node->body) {
                check_statement_type(node->body, table, current_function);
            }
            if (node->right) {
                ASTNode *catch_node = node->right;
                if (catch_node->type == AST_CATCH_CLAUSE) {
                    enter_scope(table);
                    if (catch_node->value) {
                        LocalSymbolEntry *e_entry = add_symbol(table, catch_node->value, NULL, TYPE_AUTO);
                        if (e_entry) {
                            e_entry->is_initialized = true;
                        }
                    }
                    if (catch_node->body) {
                        check_statement_type(catch_node->body, table, current_function);
                    }
                    exit_scope(table);

                    if (catch_node->next && catch_node->next->type == AST_FINALLY_CLAUSE) {
                        if (catch_node->next->body) {
                            check_statement_type(catch_node->next->body, table, current_function);
                        }
                    }
                } else if (catch_node->type == AST_FINALLY_CLAUSE) {
                    if (catch_node->body) {
                        check_statement_type(catch_node->body, table, current_function);
                    }
                }
            }
            break;

        case AST_THROW_STMT:
            if (node->right) {
                check_expression_type(node->right, table);
            }
            break;

        case AST_TX_STMT:
            if (node->children) {
                for (int i = 0; i < node->child_count; i++) {
                    check_expression_type(node->children[i], table);
                }
            }
            if (node->body) {
                enter_scope(table);
                check_statement_type(node->body, table, current_function);
                exit_scope(table);
            }
            break;

        case AST_SWITCH_STMT:
            if (node->condition) {
                check_expression_type(node->condition, table);
            }
            if (node->children) {
                for (int i = 0; i < node->child_count; i++) {
                    ASTNode *clause = node->children[i];
                    if (clause) {
                        /* A clause's children are its match values, which are
                           expressions; the statements are in its body. */
                        for (int j = 0; j < clause->child_count; j++) {
                            check_expression_type(clause->children[j], table);
                        }
                        if (clause->body) check_statement_type(clause->body, table, current_function);
                    }
                }
            }
            break;

        case AST_BREAK_STMT:
        case AST_CONTINUE_STMT:
            break;

        case AST_CLASS_DECL:
            if (node->value) {
                LocalSymbolEntry *cls_entry = lookup_symbol_entry(table, node->value);
                if (!cls_entry || cls_entry->scope_level != table->current_scope) {
                    cls_entry = add_symbol(table, node->value, "class", TYPE_OBJECT);
                }
                if (cls_entry) {
                    cls_entry->is_initialized = true;
                }
            }
            if (node->body) {
                enter_scope(table);
                check_statement_type(node->body, table, current_function);
                exit_scope(table);
            }
            break;

        case AST_UI_COMPONENT:
        case AST_EMBED_CODE:
        case AST_EMBED_C:
        case AST_EMBED_CPP:
            break;

        case AST_FFI_DECL:
            for (int i = 0; i < node->child_count; i++) {
                if (node->children[i] && node->children[i]->type == AST_FUNCTION_DECL) {
                    register_function_symbol(table, node->children[i]);
                }
            }
            break;

        case AST_CALL_EXPR:
            check_expression_type(node, table);
            break;

        default:
            // Recursively check child nodes
            if (node->left) check_statement_type(node->left, table, current_function);
            if (node->right) check_statement_type(node->right, table, current_function);
            if (node->body) check_statement_type(node->body, table, current_function);
            if (node->condition) check_statement_type(node->condition, table, current_function);
            
            if (node->children) {
                for (int i = 0; i < node->child_count; i++) {
                    check_statement_type(node->children[i], table, current_function);
                }
            }
            break;
    }
}

// ========================================
// Symbol Type Helpers
// ========================================

#if 0
static DataType get_symbol_type(LocalSymbolTable *table, const char *name) {
    LocalSymbolEntry *entry = lookup_symbol(table, name);
    if (!entry) return TYPE_UNKNOWN;
    return entry->data_type;
}

static void set_symbol_type(LocalSymbolTable *table, const char *name, DataType type) {
    LocalSymbolEntry *entry = lookup_symbol(table, name);
    if (entry) {
        entry->data_type = type;
    }
}
#endif

// ========================================
// Legacy Analysis Functions (disabled)
// ========================================
#if 0
static int analyze_node(ASTNode *node, LocalSymbolTable *table) {
    if (!node) return 1;
    (void)table;
    return 1;
}
#endif

// ========================================
// Main Entry Points
// ========================================

int semantic_analyze(ASTNode *ast) {
    if (!ast) {
        fprintf(stderr, "Semantic error: NULL AST\n");
        return 0;
    }
    
    g_semantic_error_count = 0;
    
    LocalSymbolTable *table = create_symbol_table();
    if (!table) return 0;
    check_statement_type(ast, table, NULL);
    free_symbol_table(table);
    
    return g_semantic_error_count == 0 ? 1 : 0;
}

// Strict type checking pass - validates all types before IR generation
int semantic_check_types(ASTNode *ast) {
    if (!ast) {
        fprintf(stderr, "Semantic error: NULL AST\n");
        return 0;
    }

    /* Save the global error counter so we can isolate this pass */
    int prev_errors = g_semantic_error_count;

    fprintf(stderr, "[Type Check] Running strict type checking...\n");

    LocalSymbolTable *table = create_symbol_table();
    if (!table) return 0;

    /* Perform type checking on all statements */
    check_statement_type(ast, table, NULL);

    free_symbol_table(table);

    /* Restore the previous error count (isolate this pass) */
    int errors_this_pass = g_semantic_error_count - prev_errors;
    g_semantic_error_count = prev_errors;

    if (errors_this_pass > 0) {
        fprintf(stderr, "[Type Check] Type checking found %d error(s)\n", errors_this_pass);
    } else {
        fprintf(stderr, "[Type Check] Type checking complete\n");
    }

    return errors_this_pass == 0 ? 1 : 0;
}

// Infer type from AST node (helper for code generation)
DataType semantic_infer_type(ASTNode *node) {
    if (!node) return TYPE_UNKNOWN;
    
    // If node already has data_type set by type checker, use it
    if (node->data_type != TYPE_UNKNOWN) {
        return node->data_type;
    }
    
    // Otherwise, infer based on node type
    switch (node->type) {
        case AST_LITERAL:
            if (!node->value) return TYPE_NULL;
            
            if (node->data_type == TYPE_STRING) return TYPE_STRING;
            if (strcmp(node->value, "true") == 0 || strcmp(node->value, "false") == 0) return TYPE_BOOL;
            if (strcmp(node->value, "null") == 0 || strcmp(node->value, "nil") == 0) return TYPE_NULL;
            
            // Check if numeric
            bool is_float = false;
            if (sub_classify_number_literal(node->value, &is_float, NULL)) {
                return is_float ? TYPE_FLOAT : TYPE_INT;
            }
            return TYPE_UNKNOWN;
            
        case AST_ARRAY_LITERAL:
            return TYPE_ARRAY;
            
        case AST_OBJECT_LITERAL:
            return TYPE_OBJECT;
            
        default:
            return TYPE_UNKNOWN;
    }
}
