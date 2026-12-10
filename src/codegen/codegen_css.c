/* ========================================
   SUB Language - CSS3 Transpiler
   Translates SUB design tokens (let/const), style objects (with nested
   pseudo-selectors & @media queries), classes, UI components, and
   #embed css blocks into clean, valid, flat CSS3.
   File: src/codegen/codegen_css.c
   ======================================== */

#define _GNU_SOURCE
#include "codegen_css.h"
#include "codegen_infer.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} CssSB;

static CssSB* csb_new(void) {
    CssSB *s = (CssSB*)malloc(sizeof(CssSB));
    if (!s) return NULL;
    s->cap = 2048;
    s->len = 0;
    s->buf = (char*)malloc(s->cap);
    if (!s->buf) { free(s); return NULL; }
    s->buf[0] = '\0';
    return s;
}

static void csb_free(CssSB *s) {
    if (!s) return;
    free(s->buf);
    free(s);
}

static char* csb_take(CssSB *s) {
    if (!s) return NULL;
    char *r = s->buf;
    free(s);
    return r;
}

static void csb_fmt(CssSB *s, const char *fmt, ...) {
    if (!s) return;
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) { va_end(ap2); return; }
    if (s->len + (size_t)need + 1 > s->cap) {
        size_t ncap = s->cap * 2;
        while (ncap < s->len + (size_t)need + 1) ncap *= 2;
        char *nb = (char*)realloc(s->buf, ncap);
        if (!nb) { va_end(ap2); return; }
        s->buf = nb;
        s->cap = ncap;
    }
    vsnprintf(s->buf + s->len, s->cap - s->len, fmt, ap2);
    s->len += (size_t)need;
    va_end(ap2);
}

static ASTNode* css_block_first(ASTNode *node) {
    if (!node) return NULL;
    if (node->body) return node->body;
    if (node->children && node->child_count > 0) return node->children[0];
    if (node->left) return node->left;
    return NULL;
}

/* Convert camelCase or snake_case identifier into kebab-case CSS identifier.
   Preserves leading "--" custom properties verbatim (converting underscores to dashes). */
static void css_kebab_name(const char *raw, char *out, size_t n) {
    if (!raw || !raw[0] || n < 2) {
        if (n > 0) out[0] = '\0';
        return;
    }
    size_t j = 0;
    int is_custom = (raw[0] == '-' && raw[1] == '-');
    size_t i = 0;
    if (is_custom && n > 3) {
        out[j++] = '-';
        out[j++] = '-';
        i = 2;
    }
    for (; raw[i] && j + 2 < n; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c == '_') {
            if (j > 0 && out[j - 1] != '-') out[j++] = '-';
        } else if (isupper(c)) {
            if (j > (is_custom ? 2u : 0u) && out[j - 1] != '-' &&
                i > 0 && islower((unsigned char)raw[i - 1])) {
                out[j++] = '-';
            }
            out[j++] = (char)tolower(c);
        } else if (isalnum(c) || c == '-') {
            out[j++] = (char)c;
        }
    }
    out[j] = '\0';
}

/* Sanitize a CSS value string to prevent brace injection or </style> breakout */
static void css_sanitize_val(const char *raw, char *out, size_t n) {
    if (!raw || n < 2) { if (n > 0) out[0] = '\0'; return; }
    size_t j = 0;
    for (size_t i = 0; raw[i] && j + 1 < n; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c == '{' || c == '}' || c == ';' || c == '\r' || c == '\n') continue;
        if (c == '<' && raw[i + 1] == '/') continue;
        out[j++] = (char)c;
    }
    out[j] = '\0';
}

/* Standard HTML element names that map directly to element selectors */
static int css_is_html_tag(const char *name) {
    static const char *tags[] = {
        "html", "body", "header", "nav", "main", "footer", "section", "article",
        "aside", "h1", "h2", "h3", "h4", "h5", "h6", "p", "a", "span", "div",
        "button", "input", "textarea", "select", "label", "form", "ul", "ol",
        "li", "table", "thead", "tbody", "tr", "th", "td", "img", "code", "pre",
        "blockquote", "hr", "canvas", "svg", NULL
    };
    if (!name) return 0;
    for (int i = 0; tags[i]; i++)
        if (strcmp(name, tags[i]) == 0) return 1;
    return 0;
}

