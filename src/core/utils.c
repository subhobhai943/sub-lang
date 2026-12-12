/* ========================================
   SUB Language Utility Functions
   File: utils.c
   ======================================== */

#define _GNU_SOURCE
#include "sub_compiler.h"
#include "codegen_cpp.h"
#include "windows_compat.h"
#include <stdarg.h>

/* ========================================
   Source-Context Diagnostics & Suggestions
   ======================================== */

static const char *g_diag_filename = NULL;
static const char *g_diag_source   = NULL;

void diag_set_source(const char *filename, const char *source) {
    g_diag_filename = filename;
    g_diag_source   = source;
}

void diag_clear_source(void) {
    g_diag_filename = NULL;
    g_diag_source   = NULL;
}

const char* diag_get_filename(void) {
    return g_diag_filename;
}

const char* diag_get_source(void) {
    return g_diag_source;
}

/* Damerau-Levenshtein distance (supports insertions, deletions,
   substitutions, and adjacent transpositions) for "did you mean?" hints. */
int sub_edit_distance(const char *a, const char *b) {
    if (!a || !b) return 99;
    size_t la = strlen(a);
    size_t lb = strlen(b);
    if (la == 0) return (int)lb;
    if (lb == 0) return (int)la;
    if (la > 63 || lb > 63) return 99;
    size_t diff = la > lb ? la - lb : lb - la;
    if (diff > 4) return (int)diff;

    int d[65][65];
    for (size_t i = 0; i <= la; i++) d[i][0] = (int)i;
    for (size_t j = 0; j <= lb; j++) d[0][j] = (int)j;

    for (size_t i = 1; i <= la; i++) {
        for (size_t j = 1; j <= lb; j++) {
            int cost = (tolower((unsigned char)a[i - 1]) == tolower((unsigned char)b[j - 1])) ? 0 : 1;
            int del = d[i - 1][j] + 1;
            int ins = d[i][j - 1] + 1;
            int sub = d[i - 1][j - 1] + cost;
            int best = del < ins ? del : ins;
            if (sub < best) best = sub;
            if (i > 1 && j > 1 &&
                tolower((unsigned char)a[i - 1]) == tolower((unsigned char)b[j - 2]) &&
                tolower((unsigned char)a[i - 2]) == tolower((unsigned char)b[j - 1])) {
                int trans = d[i - 2][j - 2] + 1;
                if (trans < best) best = trans;
            }
            d[i][j] = best;
        }
    }
    return d[la][lb];
}

void diag_print_snippet(int line, int column, int span_len, const char *help_msg) {
    if (g_diag_source && line > 0) {
        const char *p = g_diag_source;
        int cur_line = 1;
        while (*p && cur_line < line) {
            if (*p == '\n') cur_line++;
            p++;
        }
        if (cur_line == line && (*p || line == 1)) {
            const char *line_start = p;
            const char *line_end = p;
            while (*line_end && *line_end != '\n' && *line_end != '\r') {
                line_end++;
            }
            int line_len = (int)(line_end - line_start);
            if (line_len > 240) line_len = 240;

            char lnum_buf[32];
            int lnum_w = snprintf(lnum_buf, sizeof(lnum_buf), "%d", line);
            if (lnum_w < 2) lnum_w = 2;

            if (g_diag_filename && g_diag_filename[0]) {
                if (column > 0) {
                    fprintf(stderr, "%*s--> %s:%d:%d\n", lnum_w, "", g_diag_filename, line, column);
                } else {
                    fprintf(stderr, "%*s--> %s:%d\n", lnum_w, "", g_diag_filename, line);
                }
            }
            fprintf(stderr, "%*s |\n", lnum_w, "");
            fprintf(stderr, "%*d | %.*s\n", lnum_w, line, line_len, line_start);

            int col = column > 0 ? column : 1;
            if (col > line_len + 1) col = line_len + 1;
            int caret_len = span_len > 0 ? span_len : 1;
            if (col - 1 + caret_len > line_len && line_len > 0) {
                int avail = line_len - (col - 1);
                caret_len = avail > 0 ? avail : 1;
            }
            if (caret_len > 64) caret_len = 64;

            fprintf(stderr, "%*s | ", lnum_w, "");
            for (int i = 0; i < col - 1 && i < line_len; i++) {
                fputc(line_start[i] == '\t' ? '\t' : ' ', stderr);
            }
            fputc('^', stderr);
            for (int i = 1; i < caret_len; i++) {
                fputc('~', stderr);
            }
            fputc('\n', stderr);

            if (help_msg && help_msg[0]) {
                fprintf(stderr, "%*s = help: %s\n", lnum_w, "", help_msg);
            }
            return;
        }
    }

    if (help_msg && help_msg[0]) {
        fprintf(stderr, "   = help: %s\n", help_msg);
    }
}

