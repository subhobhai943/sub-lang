/* ========================================
   SUB Language Compiler - Main Driver
   Supports BOTH platform targets AND language targets
   File: sub.c
   ======================================== */

#define _GNU_SOURCE
#include "sub_compiler.h"
#include "module.h"
#include "codegen_cpp.h"
#include "codegen_infer.h"
#include "native.h"
#include "foreign.h"
#include "logo.h"
#include "windows_compat.h"

#ifndef _WIN32
#include <strings.h>
#endif

/* External codegen functions (from codegen_multilang.c) */
extern char* codegen_python(ASTNode *ast, const char *source);
extern char* codegen_javascript(ASTNode *ast, const char *source);
extern char* codegen_typescript(ASTNode *ast, const char *source);
extern char* codegen_java(ASTNode *ast, const char *source);
extern char* codegen_swift(ASTNode *ast, const char *source);
extern char* codegen_kotlin(ASTNode *ast, const char *source);
extern char* codegen_rust(ASTNode *ast, const char *source);
extern char* codegen_go(ASTNode *ast, const char *source);
extern char* codegen_ruby(ASTNode *ast, const char *source);
extern char* codegen_assembly(ASTNode *ast, const char *source);
extern char* codegen_css(ASTNode *ast, const char *source);

/* Helper: strip directory and .sb/.sub extension from input filename */
static void get_output_basename(const char *input_file, char *out, size_t n) {
    const char *base = input_file;
    for (const char *p = input_file; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    strncpy(out, base, n - 1);
    out[n - 1] = '\0';
    char *dot = strrchr(out, '.');
    if (dot && (strcmp(dot, ".sb") == 0 || strcmp(dot, ".sub") == 0))
        *dot = '\0';
}

// Utility: Read file contents
char* read_file(const char *filename) {
    FILE *file = fopen(filename, "rb");
    if (!file) {
        fprintf(stderr, "Error: Cannot open file %s\n", filename);
        return NULL;
    }
    
    if (fseek(file, 0, SEEK_END) != 0) {
        fprintf(stderr, "Error: Failed to seek file %s\n", filename);
        fclose(file);
        return NULL;
    }
    long size = ftell(file);
    if (size < 0) {
        fprintf(stderr, "Error: Failed to read file size for %s\n", filename);
        fclose(file);
        return NULL;
    }
    if (fseek(file, 0, SEEK_SET) != 0) {
        fprintf(stderr, "Error: Failed to rewind file %s\n", filename);
        fclose(file);
        return NULL;
    }
    
    char *content = malloc(size + 1);
    if (!content) {
        fprintf(stderr, "Error: Out of memory reading %s\n", filename);
        fclose(file);
        return NULL;
    }
    size_t read_size = fread(content, 1, (size_t)size, file);
    if (read_size != (size_t)size) {
        fprintf(stderr, "Error: Failed to read file %s\n", filename);
        free(content);
        fclose(file);
        return NULL;
    }
    content[size] = '\0';
    
    fclose(file);
    return content;
}

// Utility: Read all text from stdin (for `sub --check --stdin`)
static char* read_stdin_all(void) {
    size_t cap = 4096;
    size_t len = 0;
    char *buf = (char*)malloc(cap);
    if (!buf) {
        fprintf(stderr, "Error: Out of memory reading stdin\n");
        return NULL;
    }
    const size_t max_bytes = 16 * 1024 * 1024;
    size_t n;
    char chunk[4096];
    while ((n = fread(chunk, 1, sizeof(chunk), stdin)) > 0) {
        if (len + n + 1 > max_bytes) {
            fprintf(stderr, "Error: Input exceeds maximum size\n");
            free(buf);
            return NULL;
        }
        while (len + n + 1 > cap) {
            cap *= 2;
            char *nb = (char*)realloc(buf, cap);
            if (!nb) {
                fprintf(stderr, "Error: Out of memory reading stdin\n");
                free(buf);
                return NULL;
            }
            buf = nb;
        }
        memcpy(buf + len, chunk, n);
        len += n;
    }
    buf[len] = '\0';
    return buf;
}

// Utility: Write file contents
void write_file(const char *filename, const char *content) {
    FILE *file = fopen(filename, "w");
    if (!file) {
        fprintf(stderr, "Error: Cannot write to file %s\n", filename);
        return;
    }
    fprintf(file, "%s", content);
    fclose(file);
}

// Target type classification
typedef enum {
    TARGET_KIND_PLATFORM,
    TARGET_KIND_LANGUAGE
} TargetKind;

// Unified target descriptor
typedef struct {
    const char *name;       // CLI name
    TargetKind kind;
    Platform platform;      // valid when kind == TARGET_KIND_PLATFORM
    const char *extension;  // output file extension (with dot)
    const char *run_hint;   // "next steps" hint for the user
} TargetDescriptor;

// Every run_hint below uses the literal word "output" as a placeholder for
// the actual generated filename (e.g. "python3 output.py"). Substitute it
// with the real basename so the hint matches what was actually written
// instead of always claiming the file is named "output.*" (see BUG 7).
static void format_run_hint(const char *hint, const char *real_base, char *out, size_t outsz) {
    size_t oi = 0;
    const size_t base_len = strlen(real_base);
    for (const char *p = hint; *p && oi + 1 < outsz; ) {
        if (strncmp(p, "output", 6) == 0) {
            size_t copy = base_len;
            if (copy > outsz - 1 - oi) copy = outsz - 1 - oi;
            memcpy(out + oi, real_base, copy);
            oi += copy;
            p += 6;
        } else {
            out[oi++] = *p++;
        }
    }
    out[oi] = '\0';
}

// Look up a target by name (case-insensitive). Returns NULL if not found.
static const TargetDescriptor* lookup_target(const char *name) {
    static const TargetDescriptor targets[] = {
        /* ---- Platform targets ---- */
        {"interpret",  TARGET_KIND_PLATFORM, PLATFORM_LINUX,   "",       "Interpret directly"},
        {"run",        TARGET_KIND_PLATFORM, PLATFORM_LINUX,   "",       "Interpret directly"},
        {"android",    TARGET_KIND_PLATFORM, PLATFORM_ANDROID, ".java",  "javac SubProgram.java"},
        {"ios",        TARGET_KIND_PLATFORM, PLATFORM_IOS,     ".swift", "swiftc output.swift -o program && ./program"},
        {"web",        TARGET_KIND_PLATFORM, PLATFORM_WEB,     ".html",  "Open output.html in a web browser"},
        {"windows",    TARGET_KIND_PLATFORM, PLATFORM_WINDOWS, ".c",     "gcc output.c -o program && program.exe"},
        {"macos",      TARGET_KIND_PLATFORM, PLATFORM_MACOS,   ".c",     "gcc output.c -o program && ./program"},
        {"linux",      TARGET_KIND_PLATFORM, PLATFORM_LINUX,   ".c",     "gcc output.c -o program && ./program"},

        /* ---- Language targets ---- */
        {"python",     TARGET_KIND_LANGUAGE, 0, ".py",    "python3 output.py"},
        {"py",         TARGET_KIND_LANGUAGE, 0, ".py",    "python3 output.py"},
        {"javascript", TARGET_KIND_LANGUAGE, 0, ".js",    "node output.js"},
        {"js",         TARGET_KIND_LANGUAGE, 0, ".js",    "node output.js"},
        {"typescript", TARGET_KIND_LANGUAGE, 0, ".ts",    "tsc output.ts && node output.js"},
        {"ts",         TARGET_KIND_LANGUAGE, 0, ".ts",    "tsc output.ts && node output.js"},
        {"java",       TARGET_KIND_LANGUAGE, 0, ".java",  "javac SubProgram.java && java SubProgram"},
        {"c",          TARGET_KIND_LANGUAGE, PLATFORM_LINUX, ".c", "gcc output.c -o program && ./program"},
        {"cpp",        TARGET_KIND_LANGUAGE, PLATFORM_LINUX, ".cpp", "g++ output.cpp -o program && ./program"},
        {"c++",        TARGET_KIND_LANGUAGE, PLATFORM_LINUX, ".cpp", "g++ output.cpp -o program && ./program"},
        {"rust",       TARGET_KIND_LANGUAGE, 0, ".rs",    "rustc output.rs && ./output"},
        {"rs",         TARGET_KIND_LANGUAGE, 0, ".rs",    "rustc output.rs && ./output"},
        {"go",         TARGET_KIND_LANGUAGE, 0, ".go",    "go run output.go"},
        {"golang",     TARGET_KIND_LANGUAGE, 0, ".go",    "go run output.go"},
        {"swift",      TARGET_KIND_LANGUAGE, 0, ".swift", "swiftc output.swift -o program && ./program"},
        {"kotlin",     TARGET_KIND_LANGUAGE, 0, ".kt",    "kotlinc output.kt -include-runtime -d output.jar && java -jar output.jar"},
        {"kt",         TARGET_KIND_LANGUAGE, 0, ".kt",    "kotlinc output.kt -include-runtime -d output.jar && java -jar output.jar"},
        {"ruby",       TARGET_KIND_LANGUAGE, 0, ".rb",    "ruby output.rb"},
        {"rb",         TARGET_KIND_LANGUAGE, 0, ".rb",    "ruby output.rb"},
        {"assembly",   TARGET_KIND_LANGUAGE, 0, ".s",     "gcc output.s -o output -lm && ./output"},
        {"asm",        TARGET_KIND_LANGUAGE, 0, ".s",     "gcc output.s -o output -lm && ./output"},
        {"css",        TARGET_KIND_LANGUAGE, 0, ".css",   "(link in HTML or open in browser)"},
    };

    static const int target_count = sizeof(targets) / sizeof(targets[0]);

    for (int i = 0; i < target_count; i++) {
        if (strcasecmp(name, targets[i].name) == 0) {
            return &targets[i];
        }
    }
    return NULL;
}

// Generate code for a language target. Returns allocated string or NULL.
static char* generate_language_code(const char *name, ASTNode *ast, const char *source) {
    /* SUB is dynamically typed, but C/C++/Rust/Java/Go/Swift/Kotlin all need a
       concrete signature for every function. Annotate the AST once here so
       every backend below emits real return and parameter types. */
    infer_function_signatures(ast);

    /* C target → use the existing platform codegen (produces C code) */
    if (strcasecmp(name, "c") == 0) {
        return codegen_generate(ast, PLATFORM_LINUX);
    }

    /* C++ target → use the dedicated C++ codegen */
    if (strcasecmp(name, "cpp") == 0 || strcasecmp(name, "c++") == 0) {
        return codegen_cpp_generate(ast, source);
    }

    /* TypeScript → dedicated TypeScript codegen */
    if (strcasecmp(name, "typescript") == 0 || strcasecmp(name, "ts") == 0) {
        return codegen_typescript(ast, source);
    }

    /* Dispatch to the matching codegen function */
    if (strcasecmp(name, "python") == 0     || strcasecmp(name, "py") == 0)     return codegen_python(ast, source);
    if (strcasecmp(name, "javascript") == 0 || strcasecmp(name, "js") == 0)     return codegen_javascript(ast, source);
    if (strcasecmp(name, "java") == 0)                                          return codegen_java(ast, source);
    if (strcasecmp(name, "swift") == 0)                                         return codegen_swift(ast, source);
    if (strcasecmp(name, "kotlin") == 0     || strcasecmp(name, "kt") == 0)     return codegen_kotlin(ast, source);
    if (strcasecmp(name, "rust") == 0       || strcasecmp(name, "rs") == 0)     return codegen_rust(ast, source);
    if (strcasecmp(name, "go") == 0         || strcasecmp(name, "golang") == 0) return codegen_go(ast, source);
    if (strcasecmp(name, "ruby") == 0       || strcasecmp(name, "rb") == 0)     return codegen_ruby(ast, source);
    if (strcasecmp(name, "assembly") == 0   || strcasecmp(name, "asm") == 0)    return codegen_assembly(ast, source);
    if (strcasecmp(name, "css") == 0)                                           return codegen_css(ast, source);

    fprintf(stderr, "Error: No codegen available for language '%s'\n", name);
    return NULL;
}

// Print help / usage. main() has already printed the banner, so this must
// not print it again - doing so showed the logo twice on every --help.
static void print_help(const char *prog) {
    printf("Usage: %s <input.sb> [target] [--help]\n\n", prog);
    printf("Targets can be a PLATFORM or a LANGUAGE:\n\n");
    printf("  Platform targets (generates platform-specific code):\n");
    printf("    android          Java for Android\n");
    printf("    ios              Swift for iOS\n");
    printf("    web              HTML/JS for Web\n");
    printf("    windows          C for Windows\n");
    printf("    macos            C for macOS\n");
    printf("    linux            C for Linux (default)\n\n");
    printf("  Language targets (transpile to another language):\n");
    printf("    python  / py     Python 3\n");
    printf("    javascript / js  JavaScript (Node.js)\n");
    printf("    typescript / ts  TypeScript\n");
    printf("    java             Java\n");
    printf("    c                C (same as linux platform)\n");
    printf("    cpp / c++        C++\n");
    printf("    rust / rs        Rust\n");
    printf("    go / golang      Go\n");
    printf("    swift            Swift\n");
    printf("    kotlin / kt      Kotlin\n");
    printf("    ruby / rb        Ruby\n");
    printf("    assembly / asm   x86-64 Assembly\n");
    printf("    css              CSS Stylesheet\n\n");
    printf("  Global & local polyglot package manager (local .sub_pkgs/ or global ~/.sub_pkgs/):\n");
    printf("    %s install [-g|--global] sb:<path|url> [...]   # Install native SUB (.sb) package(s)\n", prog);
    printf("    %s install [-g|--global] python:<pkg> [...]    # Install Python pkg(s) (uses uv when available, falls back to pip)\n", prog);
    printf("    %s install [-g|--global] js:<pkg> [...]        # Install npm package(s) (lodash, express, ...)\n", prog);
    printf("    %s install [-g|--global] rust:<crate> [...]    # Build & link Rust crate(s) (candle-core, ...)\n", prog);
    printf("    %s install [-g|--global] c:<lib> [...]         # Install native C shared library (.so/.dylib/.dll)\n", prog);
    printf("    %s update  [-g|--global] <lang>:<pkg> [...]    # Upgrade installed package(s) (alias: upgrade)\n", prog);
    printf("    %s uninstall [-g|--global] <lang>:<pkg> [...]  # Remove installed package(s) (alias: remove)\n", prog);
    printf("    %s packages [-g|--global|-l|--local|--json|--path]  # List installed packages or print global root\n", prog);
    printf("    (Env overrides: SUB_HOME=/path/to/pkgs, SUB_PYTHON_INSTALLER=uv|pip, SUB_UV=/path/to/uv)\n\n");
    printf("Examples:\n");
    printf("  %s hello.sb                    # Compile for Linux (hello.c)\n", prog);
    printf("  %s hello.sb android            # Compile for Android (SubProgram.java)\n", prog);
    printf("  %s hello.sb python             # Transpile to Python (hello.py)\n", prog);
    printf("  %s hello.sb rust               # Transpile to Rust (hello.rs)\n", prog);
    printf("  %s hello.sb js                 # Transpile to JavaScript (hello.js)\n", prog);
    printf("  %s install -g python:torch     # Globally install PyTorch via uv/pip for `import \"python:torch\"`\n", prog);
    printf("  %s install -g sb:./mylib.sb    # Globally install a SUB module for `import \"mylib\"`\n", prog);
    printf("  %s --check hello.sb             # Syntax & semantic check only (no output file)\n", prog);
  printf("  %s hello.sb --help             # Show this help message\n\n", prog);
}

typedef enum {
    PKG_OP_INSTALL   = 0,
    PKG_OP_UNINSTALL = 1,
    PKG_OP_UPDATE    = 2
} PkgOp;

static int is_known_pkg_lang(const char *s) {
    if (!s) return 0;
    return strcmp(s, "sb") == 0 || strcmp(s, "sub") == 0 ||
           strcmp(s, "python") == 0 || strcmp(s, "py") == 0 ||
           strcmp(s, "js") == 0 || strcmp(s, "node") == 0 ||
           strcmp(s, "javascript") == 0 || strcmp(s, "npm") == 0 ||
           strcmp(s, "rust") == 0 || strcmp(s, "rs") == 0 || strcmp(s, "cargo") == 0 ||
           strcmp(s, "c") == 0 || strcmp(s, "cpp") == 0 ||
           strcmp(s, "native") == 0 || strcmp(s, "ffi") == 0;
}

static void split_pkg_arg(const char *arg, const char *default_lang,
                          char *lang_out, size_t lang_sz, const char **spec_out) {
    const char *colon = strchr(arg, ':');
    /* Distinguish "<lang>:<pkg>" from URLs (https://...) and Windows drive paths (C:\...) */
#ifdef _WIN32
    int is_drive = (colon == arg + 1 && (arg[2] == '\\' || arg[2] == '/') &&
                    ((arg[0] >= 'A' && arg[0] <= 'Z') ||
                     (arg[0] != 'c' && arg[0] >= 'a' && arg[0] <= 'z')));
#else
    int is_drive = 0;
#endif
    int is_url_or_drive = (strncmp(arg, "https://", 8) == 0 ||
                           strncmp(arg, "http://", 7) == 0 ||
                           strncmp(arg, "git@", 4) == 0 ||
                           strncmp(arg, "ssh://", 6) == 0 ||
                           is_drive);
    if (colon && colon > arg && colon[1] && !is_url_or_drive) {
        size_t llen = (size_t)(colon - arg);
        if (llen >= lang_sz) llen = lang_sz - 1;
        memcpy(lang_out, arg, llen);
        lang_out[llen] = '\0';
        *spec_out = colon + 1;
    } else {
        snprintf(lang_out, lang_sz, "%s", default_lang && *default_lang ? default_lang : "sb");
        *spec_out = arg;
    }
}

static int parse_packages_list_command(int argc, char *argv[], int start_idx) {
    int scope_mode = 0; /* 0 = both, 1 = local, 2 = global */
    int as_json = 0;
    int print_path = 0;
    for (int i = start_idx; i < argc; i++) {
        if (strcmp(argv[i], "-g") == 0 || strcmp(argv[i], "--global") == 0) {
            scope_mode = 2;
        } else if (strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "--local") == 0) {
            scope_mode = 1;
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = 1;
        } else if (strcmp(argv[i], "--path") == 0 || strcmp(argv[i], "--root") == 0) {
            print_path = 1;
        } else {
            fprintf(stderr, "Error: unknown option '%s' for `sub packages`\n", argv[i]);
            return 1;
        }
    }
    if (print_path) {
        char gdir[1024];
        if (!foreign_global_pkgs_dir(gdir, sizeof(gdir))) {
            fprintf(stderr, "Error: cannot determine global packages directory (set HOME or SUB_HOME)\n");
            return 1;
        }
        printf("%s\n", gdir);
        return 0;
    }
    return foreign_list_pkgs_ex(scope_mode, as_json) ? 0 : 1;
}

