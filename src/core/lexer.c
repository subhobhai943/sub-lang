/* ========================================
   SUB Language Lexer Implementation
   File: lexer.c
   Aligned with sub_compiler.h v2.0
   ======================================== */

#define _GNU_SOURCE
#include "sub_compiler.h"
#include "windows_compat.h"
#include "native_asm.h"

#include <stdarg.h>

/* ── Character Classification ──────────────────────────────── */

static int is_ident_start(char c) {
    return isalpha((unsigned char)c) || c == '_';
}

/* ── Dynamic Token Array ───────────────────────────────────── */

typedef struct {
    Token *data;
    int    count;
    int    capacity;
} TokenArray;

static void token_array_init(TokenArray *a, size_t hint) {
    a->capacity = hint > 256 ? (int)hint : 256;
    a->count    = 0;
    a->data     = malloc(sizeof(Token) * (size_t)a->capacity);
    if (!a->data) {
        fprintf(stderr, "Fatal: token array allocation failed\n");
        exit(1);
    }
}

static void token_array_push(TokenArray *a, Token tok) {
    if (a->count >= a->capacity) {
        a->capacity *= 2;
        a->data = realloc(a->data, sizeof(Token) * a->capacity);
        if (!a->data) {
            fprintf(stderr, "Fatal: token array realloc failed\n");
            exit(1);
        }
    }
    a->data[a->count++] = tok;
}

/* ── Token Constructors ────────────────────────────────────── */

static Token make_token(TokenType type, const char *value,
                        int line, int col) {
    Token t;
    t.type   = type;
    t.value  = value ? strdup(value) : NULL;
    t.line   = line;
    t.column = col;
    return t;
}

/* Build token from a (start, length) span — avoids strndup+free */
static Token make_token_span(TokenType type, const char *start, int len,
                             int line, int col) {
    Token t;
    t.type   = type;
    t.value  = strndup(start, len);
    t.line   = line;
    t.column = col;
    return t;
}

/* ── Lexer State ───────────────────────────────────────────── */

typedef struct {
    const char *source;
    const char *ptr;
    const char *end;
    int         line;
    int         column;
    int         error_count;
    int         skip_newlines;
} Lexer;

static char peek(Lexer *L)      { return (L->ptr < L->end) ? *L->ptr : '\0'; }
static char peek_next(Lexer *L) { return (L->ptr + 1 < L->end) ? *(L->ptr + 1) : '\0'; }

static char advance(Lexer *L) {
    if (L->ptr >= L->end) return '\0';
    char c = *L->ptr++;
    L->column++;
    return c;
}

static inline void advance_n(Lexer *L, size_t n) {
    size_t rem = (size_t)(L->end - L->ptr);
    if (n > rem) n = rem;
    L->ptr += n;
    L->column += (int)n;
}

static int g_lexer_last_error_count = 0;

int lexer_last_error_count(void) {
    return g_lexer_last_error_count;
}

static void lex_error_at(Lexer *L, int line, int col, int span_len,
                         const char *help, const char *fmt, ...) {
    L->error_count++;
    fprintf(stderr, "[line %d, col %d] Lexer error: ", line, col);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    diag_print_snippet(line, col, span_len, help);
}

static void lex_error(Lexer *L, const char *fmt, ...) {
    L->error_count++;
    fprintf(stderr, "[line %d, col %d] Lexer error: ", L->line, L->column);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    diag_print_snippet(L->line, L->column, 1, NULL);
}

/* ── Keyword Table ─────────────────────────────────────────── 
   Every keyword from the TokenType enum in sub_compiler.h.
   Sorted roughly by frequency of use for marginal lookup speed. */

typedef struct { const char *word; TokenType type; } KWEntry;

static const KWEntry kw_table[] = {
    /* Core */
    {"var",         TOKEN_VAR},
    {"const",       TOKEN_CONST},
    {"let",         TOKEN_LET},
    {"function",    TOKEN_FUNCTION},
    {"fn",          TOKEN_FUNCTION},
    {"def",         TOKEN_FUNCTION},
    {"return",      TOKEN_RETURN},
    {"if",          TOKEN_IF},
    {"elif",        TOKEN_ELIF},
    {"else",        TOKEN_ELSE},
    {"for",         TOKEN_FOR},
    {"while",       TOKEN_WHILE},
    {"do",          TOKEN_DO},
    {"end",         TOKEN_END},
    {"break",       TOKEN_BREAK},
    {"continue",    TOKEN_CONTINUE},

    /* Error handling */
    {"try",         TOKEN_TRY},
    {"catch",       TOKEN_CATCH},
    {"finally",     TOKEN_FINALLY},
    {"throw",       TOKEN_THROW},
    {"why",         TOKEN_WHY},
    {"tx",          TOKEN_TX},

    /* Embedded language names */
    {"embed",       TOKEN_EMBED},
    {"endembed",    TOKEN_ENDEMBED},
    {"cpp",         TOKEN_CPP},
    {"python",      TOKEN_PYTHON},
    {"javascript",  TOKEN_JAVASCRIPT},
    {"rust",        TOKEN_RUST},

    /* Module system & FFI */
    {"import",      TOKEN_IMPORT},
    {"ffi",         TOKEN_FFI},

    /* UI */
    {"ui",          TOKEN_UI},

    /* OOP */
    {"class",       TOKEN_CLASS},
    {"extends",     TOKEN_EXTENDS},
    {"implements",  TOKEN_IMPLEMENTS},
    {"new",         TOKEN_NEW},
    {"this",        TOKEN_THIS},
    {"super",       TOKEN_SUPER},
    {"static",      TOKEN_STATIC},
    {"private",     TOKEN_PRIVATE},
    {"public",      TOKEN_PUBLIC},
    {"protected",   TOKEN_PROTECTED},

    /* Async */
    {"async",       TOKEN_ASYNC},
    {"await",       TOKEN_AWAIT},
    {"yield",       TOKEN_YIELD},

    /* Type keywords */
    {"int",         TOKEN_INT},
    {"float",       TOKEN_FLOAT},
    {"string",      TOKEN_STRING},
    {"bool",        TOKEN_BOOL},
    {"auto",        TOKEN_AUTO},
    {"void",        TOKEN_VOID},

    /* Literals */
    {"true",        TOKEN_TRUE},
    {"false",       TOKEN_FALSE},
    {"null",        TOKEN_NULL},
    {"nil",         TOKEN_NULL},

    {NULL, 0}
};