// Utility: Print compilation error
void compile_error(const char *message, int line) {
    fprintf(stderr, "Compilation error at line %d: %s\n", line, message);
    diag_print_snippet(line, 0, 1, NULL);
}

void compile_error_with_col(const char *message, int line, int column) {
    fprintf(stderr, "Compilation error at line %d, column %d: %s\n", line, column, message);
    diag_print_snippet(line, column, 1, NULL);
}

// String utilities
char* string_concat(const char *s1, const char *s2) {
    if (!s1) return s2 ? strdup(s2) : NULL;
    if (!s2) return strdup(s1);
    size_t len = strlen(s1) + strlen(s2) + 1;
    char *result = malloc(len);
    if (!result) return NULL;
    strcpy(result, s1);
    strcat(result, s2);
    return result;
}

// Print token (for debugging)
void print_token(Token *token) {
    if (!token) return;
    const char *name = token_type_to_string(token->type);
    printf("Token: %-12s ", name);
    if (token->value) {
        printf("Value: '%s'", token->value);
    }
    printf(" at line %d, col %d\n", token->line, token->column);
}

// Print AST (for debugging)
void print_ast(ASTNode *node, int depth) {
    if (!node) return;
    
    for (int i = 0; i < depth; i++) printf("  ");
    
    const char *node_names[] = {
        "PROGRAM", "VAR_DECL", "CONST_DECL", "FUNCTION_DECL",
        "ARROW_FUNCTION", "CLASS_DECL", "IF_STMT", "FOR_STMT",
        "WHILE_STMT", "DO_WHILE_STMT", "TRY_STMT", "CATCH_CLAUSE",
        "FINALLY_CLAUSE", "THROW_STMT", "RETURN_STMT", "BREAK_STMT",
        "CONTINUE_STMT", "ASSIGN_STMT", "CALL_EXPR", "BINARY_EXPR",
        "UNARY_EXPR", "TERNARY_EXPR", "IDENTIFIER", "LITERAL",
        "BLOCK", "UI_COMPONENT", "UI_WINDOW", "UI_LABEL",
        "UI_BUTTON", "UI_INPUT", "EMBED_CODE", "EMBED_CPP",
        "EMBED_C", "ARRAY_LITERAL", "OBJECT_LITERAL", "MEMBER_ACCESS",
        "ARRAY_ACCESS", "NEW_EXPR", "RANGE_EXPR", "ARRAY_ITERATION",
        "PARAM_DECL"
    };
    
    if (node->type < sizeof(node_names) / sizeof(char*)) {
        printf("%s", node_names[node->type]);
    } else {
        printf("UNKNOWN(%d)", node->type);
    }
    if (node->value) {
        printf(": %s", node->value);
    }
    printf("\n");
    
    if (node->left) print_ast(node->left, depth + 1);
    if (node->right) print_ast(node->right, depth + 1);
    if (node->next) print_ast(node->next, depth);
}

/* ========================================
   Symbol Table Implementation
   ======================================== */

// Simple hash function (uses unsigned to avoid signed overflow UB)
static int hash(const char *str) {
    unsigned int h = 5381;
    int c;
    while ((c = *str++)) {
        h = ((h << 5) + h) + (unsigned char)c;
    }
    return (int)(h % 2147483647u);
}

// Create a new symbol table
SymbolTable* symbol_table_create(int size) {
    if (size <= 0) size = 64;
    
    SymbolTable *table = calloc(1, sizeof(SymbolTable));
    if (!table) {
        fprintf(stderr, "Error: Failed to allocate symbol table\n");
        return NULL;
    }
    
    table->buckets = calloc(size, sizeof(SymbolTableEntry*));
    if (!table->buckets) {
        fprintf(stderr, "Error: Failed to allocate symbol table buckets\n");
        free(table);
        return NULL;
    }
    
    table->size = size;
    table->scope_level = 0;
    
    return table;
}