static int css_is_token_container(const char *name) {
    if (!name) return 0;
    return strcmp(name, "theme") == 0 || strcmp(name, "tokens") == 0 ||
           strcmp(name, "root") == 0 || strcmp(name, "vars") == 0;
}

static void css_make_selector(const char *name, char *out, size_t n) {
    if (!name || !name[0]) { snprintf(out, n, ".sub-element"); return; }
    char kebab[128];
    if (strncmp(name, "id_", 3) == 0 && name[3]) {
        css_kebab_name(name + 3, kebab, sizeof(kebab));
        snprintf(out, n, "#%s", kebab);
    } else if (css_is_html_tag(name)) {
        snprintf(out, n, "%s", name);
    } else {
        css_kebab_name(name, kebab, sizeof(kebab));
        snprintf(out, n, ".%s", kebab[0] ? kebab : "sub-element");
    }
}

/* Track declared scalar tokens so references inside rules emit var(--name) */
#define CSS_MAX_TOKENS 256

typedef struct {
    char  sub_name[128];
    char  css_var[140];   /* "--kebab-name" */
    char  val[256];
} CssToken;

typedef struct {
    CssSB   *root_vars;
    CssSB   *rules;
    CssSB   *media;
    CssToken tokens[CSS_MAX_TOKENS];
    int      ntokens;
    int      emitted_ui_window;
    int      emitted_ui_label;
    int      emitted_ui_button;
    int      emitted_ui_input;
    int      has_ui;
} CssCtx;

static const char* css_find_token_var(CssCtx *C, const char *sub_name) {
    if (!sub_name) return NULL;
    for (int i = 0; i < C->ntokens; i++)
        if (strcmp(C->tokens[i].sub_name, sub_name) == 0)
            return C->tokens[i].css_var;
    return NULL;
}

static void css_add_token(CssCtx *C, const char *sub_name, const char *val) {
    if (!sub_name || !val || !val[0]) return;
    char kebab[128];
    css_kebab_name(sub_name, kebab, sizeof(kebab));
    if (!kebab[0]) return;
    char var_name[140];
    if (kebab[0] == '-' && kebab[1] == '-')
        snprintf(var_name, sizeof(var_name), "%s", kebab);
    else
        snprintf(var_name, sizeof(var_name), "--%s", kebab);

    /* Update existing token if redefined */
    for (int i = 0; i < C->ntokens; i++) {
        if (strcmp(C->tokens[i].sub_name, sub_name) == 0) {
            snprintf(C->tokens[i].val, sizeof(C->tokens[i].val), "%s", val);
            return;
        }
    }
    if (C->ntokens < CSS_MAX_TOKENS) {
        CssToken *t = &C->tokens[C->ntokens++];
        snprintf(t->sub_name, sizeof(t->sub_name), "%s", sub_name);
        snprintf(t->css_var, sizeof(t->css_var), "%s", var_name);
        snprintf(t->val, sizeof(t->val), "%s", val);
    }
}

/* True when a CSS property or token name expects a pixel length for bare numbers */
static int css_needs_px(const char *prop_name) {
    if (!prop_name || !prop_name[0]) return 0;
    static const char *unitless[] = {
        "opacity", "z-index", "line-height", "font-weight", "flex",
        "flex-grow", "flex-shrink", "order", "scale", "zoom",
        "column-count", "columns", "orphans", "widows", "tab-size",
        NULL
    };
    for (int i = 0; unitless[i]; i++) {
        if (strcmp(prop_name, unitless[i]) == 0) return 0;
    }
    static const char *length_hints[] = {
        "width", "height", "padding", "margin", "radius", "gap",
        "size", "spacing", "top", "bottom", "left", "right",
        "inset", "offset", "indent", "outline-width", "border-width",
        NULL
    };
    for (int i = 0; length_hints[i]; i++) {
        if (strstr(prop_name, length_hints[i]) != NULL) return 1;
    }
    return 0;
}