/* ── Deprecated spellings ──────────────────────────────────────
   SUB grew several names for the same concept (var/let, function/fn/def,
   null/nil) plus a second block style. They all still work, but the docs
   teach one spelling each, and the compiler now says so once per alias per
   run - once, not per occurrence, so a large file does not drown in it. */
typedef struct {
    const char *alias;
    const char *canonical;
    const char *note;
    int          warned;
} DeprecatedSpelling;

static DeprecatedSpelling g_deprecated[] = {
    {"var",      "let",  "use 'let' to declare a variable",              0},
    {"function", "fn",   "use 'fn' to declare a function",               0},
    {"def",      "fn",   "use 'fn' to declare a function",               0},
    {"nil",      "null", "use 'null' for the empty value",               0},
    {"end",      "}",    "close blocks with '}' instead of 'end'",       0},
    {NULL, NULL, NULL, 0}
};

void lexer_reset_deprecation_warnings(void) {
    for (DeprecatedSpelling *d = g_deprecated; d->alias; d++) d->warned = 0;
}

static void warn_if_deprecated(const char *start, int len, int line) {
    if (len != 3 && len != 8) return;
    char c0 = start[0];
    if (c0 != 'v' && c0 != 'f' && c0 != 'd' && c0 != 'n' && c0 != 'e') return;
    for (DeprecatedSpelling *d = g_deprecated; d->alias; d++) {
        if ((int)strlen(d->alias) != len || memcmp(d->alias, start, (size_t)len) != 0)
            continue;
        if (d->warned) return;
        d->warned = 1;
        fprintf(stderr,
                "warning: line %d: '%s' is deprecated (still supported) - %s\n",
                line, d->alias, d->note);
        return;
    }
}

static TokenType lookup_keyword(const char *start, int len) {
    switch (len) {
        case 2:
            if (start[0] == 'i' && start[1] == 'f') return TOKEN_IF;
            if (start[0] == 'f' && start[1] == 'n') return TOKEN_FUNCTION;
            if (start[0] == 'd' && start[1] == 'o') return TOKEN_DO;
            if (start[0] == 'u' && start[1] == 'i') return TOKEN_UI;
            if (start[0] == 't' && start[1] == 'x') return TOKEN_TX;
            return TOKEN_IDENTIFIER;
        case 3:
            switch (start[0]) {
                case 'l': if (memcmp(start, "let", 3) == 0) return TOKEN_LET; break;
                case 'v': if (memcmp(start, "var", 3) == 0) return TOKEN_VAR; break;
                case 'f':
                    if (memcmp(start, "for", 3) == 0) return TOKEN_FOR;
                    if (memcmp(start, "ffi", 3) == 0) return TOKEN_FFI;
                    break;
                case 'e': if (memcmp(start, "end", 3) == 0) return TOKEN_END; break;
                case 'i': if (memcmp(start, "int", 3) == 0) return TOKEN_INT; break;
                case 'd': if (memcmp(start, "def", 3) == 0) return TOKEN_FUNCTION; break;
                case 'n':
                    if (memcmp(start, "new", 3) == 0) return TOKEN_NEW;
                    if (memcmp(start, "nil", 3) == 0) return TOKEN_NULL;
                    break;
                case 't': if (memcmp(start, "try", 3) == 0) return TOKEN_TRY; break;
                case 'w': if (memcmp(start, "why", 3) == 0) return TOKEN_WHY; break;
                case 'c': if (memcmp(start, "cpp", 3) == 0) return TOKEN_CPP; break;
                default: break;
            }
            return TOKEN_IDENTIFIER;
        case 4:
            switch (start[0]) {
                case 'e':
                    if (memcmp(start, "else", 4) == 0) return TOKEN_ELSE;
                    if (memcmp(start, "elif", 4) == 0) return TOKEN_ELIF;
                    break;
                case 't':
                    if (memcmp(start, "true", 4) == 0) return TOKEN_TRUE;
                    if (memcmp(start, "this", 4) == 0) return TOKEN_THIS;
                    break;
                case 'n': if (memcmp(start, "null", 4) == 0) return TOKEN_NULL; break;
                case 'b': if (memcmp(start, "bool", 4) == 0) return TOKEN_BOOL; break;
                case 'a': if (memcmp(start, "auto", 4) == 0) return TOKEN_AUTO; break;
                case 'v': if (memcmp(start, "void", 4) == 0) return TOKEN_VOID; break;
                case 'r': if (memcmp(start, "rust", 4) == 0) return TOKEN_RUST; break;
                default: break;
            }
            return TOKEN_IDENTIFIER;
        case 5:
            switch (start[0]) {
                case 'w': if (memcmp(start, "while", 5) == 0) return TOKEN_WHILE; break;
                case 'f':
                    if (memcmp(start, "false", 5) == 0) return TOKEN_FALSE;
                    if (memcmp(start, "float", 5) == 0) return TOKEN_FLOAT;
                    break;
                case 'c':
                    if (memcmp(start, "const", 5) == 0) return TOKEN_CONST;
                    if (memcmp(start, "class", 5) == 0) return TOKEN_CLASS;
                    if (memcmp(start, "catch", 5) == 0) return TOKEN_CATCH;
                    break;
                case 'b': if (memcmp(start, "break", 5) == 0) return TOKEN_BREAK; break;
                case 't': if (memcmp(start, "throw", 5) == 0) return TOKEN_THROW; break;
                case 'e': if (memcmp(start, "embed", 5) == 0) return TOKEN_EMBED; break;
                case 's': if (memcmp(start, "super", 5) == 0) return TOKEN_SUPER; break;
                case 'a':
                    if (memcmp(start, "async", 5) == 0) return TOKEN_ASYNC;
                    if (memcmp(start, "await", 5) == 0) return TOKEN_AWAIT;
                    break;
                case 'y': if (memcmp(start, "yield", 5) == 0) return TOKEN_YIELD; break;
                default: break;
            }
            return TOKEN_IDENTIFIER;
        case 6:
            switch (start[0]) {
                case 'r': if (memcmp(start, "return", 6) == 0) return TOKEN_RETURN; break;
                case 's':
                    if (memcmp(start, "string", 6) == 0) return TOKEN_STRING;
                    if (memcmp(start, "static", 6) == 0) return TOKEN_STATIC;
                    break;
                case 'i': if (memcmp(start, "import", 6) == 0) return TOKEN_IMPORT; break;
                case 'p':
                    if (memcmp(start, "public", 6) == 0) return TOKEN_PUBLIC;
                    if (memcmp(start, "python", 6) == 0) return TOKEN_PYTHON;
                    break;
                default: break;
            }
            return TOKEN_IDENTIFIER;
        case 7:
            if (start[0] == 'e' && memcmp(start, "extends", 7) == 0) return TOKEN_EXTENDS;
            if (start[0] == 'f' && memcmp(start, "finally", 7) == 0) return TOKEN_FINALLY;
            if (start[0] == 'p' && memcmp(start, "private", 7) == 0) return TOKEN_PRIVATE;
            return TOKEN_IDENTIFIER;
        case 8:
            if (start[0] == 'f' && memcmp(start, "function", 8) == 0) return TOKEN_FUNCTION;
            if (start[0] == 'c' && memcmp(start, "continue", 8) == 0) return TOKEN_CONTINUE;
            if (start[0] == 'e' && memcmp(start, "endembed", 8) == 0) return TOKEN_ENDEMBED;
            return TOKEN_IDENTIFIER;
        case 9:
            if (start[0] == 'p' && memcmp(start, "protected", 9) == 0) return TOKEN_PROTECTED;
            return TOKEN_IDENTIFIER;
        case 10:
            if (start[0] == 'i' && memcmp(start, "implements", 10) == 0) return TOKEN_IMPLEMENTS;
            if (start[0] == 'j' && memcmp(start, "javascript", 10) == 0) return TOKEN_JAVASCRIPT;
            return TOKEN_IDENTIFIER;
        default:
            (void)kw_table;
            return TOKEN_IDENTIFIER;
    }
}