// Free symbol table
void symbol_table_free(SymbolTable *table) {
    if (!table) return;
    
    for (int i = 0; i < table->size; i++) {
        SymbolTableEntry *entry = table->buckets[i];
        while (entry) {
            SymbolTableEntry *next = entry->next;
            free(entry->name);
            free(entry);
            entry = next;
        }
    }
    
    free(table->buckets);
    free(table);
}

// Insert a symbol into the table
bool symbol_table_insert(SymbolTable *table, const char *name, DataType type) {
    if (!table || !name) return false;
    
    // Check if symbol already exists in current scope
    int bucket = hash(name) % table->size;
    SymbolTableEntry *entry = table->buckets[bucket];
    
    while (entry) {
        if (strcmp(entry->name, name) == 0 && entry->scope_level == table->scope_level) {
            // Symbol already exists in current scope
            return false;
        }
        entry = entry->next;
    }
    
    // Create new entry
    SymbolTableEntry *new_entry = calloc(1, sizeof(SymbolTableEntry));
    if (!new_entry) return false;
    
    new_entry->name = strdup(name);
    if (!new_entry->name) {
        free(new_entry);
        return false;
    }
    
    new_entry->type = type;
    new_entry->scope_level = table->scope_level;
    new_entry->is_initialized = false;
    new_entry->is_constant = false;
    
    // Insert at head of bucket
    new_entry->next = table->buckets[bucket];
    table->buckets[bucket] = new_entry;
    
    return true;
}

// Lookup a symbol in the table
SymbolTableEntry* symbol_table_lookup(SymbolTable *table, const char *name) {
    if (!table || !name) return NULL;
    
    int bucket = hash(name) % table->size;
    SymbolTableEntry *entry = table->buckets[bucket];
    
    while (entry) {
        if (strcmp(entry->name, name) == 0) {
            return entry;
        }
        entry = entry->next;
    }
    
    return NULL;
}

// Enter a new scope
void symbol_table_enter_scope(SymbolTable *table) {
    if (!table) return;
    table->scope_level++;
}

// Exit current scope
void symbol_table_exit_scope(SymbolTable *table) {
    if (!table) return;
    
    int current_level = table->scope_level;
    
    for (int i = 0; i < table->size; i++) {
        SymbolTableEntry **ptr = &table->buckets[i];
        while (*ptr) {
            if ((*ptr)->scope_level == current_level) {
                SymbolTableEntry *to_remove = *ptr;
                *ptr = to_remove->next;
                free(to_remove->name);
                free(to_remove);
            } else {
                ptr = &(*ptr)->next;
            }
        }
    }
    
    table->scope_level--;
}

/* ========================================
   Class Definition Implementation
   ======================================== */

// Create a new class definition
ClassDef* class_def_create(const char *name) {
    if (!name) return NULL;
    
    ClassDef *cls = calloc(1, sizeof(ClassDef));
    if (!cls) {
        fprintf(stderr, "Error: Failed to allocate class definition\n");
        return NULL;
    }
    
    cls->name = strdup(name);
    if (!cls->name) {
        free(cls);
        return NULL;
    }
    
    cls->fields = NULL;
    cls->field_count = 0;
    cls->size = 0;
    cls->next = NULL;
    
    return cls;
}

// Add a field to a class
void class_def_add_field(ClassDef *cls, const char *field_name, DataType type) {
    if (!cls || !field_name) return;
    
    ClassField *field = calloc(1, sizeof(ClassField));
    if (!field) return;
    
    field->name = strdup(field_name);
    field->type = type;
    field->offset = cls->size;
    
    // Determine size based on type
    switch (type) {
        case TYPE_INT:
        case TYPE_FLOAT:
        case TYPE_BOOL:
            cls->size += 8;
            break;
        case TYPE_STRING:
            cls->size += 8; // Pointer
            break;
        default:
            cls->size += 8;
            break;
    }
    
    // Add to fields list
    field->next = cls->fields;
    cls->fields = field;
    cls->field_count++;
}

// Lookup a class definition
ClassDef* class_def_lookup(ClassDef *classes, const char *name) {
    ClassDef *current = classes;
    while (current) {
        if (strcmp(current->name, name) == 0) {
            return current;
        }
        current = current->next;
    }
    return NULL;
}

// Free class definition
void class_def_free(ClassDef *cls) {
    if (!cls) return;
    
    // Free fields
    ClassField *field = cls->fields;
    while (field) {
        ClassField *next = field->next;
        free(field->name);
        free(field);
        field = next;
    }
    
    free(cls->name);
    free(cls);
}

/* ========================================
   Compiler Interface Implementation
   ======================================== */