static int parse_pkg_command(int argc, char *argv[], int start_idx, PkgOp op) {
    int is_global = 0;
    const char *pos[64];
    int npos = 0;
    for (int i = start_idx; i < argc; i++) {
        if (strcmp(argv[i], "-g") == 0 || strcmp(argv[i], "--global") == 0) {
            is_global = 1;
        } else if (strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "--local") == 0) {
            is_global = 0;
        } else if (npos < 64) {
            pos[npos++] = argv[i];
        }
    }
    const char *verb = (op == PKG_OP_UNINSTALL) ? "uninstall" :
                       (op == PKG_OP_UPDATE)    ? "update" : "install";
    if (npos == 0) {
        fprintf(stderr, "Usage: %s %s [-g|--global] <lang>:<package> [...]%s\n",
                argv[0], verb, op == PKG_OP_INSTALL ? " | list" : "");
        fprintf(stderr, "  e.g. %s %s -g sb:./mylib.sb\n", argv[0], verb);
        fprintf(stderr, "       %s %s -g python:numpy python:requests\n", argv[0], verb);
        fprintf(stderr, "       %s %s -g js:lodash\n", argv[0], verb);
        fprintf(stderr, "       %s %s -g rust:candle-core\n", argv[0], verb);
        return 1;
    }
    if (op == PKG_OP_INSTALL && strcmp(pos[0], "list") == 0) {
        /* Pass any flags after `install list` (including -g/-l/--json/--path) */
        int list_idx = start_idx;
        for (int i = start_idx; i < argc; i++) {
            if (strcmp(argv[i], "list") == 0) { list_idx = i + 1; break; }
        }
        if (is_global) {
            int as_json = 0;
            for (int i = list_idx; i < argc; i++)
                if (strcmp(argv[i], "--json") == 0) as_json = 1;
            return foreign_list_pkgs_ex(2, as_json) ? 0 : 1;
        }
        return parse_packages_list_command(argc, argv, list_idx);
    }

    const char *shared_lang = NULL;
    int first_spec = 0;
    if (npos >= 2 && strchr(pos[0], ':') == NULL && is_known_pkg_lang(pos[0])) {
        /* e.g. `sub install -g python numpy requests` */
        shared_lang = pos[0];
        first_spec = 1;
    }

    int all_ok = 1;
    for (int i = first_spec; i < npos; i++) {
        char lang[32] = "";
        const char *spec = NULL;
        split_pkg_arg(pos[i], shared_lang ? shared_lang : "sb", lang, sizeof(lang), &spec);
        int ok = 0;
        if (op == PKG_OP_UNINSTALL) {
            ok = foreign_uninstall_pkg(lang, spec, is_global);
        } else if (op == PKG_OP_UPDATE) {
            ok = foreign_update_pkg(lang, spec, is_global);
        } else {
            ok = foreign_install_pkg_ex(lang, spec, is_global);
        }
        if (!ok) all_ok = 0;
    }
    return all_ok ? 0 : 1;
}