/* Map bare pseudo-class/element object keys ("hover", "before") to ":" or "::" */
static const char *css_bare_pseudo_prefix(const char *k) {
    if (!k || !k[0]) return NULL;
    static const char *pclasses[] = {
        "hover", "focus", "active", "visited", "disabled", "enabled",
        "checked", "focus-visible", "focus-within", "first-child",
        "last-child", "only-child", "empty", "target", NULL
    };
    for (int i = 0; pclasses[i]; i++) {
        if (strcmp(k, pclasses[i]) == 0) return ":";
    }
    static const char *pelems[] = {
        "before", "after", "placeholder", "selection", "first-line",
        "first-letter", "marker", "backdrop", NULL
    };
    for (int i = 0; pelems[i]; i++) {
        if (strcmp(k, pelems[i]) == 0) return "::";
    }
    return NULL;
}

/* Format a SUB expression into a CSS property value string */
static int css_format_expr(CssCtx *C, ASTNode *expr, const char *prop_name,
                           char *out, size_t n) {
    if (!expr || n < 2) return 0;
    out[0] = '\0';

    if (expr->type == AST_LITERAL) {
        if (expr_is_null_literal(expr)) {
            snprintf(out, n, "none");
            return 1;
        }
        if (expr->data_type == TYPE_STRING) {
            char clean[256];
            css_sanitize_val(expr->value ? expr->value : "", clean, sizeof(clean));
            if (prop_name && strcmp(prop_name, "content") == 0 &&
                clean[0] != '"' && clean[0] != '\'') {
                snprintf(out, n, "\"%s\"", clean);
            } else {
                snprintf(out, n, "%s", clean);
            }
            return 1;
        }
        if (expr->data_type == TYPE_BOOL) {
            /* Booleans are rarely CSS values, skip or map sensibly */
            snprintf(out, n, "%s", (expr->value && strcmp(expr->value, "true") == 0) ? "1" : "0");
            return 1;
        }
        if (expr->value) {
            char clean[128];
            css_sanitize_val(expr->value, clean, sizeof(clean));
            if ((expr->data_type == TYPE_INT || expr->data_type == TYPE_FLOAT) &&
                strcmp(clean, "0") != 0 && strcmp(clean, "0.0") != 0 &&
                css_needs_px(prop_name)) {
                snprintf(out, n, "%spx", clean);
            } else {
                snprintf(out, n, "%s", clean);
            }
            return 1;
        }
        return 0;
    }

    if (expr->type == AST_UNARY_EXPR && expr->value && strcmp(expr->value, "-") == 0) {
        char inner[256];
        if (css_format_expr(C, expr->right ? expr->right : expr->left, prop_name, inner, sizeof(inner))) {
            snprintf(out, n, "-%s", inner);
            return 1;
        }
        return 0;
    }

    if (expr->type == AST_IDENTIFIER && expr->value) {
        const char *v = css_find_token_var(C, expr->value);
        if (v) {
            snprintf(out, n, "var(%s)", v);
            return 1;
        }
        return 0;
    }

    if (expr->type == AST_BINARY_EXPR && expr->value && strcmp(expr->value, "+") == 0) {
        char lhs[256], rhs[256];
        if (css_format_expr(C, expr->left, NULL, lhs, sizeof(lhs)) &&
            css_format_expr(C, expr->right, NULL, rhs, sizeof(rhs))) {
            size_t ll = strlen(lhs);
            if (ll >= n) ll = n - 1;
            memcpy(out, lhs, ll);
            size_t rem = n - 1 - ll;
            size_t rl = strlen(rhs);
            if (rl > rem) rl = rem;
            memcpy(out + ll, rhs, rl);
            out[ll + rl] = '\0';
            return 1;
        }
        return 0;
    }

    if (expr->type == AST_ARRAY_LITERAL && expr->child_count > 0) {
        int comma_list = (prop_name &&
                          (strcmp(prop_name, "font-family") == 0 ||
                           strcmp(prop_name, "box-shadow") == 0 ||
                           strcmp(prop_name, "transition") == 0));
        size_t pos = 0;
        for (int i = 0; i < expr->child_count; i++) {
            char item[128];
            if (!css_format_expr(C, expr->children[i], NULL, item, sizeof(item)))
                continue;
            const char *sep = (pos == 0) ? "" : (comma_list ? ", " : " ");
            int w = snprintf(out + pos, n - pos, "%s%s", sep, item);
            if (w > 0 && (size_t)w < n - pos) pos += (size_t)w;
        }
        return pos > 0;
    }

    return 0;
}