// Create a compiler context
CompilerContext* compiler_create(const char *source_file) {
    CompilerContext *ctx = calloc(1, sizeof(CompilerContext));
    if (!ctx) {
        fprintf(stderr, "Error: Failed to allocate compiler context\n");
        return NULL;
    }
    
    ctx->tokens = NULL;
    ctx->token_count = 0;
    ctx->current_token = 0;
    ctx->ast = NULL;
    ctx->symbol_table = symbol_table_create(64);
    ctx->classes = NULL;
    ctx->target_platform = PLATFORM_LINUX;
    
    // Set default options
    ctx->options.optimize = false;
    ctx->options.optimization_level = 0;
    ctx->options.debug_symbols = false;
    ctx->options.minify = false;
    ctx->options.warnings_as_errors = false;
    ctx->options.verbose = false;
    ctx->options.use_cpp = false;
    ctx->options.enable_simd = false;
    ctx->options.parallel_compile = false;
    
    ctx->output_path = NULL;
    ctx->source_file = source_file ? strdup(source_file) : NULL;
    ctx->error_count = 0;
    ctx->warning_count = 0;
    
    return ctx;
}

// Free compiler context
void compiler_free(CompilerContext *ctx) {
    if (!ctx) return;
    
    if (ctx->tokens) {
        lexer_free_tokens(ctx->tokens, ctx->token_count);
    }
    
    if (ctx->ast) {
        parser_free_ast(ctx->ast);
    }
    
    if (ctx->symbol_table) {
        symbol_table_free(ctx->symbol_table);
    }
    
    // Free classes
    ClassDef *cls = ctx->classes;
    while (cls) {
        ClassDef *next = cls->next;
        class_def_free(cls);
        cls = next;
    }
    
    free(ctx->output_path);
    free(ctx->source_file);
    free(ctx);
}

// Compile a source file
//
// This function depends on read_file, write_file, and codegen_generate which
// are provided by the transpiler driver (sub.c / sub_multilang.c). The native
// compiler (subc) links utils.c but never calls compiler_compile(). Weak stubs
// allow the linker to resolve these symbols when the real definitions are absent.
// GCC, Clang, and MinGW all support __attribute__((weak)). When the transpiler
// links the real implementations from sub.c, they override these stubs.
#ifndef _MSC_VER
__attribute__((weak)) char* read_file(const char *f) { (void)f; return NULL; }
__attribute__((weak)) void write_file(const char *f, const char *c) { (void)f; (void)c; }
__attribute__((weak)) char* codegen_generate(ASTNode *a, Platform p) { (void)a; (void)p; return NULL; }
#endif

bool compiler_compile(CompilerContext *ctx) {
    if (!ctx || !ctx->source_file) {
        return false;
    }

    // Read source file
    char *source = read_file(ctx->source_file);
    if (!source) {
        ctx->error_count++;
        return false;
    }

    // Lexical analysis
    ctx->tokens = lexer_tokenize(source, &ctx->token_count);
    if (!ctx->tokens) {
        ctx->error_count++;
        free(source);
        return false;
    }

    // Parsing
    ctx->ast = parser_parse(ctx->tokens, ctx->token_count);
    if (!ctx->ast) {
        ctx->error_count++;
        free(source);
        return false;
    }

    // Semantic analysis
    if (!semantic_analyze(ctx->ast)) {
        ctx->error_count++;
        free(source);
        return false;
    }

    // Code generation
    char *output = codegen_generate(ctx->ast, ctx->target_platform);
    if (!output) {
        ctx->error_count++;
        free(source);
        return false;
    }

    // Write output
    if (ctx->output_path) {
        write_file(ctx->output_path, output);
    }

    free(output);
    free(source);

    return ctx->error_count == 0;
}

// Get compiler output
char* compiler_get_output(CompilerContext *ctx) {
    (void)ctx;
    return NULL;
}

/* ========================================
   StringBuilder Helpers
   ======================================== */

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

    va_list args_copy;
    va_copy(args_copy, args);
    int needed = vsnprintf(NULL, 0, fmt, args_copy);
    va_end(args_copy);

    if (needed < 0) {
        va_end(args);
        return;
    }

    while (sb->size + needed + 1 > sb->capacity) {
        sb->capacity *= 2;
        char *new_buffer = realloc(sb->buffer, sb->capacity);
        if (!new_buffer) {
            va_end(args);
            return;
        }
        sb->buffer = new_buffer;
    }

    vsnprintf(sb->buffer + sb->size, needed + 1, fmt, args);
    sb->size += needed;
    va_end(args);
}