/* ── Whitespace & Comment Skipping ─────────────────────────── */

static void skip_whitespace_and_comments(Lexer *L) {
    for (;;) {
        char c = peek(L);

        /* Spaces, tabs, carriage returns (assembly SIMD accelerated) */
        if (c == ' ' || c == '\t' || c == '\r') {
            size_t n = sub_asm_skip_hws(L->ptr, (size_t)(L->end - L->ptr));
            advance_n(L, n);
            continue;
        }

        /* Single-line comment: // ... or # ... (except #embed / #endembed) */
        if (c == '/' && peek_next(L) == '/') {
            size_t n = sub_asm_scan_eol(L->ptr, (size_t)(L->end - L->ptr));
            advance_n(L, n);
            continue;
        }
        if (c == '#') {
            if (strncmp(L->ptr, "#embed", 6) == 0 || strncmp(L->ptr, "#endembed", 9) == 0) {
                break;
            }
            size_t n = sub_asm_scan_eol(L->ptr, (size_t)(L->end - L->ptr));
            advance_n(L, n);
            continue;
        }

        /* Block comment: supports nested slash-star ... star-slash blocks. */
        if (c == '/' && peek_next(L) == '*') {
            int start_line = L->line;
            advance(L);  /* '/' */
            advance(L);  /* '*' */
            int depth = 1;
            while (peek(L) && depth > 0) {
                if (peek(L) == '/' && peek_next(L) == '*') {
                    advance(L); advance(L);
                    depth++;
                } else if (peek(L) == '*' && peek_next(L) == '/') {
                    advance(L); advance(L);
                    depth--;
                } else {
                    if (peek(L) == '\n') {
                        L->line++;
                        L->column = 0;
                    }
                    advance(L);
                }
            }
            if (depth > 0)
                lex_error(L, "Unterminated block comment starting at line %d",
                          start_line);
            continue;
        }

        break;
    }
}

/* ── Escape Processing for Strings ─────────────────────────── */

static char* process_escapes(const char *raw, int len, Lexer *L) {
    char *buf = malloc(len + 1);
    int o = 0;
    for (int i = 0; i < len; i++) {
        if (raw[i] == '\\' && i + 1 < len) {
            i++;
            switch (raw[i]) {
                case 'n':  buf[o++] = '\n'; break;
                case 't':  buf[o++] = '\t'; break;
                case 'r':  buf[o++] = '\r'; break;
                case '\\': buf[o++] = '\\'; break;
                case '\'': buf[o++] = '\''; break;
                case '"':  buf[o++] = '"';  break;
                case '$':  buf[o++] = '$';  break;
                case '0':  buf[o++] = '\0'; break;
                case 'x': {
                    /* \xHH — two hex digits */
                    if (i + 2 < len &&
                        isxdigit((unsigned char)raw[i+1]) &&
                        isxdigit((unsigned char)raw[i+2])) {
                        char hex[3] = { raw[i+1], raw[i+2], '\0' };
                        buf[o++] = (char)strtol(hex, NULL, 16);
                        i += 2;
                    } else {
                        lex_error(L, "Invalid hex escape");
                        buf[o++] = 'x';
                        if (i + 1 < len) {
                            i++;
                        }
                    }
                    break;
                }
                default:
                    lex_error(L, "Unknown escape '\\%c'", raw[i]);
                    buf[o++] = raw[i];
                    break;
            }
        } else {
            buf[o++] = raw[i];
        }
    }
    buf[o] = '\0';
    return buf;
}