/* Check if an object key is a nested CSS rule (@media, :hover, ::after, > .child, .sub) */
static int css_is_nested_selector_key(const char *k) {
    if (!k || !k[0]) return 0;
    return k[0] == ':' || k[0] == '.' || k[0] == '#' || k[0] == '>' ||
           k[0] == '&' || k[0] == '@' || k[0] == '[';
}

/* Emit a CSS object literal as a rule block plus any flat nested pseudo/media rules */
static void css_emit_object_rule(CssCtx *C, const char *selector, ASTNode *obj,
                                 CssSB *target_sb, const char *indent) {
    if (!obj || obj->type != AST_OBJECT_LITERAL) return;
    CssSB *decls = csb_new();
    if (!decls) return;

    /* Pass 1: scalar CSS property declarations */
    for (int i = 0; i < obj->child_count; i++) {
        ASTNode *pair = obj->children[i];
        if (!pair || !pair->value || !pair->right) continue;
        if (pair->right->type == AST_OBJECT_LITERAL || css_is_nested_selector_key(pair->value))
            continue;
        char prop[128];
        css_kebab_name(pair->value, prop, sizeof(prop));
        if (!prop[0]) continue;
        char val[320];
        if (css_format_expr(C, pair->right, prop, val, sizeof(val)) && val[0]) {
            csb_fmt(decls, "%s    %s: %s;\n", indent, prop, val);
        }
    }

    if (decls->len > 0) {
        csb_fmt(target_sb, "%s%s {\n%s%s}\n\n", indent, selector, decls->buf, indent);
    }
    csb_free(decls);

    /* Pass 2: nested pseudo-selectors, child selectors, and @media blocks (flattened!) */
    for (int i = 0; i < obj->child_count; i++) {
        ASTNode *pair = obj->children[i];
        if (!pair || !pair->value || !pair->right) continue;
        if (pair->right->type != AST_OBJECT_LITERAL) continue;

        const char *k = pair->value;
        char clean_k[192];
        css_sanitize_val(k, clean_k, sizeof(clean_k));
        if (!clean_k[0]) continue;

        if (strncmp(clean_k, "@media", 6) == 0 || strncmp(clean_k, "@supports", 9) == 0) {
            CssSB *inner = csb_new();
            if (inner) {
                css_emit_object_rule(C, selector, pair->right, inner, "    ");
                if (inner->len > 0) {
                    /* Trim trailing extra newline inside @media */
                    while (inner->len > 1 && inner->buf[inner->len - 1] == '\n' &&
                           inner->buf[inner->len - 2] == '\n') {
                        inner->buf[--inner->len] = '\0';
                    }
                    csb_fmt(C->media, "%s {\n%s}\n\n", clean_k, inner->buf);
                }
                csb_free(inner);
            }
        } else {
            char sub_sel[256];
            char kebab_k[192];
            css_kebab_name(clean_k, kebab_k, sizeof(kebab_k));
            const char *pseudo_pfx = css_bare_pseudo_prefix(kebab_k);
            if (clean_k[0] == '&') {
                snprintf(sub_sel, sizeof(sub_sel), "%s%s", selector, clean_k + 1);
            } else if (clean_k[0] == ':') {
                snprintf(sub_sel, sizeof(sub_sel), "%s%s", selector, clean_k);
            } else if (pseudo_pfx) {
                snprintf(sub_sel, sizeof(sub_sel), "%s%s%s", selector, pseudo_pfx, kebab_k);
            } else {
                snprintf(sub_sel, sizeof(sub_sel), "%s %s", selector, clean_k);
            }
            css_emit_object_rule(C, sub_sel, pair->right, target_sb, indent);
        }
    }
}