static char* sb_to_string(StringBuilder *sb) {
    if (!sb) return NULL;
    char *result = strdup(sb->buffer);
    free(sb->buffer);
    free(sb);
    return result;
}

/* ========================================
   Embedded Code Generation Implementation
   ======================================== */

// Generate embedded C++ code wrapper
char* codegen_embed_cpp(const char *cpp_code) {
    if (!cpp_code) return NULL;
    
    StringBuilder *sb = sb_create();
    if (!sb) return NULL;
    
    sb_append(sb, "#ifdef __cplusplus\n");
    sb_append(sb, "extern \"C\" {\n");
    sb_append(sb, "#endif\n\n");
    sb_append(sb, "%s\n", cpp_code);
    sb_append(sb, "\n#ifdef __cplusplus\n");
    sb_append(sb, "}\n");
    sb_append(sb, "#endif\n");
    
    return sb_to_string(sb);
}

// Generate embedded C code wrapper
char* codegen_embed_c(const char *c_code) {
    if (!c_code) return NULL;
    
    StringBuilder *sb = sb_create();
    if (!sb) return NULL;
    
    sb_append(sb, "#ifdef __cplusplus\n");
    sb_append(sb, "extern \"C\" {\n");
    sb_append(sb, "#endif\n\n");
    sb_append(sb, "%s\n", c_code);
    sb_append(sb, "\n#ifdef __cplusplus\n");
    sb_append(sb, "}\n");
    sb_append(sb, "#endif\n");
    
    return sb_to_string(sb);
}

/* ========================================
   Platform Helper Functions
   ======================================== */

// Convert platform to string
const char* platform_to_string(Platform platform) {
    switch (platform) {
        case PLATFORM_ANDROID: return "android";
        case PLATFORM_IOS: return "ios";
        case PLATFORM_WINDOWS: return "windows";
        case PLATFORM_MACOS: return "macos";
        case PLATFORM_LINUX: return "linux";
        case PLATFORM_WEB: return "web";
        case PLATFORM_WASM: return "wasm";
        default: return "unknown";
    }
}

// Check if platform supports C++
bool platform_supports_cpp(Platform platform) {
    switch (platform) {
        case PLATFORM_WINDOWS:
        case PLATFORM_MACOS:
        case PLATFORM_LINUX:
            return true;
        case PLATFORM_ANDROID:
        case PLATFORM_IOS:
        case PLATFORM_WEB:
        case PLATFORM_WASM:
        default:
            return false;
    }
}

// Get compiler for platform
const char* platform_get_compiler(Platform platform, bool use_cpp) {
    switch (platform) {
        case PLATFORM_ANDROID:
            return use_cpp ? "clang++" : "clang";
        case PLATFORM_IOS:
            return use_cpp ? "clang++" : "clang";
        case PLATFORM_WINDOWS:
            return use_cpp ? "cl" : "cl";
        case PLATFORM_MACOS:
            return use_cpp ? "clang++" : "clang";
        case PLATFORM_LINUX:
            return use_cpp ? "g++" : "gcc";
        case PLATFORM_WEB:
        case PLATFORM_WASM:
        default:
            return "gcc";
    }
}

/* C++ CodeGen helper functions are now in codegen_cpp.c */

/* ================================================================
   Host platform detection

   The native compiler used to hardcode PLATFORM_LINUX, so `subc` on
   macOS or Windows generated Linux-flavoured C and then invoked a
   compiler that might not exist. Resolve the host at build time
   instead, and let the environment override the C compiler.
   ================================================================ */
Platform sub_host_platform(void) {
#if defined(_WIN32) || defined(__CYGWIN__)
    return PLATFORM_WINDOWS;
#elif defined(__APPLE__)
    return PLATFORM_MACOS;
#else
    return PLATFORM_LINUX;
#endif
}

const char* sub_host_cc(void) {
    /* Honour the usual CC override so users on clang-only machines, or
       cross-compiling, are not forced through gcc. */
    const char *env = getenv("CC");
    if (env && *env) return env;
#if defined(__APPLE__)
    return "clang";
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
    return "cc";
#else
    return "gcc";
#endif
}

const char* sub_host_exe_suffix(void) {
#if defined(_WIN32) || defined(__CYGWIN__)
    return ".exe";
#else
    return "";
#endif
}