/* ── String Scanning (with ${expr} interpolation in double quotes) ── */

static void lex_range(Lexer *L, TokenArray *arr);

/* Quick pre-scan: does this double-quoted string (starting right after `"`)
   contain any unescaped `${` before its closing `"`? */
static int double_string_has_interpolation(const char *p, const char *end) {
    while (p < end && *p != '"') {
        if (*p == '\\' && p + 1 < end) {
            p += 2;
            continue;
        }
        if (*p == '$' && p + 1 < end && p[1] == '{') {
            return 1;
        }
        p++;
    }
    return 0;
}

static void scan_string_tokens(Lexer *L, TokenArray *arr) {
    int start_line = L->line;
    int start_col  = L->column;
    char quote = advance(L);          /* consume opening quote */

    /* Fast path: single-quoted, backtick, or plain double-quoted strings without ${...} */
    if (quote != '"' || !double_string_has_interpolation(L->ptr, L->end)) {
        const char *start = L->ptr;

        while (peek(L) && peek(L) != quote) {
            if (peek(L) == '\n') {
                L->line++;
                L->column = 0;
            }
            if (peek(L) == '\\' && peek_next(L))
                advance(L);           /* skip past backslash */
            advance(L);
        }

        int raw_len = (int)(L->ptr - start);

        if (!peek(L)) {
            lex_error_at(L, start_line, start_col, 1,
                         "add a closing quote to terminate this string literal",
                         "Unterminated string starting at line %d, col %d",
                         start_line, start_col);
        } else {
            advance(L);               /* consume closing quote */
        }

        Token tok;
        tok.type   = TOKEN_STRING_LITERAL;
        tok.value  = process_escapes(start, raw_len, L);
        tok.line   = start_line;
        tok.column = start_col;
        token_array_push(arr, tok);
        return;
    }

    /* Double-quoted string with ${expr} interpolation:
       Desugar `"a ${x} b ${y}"` -> `("a " + str(x) + " b " + str(y))`
       so every runtime, native target, and transpiler supports it identically. */
    token_array_push(arr, make_token(TOKEN_LPAREN, "(", start_line, start_col));
    int part_count = 0;
    int terminated = 0;

    while (peek(L)) {
        int chunk_line = L->line;
        int chunk_col  = L->column;
        const char *chunk_start = L->ptr;

        while (peek(L) && peek(L) != '"') {
            if (peek(L) == '\\' && peek_next(L)) {
                advance(L);
                if (peek(L) == '\n') {
                    L->line++;
                    L->column = 0;
                }
                advance(L);
                continue;
            }
            if (peek(L) == '$' && peek_next(L) == '{') {
                break;
            }
            if (peek(L) == '\n') {
                L->line++;
                L->column = 0;
            }
            advance(L);
        }

        int chunk_len = (int)(L->ptr - chunk_start);
        if (chunk_len > 0) {
            if (part_count > 0) {
                token_array_push(arr, make_token(TOKEN_OPERATOR, "+", chunk_line, chunk_col));
            }
            Token lit;
            lit.type   = TOKEN_STRING_LITERAL;
            lit.value  = process_escapes(chunk_start, chunk_len, L);
            lit.line   = chunk_line;
            lit.column = chunk_col;
            token_array_push(arr, lit);
            part_count++;
        }

        if (peek(L) == '"') {
            advance(L);               /* consume closing quote */
            terminated = 1;
            break;
        }

        if (peek(L) == '$' && peek_next(L) == '{') {
            int interp_line = L->line;
            int interp_col  = L->column;
            advance(L);               /* '$' */
            advance(L);               /* '{' */

            const char *expr_start = L->ptr;
            int expr_line = L->line;
            int expr_col  = L->column;

            int depth = 1;
            while (peek(L) && depth > 0) {
                char ch = peek(L);
                if (ch == '"' || ch == '\'' || ch == '`') {
                    char q = advance(L);
                    while (peek(L) && peek(L) != q) {
                        if (peek(L) == '\\' && peek_next(L)) {
                            advance(L);
                            if (peek(L) == '\n') { L->line++; L->column = 0; }
                            advance(L);
                            continue;
                        }
                        if (peek(L) == '\n') { L->line++; L->column = 0; }
                        advance(L);
                    }
                    if (peek(L) == q) advance(L);
                    continue;
                }
                if (ch == '/' && peek_next(L) == '/') {
                    while (peek(L) && peek(L) != '\n') advance(L);
                    continue;
                }
                if (ch == '{') {
                    depth++;
                    advance(L);
                    continue;
                }
                if (ch == '}') {
                    depth--;
                    if (depth == 0) break;
                    advance(L);
                    continue;
                }
                if (ch == '\n') {
                    L->line++;
                    L->column = 0;
                }
                advance(L);
            }

            if (depth > 0) {
                lex_error_at(L, interp_line, interp_col, 2,
                             "add a matching '}' to close the string interpolation",
                             "Unterminated interpolation '${' in string");
                break;
            }

            const char *expr_end = L->ptr;
            advance(L);               /* consume matching '}' */

            /* Check for empty/whitespace-only interpolation */
            const char *t = expr_start;
            while (t < expr_end && (*t == ' ' || *t == '\t' || *t == '\r' || *t == '\n')) t++;
            if (t >= expr_end) {
                lex_error_at(L, interp_line, interp_col, 3,
                             "place an expression inside ${...}, e.g. \"${value}\"",
                             "Empty interpolation expression '${}' in string");
                continue;
            }

            if (part_count > 0) {
                token_array_push(arr, make_token(TOKEN_OPERATOR, "+", interp_line, interp_col));
            }
            token_array_push(arr, make_token(TOKEN_IDENTIFIER, "str", interp_line, interp_col));
            token_array_push(arr, make_token(TOKEN_LPAREN, "(", interp_line, interp_col));

            Lexer sub = {
                .source        = L->source,
                .ptr           = expr_start,
                .end           = expr_end,
                .line          = expr_line,
                .column        = expr_col,
                .error_count   = 0,
                .skip_newlines = 1
            };
            lex_range(&sub, arr);
            L->error_count += sub.error_count;

            token_array_push(arr, make_token(TOKEN_RPAREN, ")", L->line, L->column > 1 ? L->column - 1 : 1));
            part_count++;
        }
    }

    if (!terminated) {
        lex_error_at(L, start_line, start_col, 1,
                     "add a closing '\"' to terminate this interpolated string",
                     "Unterminated string starting at line %d, col %d",
                     start_line, start_col);
    }

    if (part_count == 0) {
        token_array_push(arr, make_token(TOKEN_STRING_LITERAL, "", start_line, start_col));
    }
    token_array_push(arr, make_token(TOKEN_RPAREN, ")", L->line, L->column > 1 ? L->column - 1 : 1));
}