/* Collect style assignments inside a UI component body (e.g. color = "#fff") */
static void css_collect_ui_props(CssCtx *C, ASTNode *body, CssSB *decls) {
    if (!body) return;
    for (ASTNode *s = css_block_first(body); s; s = s->next) {
        if ((s->type == AST_VAR_DECL || s->type == AST_CONST_DECL) && s->value && s->right) {
            char prop[128], val[320];
            css_kebab_name(s->value, prop, sizeof(prop));
            if (prop[0] && css_format_expr(C, s->right, prop, val, sizeof(val)) && val[0])
                csb_fmt(decls, "    %s: %s;\n", prop, val);
        } else if (s->type == AST_ASSIGN_STMT && s->left && s->right) {
            const char *pname = NULL;
            if (s->left->type == AST_IDENTIFIER) pname = s->left->value;
            else if (s->left->type == AST_MEMBER_ACCESS) pname = s->left->value;
            if (pname) {
                char prop[128], val[320];
                css_kebab_name(pname, prop, sizeof(prop));
                if (prop[0] && css_format_expr(C, s->right, prop, val, sizeof(val)) && val[0])
                    csb_fmt(decls, "    %s: %s;\n", prop, val);
            }
        }
    }
}

static void css_walk_ast(CssCtx *C, ASTNode *node, int top_level) {
    if (!node) return;
    switch (node->type) {
        case AST_PROGRAM:
        case AST_BLOCK:
            for (ASTNode *stmt = css_block_first(node); stmt; stmt = stmt->next)
                css_walk_ast(C, stmt, top_level);
            break;

        case AST_VAR_DECL:
        case AST_CONST_DECL: {
            if (!node->value || !node->right) break;
            if (node->right->type == AST_OBJECT_LITERAL) {
                if (css_is_token_container(node->value)) {
                    for (int i = 0; i < node->right->child_count; i++) {
                        ASTNode *pair = node->right->children[i];
                        if (!pair || !pair->value || !pair->right) continue;
                        if (pair->right->type == AST_OBJECT_LITERAL) continue;
                        char prop[128], val[256];
                        css_kebab_name(pair->value, prop, sizeof(prop));
                        if (css_format_expr(C, pair->right, prop, val, sizeof(val)) && val[0])
                            css_add_token(C, pair->value, val);
                    }
                } else {
                    char sel[160];
                    css_make_selector(node->value, sel, sizeof(sel));
                    css_emit_object_rule(C, sel, node->right, C->rules, "");
                }
            } else if (top_level &&
                       (node->right->type == AST_LITERAL ||
                        node->right->type == AST_UNARY_EXPR ||
                        node->right->type == AST_BINARY_EXPR ||
                        node->right->type == AST_ARRAY_LITERAL)) {
                char prop[128], val[256];
                css_kebab_name(node->value, prop, sizeof(prop));
                if (css_format_expr(C, node->right, prop, val, sizeof(val)) && val[0])
                    css_add_token(C, node->value, val);
            }
            break;
        }

        case AST_CLASS_DECL: {
            if (!node->value) break;
            char sel[160];
            css_make_selector(node->value, sel, sizeof(sel));
            CssSB *decls = csb_new();
            if (!decls) break;
            for (ASTNode *f = css_block_first(node->body ? node->body : node); f; f = f->next) {
                if ((f->type == AST_VAR_DECL || f->type == AST_CONST_DECL) && f->value && f->right) {
                    char prop[128], val[320];
                    css_kebab_name(f->value, prop, sizeof(prop));
                    if (prop[0] && css_format_expr(C, f->right, prop, val, sizeof(val)) && val[0])
                        csb_fmt(decls, "    %s: %s;\n", prop, val);
                }
            }
            if (decls->len > 0) {
                csb_fmt(C->rules, "%s {\n%s}\n\n", sel, decls->buf);
            }
            csb_free(decls);
            break;
        }

        case AST_UI_COMPONENT: {
            C->has_ui = 1;
            char kebab[128];
            css_kebab_name(node->value ? node->value : "component", kebab, sizeof(kebab));
            CssSB *extra = csb_new();
            if (node->body && extra) css_collect_ui_props(C, node->body, extra);
            csb_fmt(C->rules, ".sub-%s {\n", kebab[0] ? kebab : "component");
            csb_fmt(C->rules, "    display: block;\n");
            csb_fmt(C->rules, "    box-sizing: border-box;\n");
            csb_fmt(C->rules, "    margin: 8px 0;\n");
            csb_fmt(C->rules, "    padding: 10px 14px;\n");
            csb_fmt(C->rules, "    font-family: inherit;\n");
            if (extra && extra->len > 0) csb_fmt(C->rules, "%s", extra->buf);
            csb_fmt(C->rules, "}\n\n");
            csb_free(extra);
            /* Emit child UI rules AFTER closing the parent rule (valid flat CSS3!) */
            if (node->body) css_walk_ast(C, node->body, 0);
            break;
        }

        case AST_UI_WINDOW: {
            C->has_ui = 1;
            if (!C->emitted_ui_window) {
                C->emitted_ui_window = 1;
                CssSB *extra = csb_new();
                if (node->body && extra) css_collect_ui_props(C, node->body, extra);
                csb_fmt(C->rules, ".sub-window {\n");
                csb_fmt(C->rules, "    display: flex;\n");
                csb_fmt(C->rules, "    flex-direction: column;\n");
                csb_fmt(C->rules, "    min-height: 100vh;\n");
                csb_fmt(C->rules, "    padding: 24px;\n");
                csb_fmt(C->rules, "    gap: 16px;\n");
                csb_fmt(C->rules, "    box-sizing: border-box;\n");
                if (extra && extra->len > 0) csb_fmt(C->rules, "%s", extra->buf);
                csb_fmt(C->rules, "}\n\n");
                csb_free(extra);
            }
            if (node->body) css_walk_ast(C, node->body, 0);
            break;
        }

        case AST_UI_LABEL: {
            C->has_ui = 1;
            if (!C->emitted_ui_label) {
                C->emitted_ui_label = 1;
                csb_fmt(C->rules, ".sub-label {\n    display: block;\n    margin: 4px 0;\n}\n\n");
            }
            if (node->body) css_walk_ast(C, node->body, 0);
            break;
        }

        case AST_UI_BUTTON: {
            C->has_ui = 1;
            if (!C->emitted_ui_button) {
                C->emitted_ui_button = 1;
                csb_fmt(C->rules,
                    ".sub-button {\n"
                    "    display: inline-block;\n"
                    "    padding: 8px 16px;\n"
                    "    font-size: 14px;\n"
                    "    cursor: pointer;\n"
                    "    border: 1px solid var(--border-color);\n"
                    "    border-radius: 4px;\n"
                    "    background: #f7f7f7;\n"
                    "    transition: background 0.2s;\n"
                    "}\n"
                    ".sub-button:hover {\n"
                    "    background: #e7e7e7;\n"
                    "}\n"
                    ".sub-button:active {\n"
                    "    background: #d7d7d7;\n"
                    "}\n\n");
            }
            if (node->body) css_walk_ast(C, node->body, 0);
            break;
        }

        case AST_UI_INPUT: {
            C->has_ui = 1;
            if (!C->emitted_ui_input) {
                C->emitted_ui_input = 1;
                csb_fmt(C->rules,
                    ".sub-input {\n"
                    "    display: block;\n"
                    "    width: 100%%;\n"
                    "    padding: 8px 12px;\n"
                    "    font-size: 14px;\n"
                    "    border: 1px solid var(--border-color);\n"
                    "    border-radius: 4px;\n"
                    "    box-sizing: border-box;\n"
                    "}\n"
                    ".sub-input:focus {\n"
                    "    outline: none;\n"
                    "    border-color: var(--accent-color);\n"
                    "}\n\n");
            }
            if (node->body) css_walk_ast(C, node->body, 0);
            break;
        }

        case AST_CALL_EXPR: {
            /* Only emit .ui-<name> for explicit `ui.<widget>(...)` calls */
            if (node->left && node->left->type == AST_MEMBER_ACCESS &&
                node->left->left && node->left->left->type == AST_IDENTIFIER &&
                node->left->left->value && strcmp(node->left->left->value, "ui") == 0 &&
                node->left->value) {
                C->has_ui = 1;
                char kebab[128];
                css_kebab_name(node->left->value, kebab, sizeof(kebab));
                if (kebab[0]) {
                    csb_fmt(C->rules, ".ui-%s {\n    display: inline-block;\n    padding: 6px 12px;\n}\n\n",
                            kebab);
                }
            }
            break;
        }

        case AST_MEMBER_ACCESS:
            /* Null-safe no-op (previously crashed when node->left->value was NULL) */
            break;

        default:
            break;
    }
}