static int is_quiet_machine_cmd(int argc, char *argv[]) {
    if (argc < 2) return 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) {
            return 1;
        }
    }
    if (strcmp(argv[1], "packages") == 0 || strcmp(argv[1], "pkgs") == 0 ||
        strcmp(argv[1], "install") == 0) {
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--json") == 0 ||
                strcmp(argv[i], "--path") == 0 ||
                strcmp(argv[i], "--root") == 0) {
                return 1;
            }
        }
    }
    return 0;
}

static int run_check_command(int argc, char *argv[]) {
    int use_stdin = 0;
    const char *input_file = NULL;
    const char *virtual_filename = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) {
            continue;
        } else if (strcmp(argv[i], "--stdin") == 0) {
            use_stdin = 1;
        } else if (strcmp(argv[i], "--filename") == 0 && i + 1 < argc) {
            virtual_filename = argv[++i];
        } else if (argv[i][0] != '-') {
            input_file = argv[i];
        }
    }

    char *source = NULL;
    const char *source_path = virtual_filename ? virtual_filename : input_file;
    if (use_stdin) {
        source = read_stdin_all();
    } else if (input_file) {
        source = read_file(input_file);
    } else {
        fprintf(stderr, "Usage: %s --check <input.sb> | --check --stdin [--filename <path>]\n", argv[0]);
        return 1;
    }
    if (!source) return 1;

    diag_set_source(source_path ? source_path : "<stdin>", source);
    int token_count = 0;
    Token *tokens = lexer_tokenize(source, &token_count);
    int lex_errors = lexer_last_error_count();
    module_reset();
    if (source_path) {
        module_set_source(source_path);
    }
    ASTNode *ast = parser_parse(tokens, token_count);
    module_set_source(NULL);
    if (!ast) {
        diag_clear_source();
        free(source);
        lexer_free_tokens(tokens, token_count);
        return 1;
    }

    int sem_ok = semantic_analyze(ast);
    diag_clear_source();
    free(source);
    lexer_free_tokens(tokens, token_count);
    parser_free_ast(ast);
    return (sem_ok && lex_errors == 0) ? 0 : 1;
}