/* ── Number Scanning (supports '_' digit separators) ───────── */

static int is_digit_in_base(char c, int base) {
    unsigned char uc = (unsigned char)c;
    if (base == 16) return isxdigit(uc);
    if (base == 10) return isdigit(uc);
    if (base == 8)  return (c >= '0' && c <= '7');
    if (base == 2)  return (c == '0' || c == '1');
    return 0;
}

/* Consume digits and valid single '_' separators in `base`, appending normalized
   digits (without '_') into `buf`. Returns count of digits consumed. */
static int scan_digits_sep(Lexer *L, int base, char *buf, size_t *len, size_t cap) {
    int digits = 0;
    int prev_sep = 0;
    int sep_line = L->line;
    int sep_col  = L->column;

    while (peek(L)) {
        char c = peek(L);
        if (is_digit_in_base(c, base)) {
            if (*len + 1 < cap) buf[(*len)++] = c;
            advance(L);
            digits++;
            prev_sep = 0;
        } else if (c == '_') {
            if (digits == 0) {
                lex_error_at(L, L->line, L->column, 1,
                             "underscore separators may only appear between digits",
                             "Invalid leading underscore in numeric literal");
            } else if (prev_sep) {
                lex_error_at(L, L->line, L->column, 1,
                             "use a single '_' between digits, e.g. 1_000",
                             "Consecutive underscores are not allowed in numeric literal");
            }
            sep_line = L->line;
            sep_col  = L->column;
            advance(L);
            prev_sep = 1;
        } else {
            break;
        }
    }

    if (prev_sep) {
        lex_error_at(L, sep_line, sep_col, 1,
                     "remove the trailing '_' from this numeric literal",
                     "Trailing underscore is not allowed in numeric literal");
    }
    return digits;
}