/* Extract all #embed css ... #endembed blocks cleanly */
static char* css_extract_embedded(const char *source) {
    if (!source) return NULL;
    CssSB *sb = csb_new();
    if (!sb) return NULL;
    const char *p = source;
    while ((p = strstr(p, "#embed css")) != NULL) {
        const char *after = p + 10;
        if (*after && *after != ' ' && *after != '\t' && *after != '\r' && *after != '\n') {
            p = after;
            continue;
        }
        const char *nl = strchr(after, '\n');
        if (!nl) break;
        const char *start = nl + 1;
        const char *end = strstr(start, "#endembed");
        if (!end) break;
        for (const char *q = start; q < end; q++)
            csb_fmt(sb, "%c", *q);
        if (sb->len > 0 && sb->buf[sb->len - 1] != '\n')
            csb_fmt(sb, "\n");
        p = end + 9;
    }
    if (sb->len == 0) {
        csb_free(sb);
        return NULL;
    }
    return csb_take(sb);
}

char* codegen_css(ASTNode *ast, const char *source) {
    CssCtx *C = (CssCtx*)calloc(1, sizeof(CssCtx));
    if (!C) return NULL;
    C->root_vars = csb_new();
    C->rules     = csb_new();
    C->media     = csb_new();
    if (!C->root_vars || !C->rules || !C->media) {
        csb_free(C->root_vars); csb_free(C->rules); csb_free(C->media); free(C);
        return NULL;
    }

    /* Walk AST to collect design tokens, style objects, classes, and UI components */
    css_walk_ast(C, ast, 1);

    CssSB *out = csb_new();
    if (!out) {
        csb_free(C->root_vars); csb_free(C->rules); csb_free(C->media); free(C);
        return NULL;
    }

    csb_fmt(out, "/* Generated CSS3 by SUB Compiler */\n\n");
    csb_fmt(out, ":root {\n");
    csb_fmt(out, "    --font-family: system-ui, -apple-system, sans-serif;\n");
    csb_fmt(out, "    --bg-color: #ffffff;\n");
    csb_fmt(out, "    --text-color: #1a1a1a;\n");
    csb_fmt(out, "    --accent-color: #4a90e2;\n");
    csb_fmt(out, "    --border-color: #cccccc;\n");
    for (int i = 0; i < C->ntokens; i++) {
        csb_fmt(out, "    %s: %s;\n", C->tokens[i].css_var, C->tokens[i].val);
    }
    csb_fmt(out, "}\n\n");

    csb_fmt(out, "* {\n");
    csb_fmt(out, "    box-sizing: border-box;\n");
    csb_fmt(out, "    margin: 0;\n");
    csb_fmt(out, "    padding: 0;\n");
    csb_fmt(out, "}\n\n");

    csb_fmt(out, "body {\n");
    csb_fmt(out, "    font-family: var(--font-family);\n");
    csb_fmt(out, "    color: var(--text-color);\n");
    csb_fmt(out, "    background: var(--bg-color);\n");
    csb_fmt(out, "    margin: 0;\n");
    csb_fmt(out, "    padding: 24px;\n");
    csb_fmt(out, "    line-height: 1.5;\n");
    csb_fmt(out, "}\n\n");

    char *embedded = css_extract_embedded(source);
    if (embedded) {
        csb_fmt(out, "/* Embedded CSS */\n%s\n", embedded);
        free(embedded);
    }

    if (C->rules->len > 0) {
        csb_fmt(out, "%s", C->rules->buf);
    }

    if (C->media->len > 0) {
        csb_fmt(out, "%s", C->media->buf);
    }

    if (C->has_ui) {
        csb_fmt(out, "/* Responsive utilities */\n");
        csb_fmt(out, "@media (max-width: 640px) {\n");
        csb_fmt(out, "    body { padding: 12px; }\n");
        csb_fmt(out, "    .sub-button { width: 100%%; }\n");
        csb_fmt(out, "    .sub-input { width: 100%%; }\n");
        csb_fmt(out, "}\n");
    }

    csb_free(C->root_vars);
    csb_free(C->rules);
    csb_free(C->media);
    free(C);
    return csb_take(out);
}