// Main function
int main(int argc, char *argv[]) {
    sub_console_init_utf8();
    if (!is_quiet_machine_cmd(argc, argv)) {
        printf(SUB_LOGO);
    }

    // Check for --help / --version anywhere in argv. Without the version
    // check, `sub --version` was treated as an input filename.
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_help(argv[0]);
            return 0;
        }
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("sub %s\n", SUB_VERSION);
            return 0;
        }
    }
    
    if (argc < 2) {
        print_help(argv[0]);
        return 1;
    }

    // Fast, quiet syntax & semantic check for LSP / editors (no codegen or output file)
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) {
            return run_check_command(argc, argv);
        }
    }

    // Global & local polyglot package manager:
    //   sub install [-g|--global] sb:./mylib.sb | python:<pkg> | js:<pkg> | rust:<crate> | c:<lib> [...]
    //   sub update  [-g|--global] <lang>:<pkg> [...]
    //   sub uninstall [-g|--global] <lang>:<pkg> [...]
    //   sub packages [-g|--global|-l|--local|--json|--path]
    if (strcmp(argv[1], "install") == 0) {
        return parse_pkg_command(argc, argv, 2, PKG_OP_INSTALL);
    }
    if (strcmp(argv[1], "update") == 0 || strcmp(argv[1], "upgrade") == 0) {
        return parse_pkg_command(argc, argv, 2, PKG_OP_UPDATE);
    }
    if (strcmp(argv[1], "uninstall") == 0 || strcmp(argv[1], "remove") == 0) {
        return parse_pkg_command(argc, argv, 2, PKG_OP_UNINSTALL);
    }
    if (strcmp(argv[1], "packages") == 0 || strcmp(argv[1], "pkgs") == 0) {
        return parse_packages_list_command(argc, argv, 2);
    }

    const char *input_file = argv[1];
    const char *target_str = argc > 2 ? argv[2] : "linux";

    // Direct interpreter run
    if (strcasecmp(target_str, "interpret") == 0 || strcasecmp(target_str, "run") == 0) {
        printf("Interpreting %s...\n\n", input_file);
        extern int interpret_file(const char *path);
        return interpret_file(input_file);
    }
    
    // Look up the target
    const TargetDescriptor *target = lookup_target(target_str);
    if (!target) {
        fprintf(stderr, "Error: Unknown target '%s'\n", target_str);
        fprintf(stderr, "Run with --help for a list of valid targets.\n");
        return 1;
    }
    
    printf("Compiling %s for %s...\n\n", input_file, target_str);
    
    // Phase 1: Read source file
    printf("[1/5] Reading source file...\n");
    char *source = read_file(input_file);
    if (!source) return 1;
    
    // Phase 2: Lexical Analysis
    printf("[2/5] Lexical analysis...\n");
    diag_set_source(input_file, source);
    int token_count;
    Token *tokens = lexer_tokenize(source, &token_count);
    printf("      Generated %d tokens\n", token_count);
    
    // Phase 3: Parsing
    printf("[3/5] Parsing...\n");
    module_reset();
    module_set_source(input_file);
    ASTNode *ast = parser_parse(tokens, token_count);
    module_set_source(NULL);
    if (!ast) {
        fprintf(stderr, "Parsing failed.\n");
        diag_clear_source();
        free(source);
        lexer_free_tokens(tokens, token_count);
        return 1;
    }
    printf("      AST created\n");
    
    // Phase 4: Semantic Analysis
    printf("[4/5] Semantic analysis...\n");
    if (!semantic_analyze(ast)) {
        fprintf(stderr, "Semantic analysis failed\n");
        diag_clear_source();
        free(source);
        lexer_free_tokens(tokens, token_count);
        parser_free_ast(ast);
        return 1;
    }
    diag_clear_source();
    printf("      Passed\n");
    
    // Phase 5: Code Generation
    printf("[5/5] Code generation for %s...\n", target_str);
    
    char *output_code = NULL;
    
    if (target->kind == TARGET_KIND_PLATFORM) {
        /* Platform target → existing codegen_generate() */
        output_code = codegen_generate(ast, target->platform);
    } else {
        /* Language target → multilang codegen */
        output_code = generate_language_code(target_str, ast, source);
    }
    
    if (!output_code) {
        fprintf(stderr, "Code generation failed\n");
        free(source);
        lexer_free_tokens(tokens, token_count);
        parser_free_ast(ast);
        return 1;
    }
    
    // Build output filename from input basename or override
    char output_file[256];
    char base_name[256];
    get_output_basename(input_file, base_name, sizeof(base_name));
    if (argc > 3) {
        snprintf(output_file, sizeof(output_file), "%s", argv[3]);
    } else if ((target->kind == TARGET_KIND_LANGUAGE &&
                strcasecmp(target_str, "java") == 0) ||
               (target->kind == TARGET_KIND_PLATFORM &&
                target->platform == PLATFORM_ANDROID)) {
        snprintf(output_file, sizeof(output_file), "SubProgram%s", target->extension);
    } else {
        snprintf(output_file, sizeof(output_file), "%s%s", base_name, target->extension);
    }
    write_file(output_file, output_code);
    
    printf("\n\u2713 Compilation successful!\n");
    printf("\u2713 Output written to: %s\n", output_file);
    
    // If it is a Linux or Windows platform target, compile directly to native machine code (zero GCC/MinGW!)
    if (target->kind == TARGET_KIND_PLATFORM && target->platform == PLATFORM_LINUX) {
        if (strstr(base_name, "..") != NULL) {
            fprintf(stderr, "Error: Output name contains path traversal: '%s'\n", base_name);
            free(source); lexer_free_tokens(tokens, token_count); parser_free_ast(ast); free(output_code);
            return 1;
        }
        char why[256] = "";
        const char *ht = native_host_target();
        const char *linux_target = (ht && strstr(ht, "-linux")) ? ht : "x86_64-linux";
        printf("\nEmitting standalone native machine code (no C compiler)...\n");
        if (native_compile_target(ast, base_name, why, sizeof(why), linux_target) == 0) {
            printf("\u2705 Native machine code compiled directly: ./%s\n", base_name);
        } else {
            fprintf(stderr, "Native compilation failed: %s\n", why);
        }
    } else if (target->kind == TARGET_KIND_PLATFORM && target->platform == PLATFORM_WINDOWS) {
        if (strstr(base_name, "..") != NULL) {
            fprintf(stderr, "Error: Output name contains path traversal: '%s'\n", base_name);
            free(source); lexer_free_tokens(tokens, token_count); parser_free_ast(ast); free(output_code);
            return 1;
        }
        char exe_name[300];
        snprintf(exe_name, sizeof(exe_name), "%s.exe", base_name);
        char why[256] = "";
        printf("\nEmitting standalone Windows PE32+ executable (no C compiler/MinGW)...\n");
        if (native_compile_target(ast, exe_name, why, sizeof(why), "x86_64-windows") == 0) {
            printf("\u2705 Native Windows executable compiled directly: %s\n", exe_name);
        } else {
            fprintf(stderr, "Native Windows compilation failed: %s\n", why);
        }
    } else if (target->kind == TARGET_KIND_PLATFORM && target->platform == PLATFORM_MACOS) {
        printf("\nNext steps:\n");
        printf("  Compile %s with your platform C compiler or use `subc` for direct native builds.\n", output_file);
    } else {
        // Print next steps for other targets, using the actual output
        // filename rather than the hardcoded literal in run_hint (BUG 7).
        char hint_base[256];
        size_t ext_len = strlen(target->extension);
        size_t of_len  = strlen(output_file);
        if (ext_len > 0 && of_len > ext_len &&
            strcmp(output_file + of_len - ext_len, target->extension) == 0) {
            snprintf(hint_base, sizeof(hint_base), "%.*s",
                     (int)(of_len - ext_len), output_file);
        } else {
            snprintf(hint_base, sizeof(hint_base), "%s", output_file);
        }
        char hint[1024];
        format_run_hint(target->run_hint, hint_base, hint, sizeof(hint));
        printf("\nNext steps:\n");
        printf("  %s\n", hint);
    }
    
    // Cleanup
    free(source);
    lexer_free_tokens(tokens, token_count);
    parser_free_ast(ast);
    free(output_code);
    
    return 0;
}