static Token scan_number(Lexer *L) {
    int start_line    = L->line;
    int start_col     = L->column;
    const char *start = L->ptr;
    char norm[256];
    size_t nlen = 0;

    /* Hex: 0x... */
    if (peek(L) == '0' && (peek_next(L) == 'x' || peek_next(L) == 'X')) {
        norm[nlen++] = advance(L);
        norm[nlen++] = advance(L);    /* 0x */
        if (scan_digits_sep(L, 16, norm, &nlen, sizeof(norm)) == 0)
            lex_error(L, "Expected hex digits after '0x'");
        norm[nlen] = '\0';
        return make_token_span(TOKEN_NUMBER, norm, (int)nlen, start_line, start_col);
    }

    /* Binary: 0b... */
    if (peek(L) == '0' && (peek_next(L) == 'b' || peek_next(L) == 'B')) {
        norm[nlen++] = advance(L);
        norm[nlen++] = advance(L);    /* 0b */
        if (scan_digits_sep(L, 2, norm, &nlen, sizeof(norm)) == 0)
            lex_error(L, "Expected binary digits after '0b'");
        if (isdigit((unsigned char)peek(L)))
            lex_error(L, "Invalid digit in binary literal");
        norm[nlen] = '\0';
        return make_token_span(TOKEN_NUMBER, norm, (int)nlen, start_line, start_col);
    }

    /* Octal: 0o... */
    if (peek(L) == '0' && (peek_next(L) == 'o' || peek_next(L) == 'O')) {
        norm[nlen++] = advance(L);
        norm[nlen++] = advance(L);    /* 0o */
        if (scan_digits_sep(L, 8, norm, &nlen, sizeof(norm)) == 0)
            lex_error(L, "Expected octal digits after '0o'");
        if (isdigit((unsigned char)peek(L)))
            lex_error(L, "Invalid digit in octal literal");
        norm[nlen] = '\0';
        return make_token_span(TOKEN_NUMBER, norm, (int)nlen, start_line, start_col);
    }

    /* Fast path for plain decimal integers/floats without '_' */
    size_t fast_int = sub_asm_scan_digits(L->ptr, (size_t)(L->end - L->ptr));
    const char *after_int = L->ptr + fast_int;
    int needs_norm = (after_int < L->end && *after_int == '_');
    if (!needs_norm && after_int < L->end && *after_int == '.' &&
        !(after_int + 1 < L->end && after_int[1] == '.')) {
        const char *fstart = after_int + 1;
        size_t fast_frac = sub_asm_scan_digits(fstart, (size_t)(L->end - fstart));
        if (fstart + fast_frac < L->end && fstart[fast_frac] == '_') needs_norm = 1;
        else if (fstart + fast_frac < L->end && (fstart[fast_frac] == 'e' || fstart[fast_frac] == 'E')) {
            const char *ep = fstart + fast_frac + 1;
            if (ep < L->end && (*ep == '+' || *ep == '-')) ep++;
            size_t fast_exp = sub_asm_scan_digits(ep, (size_t)(L->end - ep));
            if (ep + fast_exp < L->end && ep[fast_exp] == '_') needs_norm = 1;
        }
    } else if (!needs_norm && after_int < L->end && (*after_int == 'e' || *after_int == 'E')) {
        const char *ep = after_int + 1;
        if (ep < L->end && (*ep == '+' || *ep == '-')) ep++;
        size_t fast_exp = sub_asm_scan_digits(ep, (size_t)(L->end - ep));
        if (ep + fast_exp < L->end && ep[fast_exp] == '_') needs_norm = 1;
    }

    if (!needs_norm) {
        /* Original zero-copy fast path */
        advance_n(L, fast_int);
        if (peek(L) == '.' && peek_next(L) != '.') {
            advance(L);               /* consume '.' */
            advance_n(L, sub_asm_scan_digits(L->ptr, (size_t)(L->end - L->ptr)));
        }
        if (peek(L) == 'e' || peek(L) == 'E') {
            advance(L);
            if (peek(L) == '+' || peek(L) == '-')
                advance(L);
            if (!isdigit((unsigned char)peek(L)))
                lex_error(L, "Expected digit after exponent");
            advance_n(L, sub_asm_scan_digits(L->ptr, (size_t)(L->end - L->ptr)));
        }
        int len = (int)(L->ptr - start);
        return make_token_span(TOKEN_NUMBER, start, len, start_line, start_col);
    }

    /* Normalized path for numbers containing '_' digit separators */
    scan_digits_sep(L, 10, norm, &nlen, sizeof(norm));

    if (peek(L) == '.' && peek_next(L) != '.') {
        if (nlen + 1 < sizeof(norm)) norm[nlen++] = advance(L);
        else advance(L);
        if (peek(L) == '_') {
            lex_error_at(L, L->line, L->column, 1,
                         "remove '_' directly after decimal point",
                         "Underscore cannot appear adjacent to decimal point");
        }
        scan_digits_sep(L, 10, norm, &nlen, sizeof(norm));
    }

    if (peek(L) == 'e' || peek(L) == 'E') {
        if (nlen + 1 < sizeof(norm)) norm[nlen++] = advance(L);
        else advance(L);
        if (peek(L) == '+' || peek(L) == '-') {
            if (nlen + 1 < sizeof(norm)) norm[nlen++] = advance(L);
            else advance(L);
        }
        if (scan_digits_sep(L, 10, norm, &nlen, sizeof(norm)) == 0)
            lex_error(L, "Expected digit after exponent");
    }

    norm[nlen] = '\0';
    return make_token_span(TOKEN_NUMBER, norm, (int)nlen, start_line, start_col);
}

/* ── Identifier / Keyword Scanning ─────────────────────────── */

static Token scan_identifier(Lexer *L) {
    int start_col    = L->column;
    const char *start = L->ptr;

    size_t n = sub_asm_scan_ident(L->ptr, (size_t)(L->end - L->ptr));
    advance_n(L, n);

    int len = (int)n;
    TokenType type = lookup_keyword(start, len);
    if (type != TOKEN_IDENTIFIER) warn_if_deprecated(start, len, L->line);

    return make_token_span(type, start, len, L->line, start_col);
}

/* ── Operator / Punctuation Scanning ───────────────────────── */

static Token scan_operator_or_punct(Lexer *L) {
    int start_col = L->column;
    char c = advance(L);
    char n = peek(L);

    switch (c) {
        /* ── Punctuation ── */
        case '(': return make_token(TOKEN_LPAREN,    "(", L->line, start_col);
        case ')': return make_token(TOKEN_RPAREN,    ")", L->line, start_col);
        case '{': return make_token(TOKEN_LBRACE,    "{", L->line, start_col);
        case '}': return make_token(TOKEN_RBRACE,    "}", L->line, start_col);
        case '[': return make_token(TOKEN_LBRACKET,  "[", L->line, start_col);
        case ']': return make_token(TOKEN_RBRACKET,  "]", L->line, start_col);
        case ',': return make_token(TOKEN_COMMA,     ",", L->line, start_col);
        case ';': return make_token(TOKEN_SEMICOLON, ";", L->line, start_col);
        case '?': return make_token(TOKEN_QUESTION,  "?", L->line, start_col);
        case ':': return make_token(TOKEN_COLON,     ":", L->line, start_col);
        case '@': return make_token(TOKEN_OPERATOR,  "@", L->line, start_col);

        /* ── Dot or ".." range ── */
        case '.':
            if (n == '.') {
                advance(L);
                return make_token(TOKEN_OPERATOR, "..", L->line, start_col);
            }
            return make_token(TOKEN_DOT, ".", L->line, start_col);

        /* ── Compound operators ── */
        case '+': {
            if (n == '=') { advance(L); return make_token(TOKEN_OPERATOR, "+=", L->line, start_col); }
            if (n == '+') { advance(L); return make_token(TOKEN_OPERATOR, "++", L->line, start_col); }
            return make_token(TOKEN_OPERATOR, "+", L->line, start_col);
        }
        case '-': {
            if (n == '=') { advance(L); return make_token(TOKEN_OPERATOR, "-=", L->line, start_col); }
            if (n == '-') { advance(L); return make_token(TOKEN_OPERATOR, "--", L->line, start_col); }
            if (n == '>') { advance(L); return make_token(TOKEN_OPERATOR, "->", L->line, start_col); }
            return make_token(TOKEN_OPERATOR, "-", L->line, start_col);
        }
        case '*': {
            if (n == '=') { advance(L); return make_token(TOKEN_OPERATOR, "*=", L->line, start_col); }
            if (n == '*') {
                advance(L);
                if (peek(L) == '=') { advance(L); return make_token(TOKEN_OPERATOR, "**=", L->line, start_col); }
                return make_token(TOKEN_OPERATOR, "**", L->line, start_col);
            }
            return make_token(TOKEN_OPERATOR, "*", L->line, start_col);
        }
        case '/': {
            if (n == '=') { advance(L); return make_token(TOKEN_OPERATOR, "/=", L->line, start_col); }
            return make_token(TOKEN_OPERATOR, "/", L->line, start_col);
        }
        case '%': {
            if (n == '=') { advance(L); return make_token(TOKEN_OPERATOR, "%=", L->line, start_col); }
            return make_token(TOKEN_OPERATOR, "%", L->line, start_col);
        }
        case '=': {
            if (n == '=') { advance(L); return make_token(TOKEN_OPERATOR, "==", L->line, start_col); }
            if (n == '>') { advance(L); return make_token(TOKEN_ARROW,    "=>", L->line, start_col); }
            return make_token(TOKEN_OPERATOR, "=", L->line, start_col);
        }
        case '!': {
            if (n == '=') { advance(L); return make_token(TOKEN_OPERATOR, "!=", L->line, start_col); }
            return make_token(TOKEN_OPERATOR, "!", L->line, start_col);
        }
        case '<': {
            if (n == '=') { advance(L); return make_token(TOKEN_OPERATOR, "<=", L->line, start_col); }
            if (n == '<') {
                advance(L);
                if (peek(L) == '=') { advance(L); return make_token(TOKEN_OPERATOR, "<<=", L->line, start_col); }
                return make_token(TOKEN_OPERATOR, "<<", L->line, start_col);
            }
            return make_token(TOKEN_OPERATOR, "<", L->line, start_col);
        }
        case '>': {
            if (n == '=') { advance(L); return make_token(TOKEN_OPERATOR, ">=", L->line, start_col); }
            if (n == '>') {
                advance(L);
                if (peek(L) == '=') { advance(L); return make_token(TOKEN_OPERATOR, ">>=", L->line, start_col); }
                return make_token(TOKEN_OPERATOR, ">>", L->line, start_col);
            }
            return make_token(TOKEN_OPERATOR, ">", L->line, start_col);
        }
        case '&': {
            if (n == '&') { advance(L); return make_token(TOKEN_OPERATOR, "&&", L->line, start_col); }
            if (n == '=') { advance(L); return make_token(TOKEN_OPERATOR, "&=", L->line, start_col); }
            return make_token(TOKEN_OPERATOR, "&", L->line, start_col);
        }
        case '|': {
            if (n == '|') { advance(L); return make_token(TOKEN_OPERATOR, "||", L->line, start_col); }
            if (n == '=') { advance(L); return make_token(TOKEN_OPERATOR, "|=", L->line, start_col); }
            return make_token(TOKEN_OPERATOR, "|", L->line, start_col);
        }
        case '^': {
            if (n == '=') { advance(L); return make_token(TOKEN_OPERATOR, "^=", L->line, start_col); }
            return make_token(TOKEN_OPERATOR, "^", L->line, start_col);
        }
        case '~':
            return make_token(TOKEN_OPERATOR, "~", L->line, start_col);

        default:
            break;
    }

    /* Should not reach here — caller checks before calling */
    char buf[2] = {c, '\0'};
    return make_token(TOKEN_OPERATOR, buf, L->line, start_col);
}

/* ── Character dispatch helpers ────────────────────────────── */

static int is_operator_or_punct_start(char c) {
    return  c == '(' || c == ')' || c == '{' || c == '}' ||
            c == '[' || c == ']' || c == ',' || c == ';' ||
            c == '?' || c == ':' || c == '@' ||
            c == '.' || c == '+' || c == '-' || c == '*' ||
            c == '/' || c == '%' || c == '=' || c == '!' ||
            c == '<' || c == '>' || c == '&' || c == '|' ||
            c == '^' || c == '~';
}

/* ── Main Tokenizer ────────────────────────────────────────── */

static void lex_range(Lexer *L, TokenArray *arr) {
    while (peek(L)) {
        /* Skip whitespace and comments first */
        skip_whitespace_and_comments(L);
        if (!peek(L)) break;

        char c = peek(L);

        /* ── Newlines ── */
        if (c == '\n') {
            if (!L->skip_newlines) {
                token_array_push(arr,
                    make_token(TOKEN_NEWLINE, NULL, L->line, L->column));
            }
            advance(L);
            L->line++;
            L->column = 1;
            continue;
        }

        /* ── String literals (with ${expr} interpolation for double quotes) ── */
        if (c == '"' || c == '\'' || c == '`') {
            scan_string_tokens(L, arr);
            continue;
        }

        /* ── Numbers ── */
        if (isdigit((unsigned char)c)) {
            token_array_push(arr, scan_number(L));
            continue;
        }

        /* ── Leading-dot float: .5 ── */
        if (c == '.' && isdigit((unsigned char)peek_next(L))) {
            token_array_push(arr, scan_number(L));
            continue;
        }

        /* ── #embed and #endembed ── */
        if (c == '#' &&
            (((size_t)(L->end - L->ptr) >= 6 && memcmp(L->ptr, "#embed", 6) == 0) ||
             ((size_t)(L->end - L->ptr) >= 9 && memcmp(L->ptr, "#endembed", 9) == 0))) {
            int start_col = L->column;
            if ((size_t)(L->end - L->ptr) >= 6 && memcmp(L->ptr, "#embed", 6) == 0) {
                for (int k = 0; k < 6; k++) advance(L);
                token_array_push(arr, make_token(TOKEN_EMBED, "embed", L->line, start_col));
            } else {
                for (int k = 0; k < 9; k++) advance(L);
                token_array_push(arr, make_token(TOKEN_ENDEMBED, "endembed", L->line, start_col));
            }
            continue;
        }

        /* ── Identifiers and keywords ── */
        if (is_ident_start(c)) {
            token_array_push(arr, scan_identifier(L));
            continue;
        }

        /* ── Operators and punctuation ── */
        if (is_operator_or_punct_start(c)) {
            token_array_push(arr, scan_operator_or_punct(L));
            continue;
        }

        /* ── Unknown character ── */
        lex_error(L, "Unexpected character '%c' (0x%02X)",
                  c, (unsigned char)c);
        advance(L);
    }
}

Token* lexer_tokenize(const char *source, int *token_count) {
    if (!source || !token_count) {
        if (token_count) *token_count = 0;
        return NULL;
    }

    size_t src_len = strlen(source);
    Lexer L = {
        .source        = source,
        .ptr           = source,
        .end           = source + src_len,
        .line          = 1,
        .column        = 1,
        .error_count   = 0,
        .skip_newlines = 0
    };

    TokenArray arr;
    token_array_init(&arr, src_len / 4 + 64);

    lex_range(&L, &arr);

    /* EOF sentinel */
    token_array_push(&arr, make_token(TOKEN_EOF, NULL, L.line, L.column));

    *token_count = arr.count;
    g_lexer_last_error_count = L.error_count;

    if (L.error_count > 0)
        fprintf(stderr, "Lexer finished with %d error(s)\n", L.error_count);

    return arr.data;
}

/* ── Cleanup ───────────────────────────────────────────────── */

void lexer_free_tokens(Token *tokens, int count) {
    if (!tokens) return;
    for (int i = 0; i < count; i++) {
        free(tokens[i].value);   /* free(NULL) is safe per C standard */
    }
    free(tokens);
}

/* ── Debug helper ──────────────────────────────────────────── */

const char* token_type_to_string(TokenType type) {
    switch (type) {
        case TOKEN_VAR:            return "VAR";
        case TOKEN_CONST:          return "CONST";
        case TOKEN_LET:            return "LET";
        case TOKEN_FUNCTION:       return "FUNCTION";
        case TOKEN_IF:             return "IF";
        case TOKEN_ELIF:           return "ELIF";
        case TOKEN_ELSE:           return "ELSE";
        case TOKEN_FOR:            return "FOR";
        case TOKEN_WHILE:          return "WHILE";
        case TOKEN_DO:             return "DO";
        case TOKEN_RETURN:         return "RETURN";
        case TOKEN_END:            return "END";
        case TOKEN_BREAK:          return "BREAK";
        case TOKEN_CONTINUE:       return "CONTINUE";
        case TOKEN_TRY:            return "TRY";
        case TOKEN_CATCH:          return "CATCH";
        case TOKEN_FINALLY:        return "FINALLY";
        case TOKEN_THROW:          return "THROW";
        case TOKEN_WHY:            return "WHY";
        case TOKEN_TX:             return "TX";
        case TOKEN_EMBED:          return "EMBED";
        case TOKEN_ENDEMBED:       return "ENDEMBED";
        case TOKEN_CPP:            return "CPP";
        case TOKEN_C:              return "C";
        case TOKEN_PYTHON:         return "PYTHON";
        case TOKEN_JAVASCRIPT:     return "JAVASCRIPT";
        case TOKEN_RUST:           return "RUST";
        case TOKEN_IMPORT:         return "IMPORT";
        case TOKEN_UI:             return "UI";
        case TOKEN_FFI:            return "FFI";
        case TOKEN_CLASS:          return "CLASS";
        case TOKEN_EXTENDS:        return "EXTENDS";
        case TOKEN_IMPLEMENTS:     return "IMPLEMENTS";
        case TOKEN_NEW:            return "NEW";
        case TOKEN_THIS:           return "THIS";
        case TOKEN_SUPER:          return "SUPER";
        case TOKEN_STATIC:         return "STATIC";
        case TOKEN_PRIVATE:        return "PRIVATE";
        case TOKEN_PUBLIC:         return "PUBLIC";
        case TOKEN_PROTECTED:      return "PROTECTED";
        case TOKEN_ASYNC:          return "ASYNC";
        case TOKEN_AWAIT:          return "AWAIT";
        case TOKEN_YIELD:          return "YIELD";
        case TOKEN_INT:            return "INT";
        case TOKEN_FLOAT:          return "FLOAT";
        case TOKEN_STRING:         return "STRING_TYPE";
        case TOKEN_BOOL:           return "BOOL";
        case TOKEN_AUTO:           return "AUTO";
        case TOKEN_VOID:           return "VOID";
        case TOKEN_IDENTIFIER:     return "IDENTIFIER";
        case TOKEN_NUMBER:         return "NUMBER";
        case TOKEN_STRING_LITERAL: return "STRING_LITERAL";
        case TOKEN_TRUE:           return "TRUE";
        case TOKEN_FALSE:          return "FALSE";
        case TOKEN_NULL:           return "NULL";
        case TOKEN_OPERATOR:       return "OPERATOR";
        case TOKEN_ARROW:          return "ARROW";
        case TOKEN_QUESTION:       return "QUESTION";
        case TOKEN_COLON:          return "COLON";
        case TOKEN_SEMICOLON:      return "SEMICOLON";
        case TOKEN_LPAREN:         return "LPAREN";
        case TOKEN_RPAREN:         return "RPAREN";
        case TOKEN_LBRACE:         return "LBRACE";
        case TOKEN_RBRACE:         return "RBRACE";
        case TOKEN_LBRACKET:       return "LBRACKET";
        case TOKEN_RBRACKET:       return "RBRACKET";
        case TOKEN_DOT:            return "DOT";
        case TOKEN_COMMA:          return "COMMA";
        case TOKEN_NEWLINE:        return "NEWLINE";
        case TOKEN_EOF:            return "EOF";
        default:                   return "UNKNOWN";
    }
}
