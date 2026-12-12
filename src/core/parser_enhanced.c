/* ========================================
   SUB Language Enhanced Parser
   Full recursive-descent parser for SUB language
   File: parser_enhanced.c
   ======================================== */

#define _GNU_SOURCE
#include "sub_compiler.h"
#include "windows_compat.h"
#include "module.h"

#include <stdarg.h>

/* Parser state */
typedef struct {
    Token *tokens;
    int token_count;
    int current;
    int had_error;
    int panic_mode;
} ParserState;

/* Forward declarations */
static ASTNode* parse_statement(ParserState *state);
static ASTNode* parse_expression(ParserState *state);
static ASTNode* parse_unary(ParserState *state);
static ASTNode* parse_do_while(ParserState *state);
static ASTNode* parse_try(ParserState *state);
static ASTNode* parse_throw(ParserState *state);
static ASTNode* parse_switch(ParserState *state);
static ASTNode* parse_import(ParserState *state);

/* String builder for embed blocks */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} StringBuffer;

static bool sb_init(StringBuffer *sb) {
    sb->cap = 256;
    sb->len = 0;
    sb->data = malloc(sb->cap);
    if (!sb->data) {
        return false;
    }
    sb->data[0] = '\0';
    return true;
}

static bool sb_grow(StringBuffer *sb, size_t needed) {
    if (sb->len + needed + 1 <= sb->cap) return true;
    size_t new_cap = sb->cap;
    while (new_cap < sb->len + needed + 1) {
        size_t next_cap = new_cap * 2;
        if (next_cap <= new_cap) return false; /* Overflow detected */
        new_cap = next_cap;
    }
    char *next = realloc(sb->data, new_cap);
    if (!next) return false;
    sb->data = next;
    sb->cap = new_cap;
    return true;
}

static bool sb_append(StringBuffer *sb, const char *text) {
    if (!text) return true;
    size_t needed = strlen(text);
    if (!sb_grow(sb, needed)) return false;
    memcpy(sb->data + sb->len, text, needed);
    sb->len += needed;
    sb->data[sb->len] = '\0';
    return true;
}

static bool sb_append_char(StringBuffer *sb, char c) {
    if (!sb_grow(sb, 1)) return false;
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
    return true;
}

static void sb_free(StringBuffer *sb) {
    if (!sb) return;
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

/* Create AST node */
static ASTNode* create_node(ASTNodeType type, const Token *tok, const char *value) {
    ASTNode *node = calloc(1, sizeof(ASTNode));
    if (!node) {
        fprintf(stderr, "Error: Failed to allocate memory for AST node\n");
        return NULL;
    }
    node->type = type;
    node->value = value ? strdup(value) : NULL;
    if (value && !node->value) {
        fprintf(stderr, "Error: Failed to allocate memory for AST node value\n");
        free(node);
        return NULL;
    }
    node->resolved_depth = -1;
    node->resolved_slot = -1;
    node->line = tok ? tok->line : 0;
    node->column = tok ? tok->column : 0;
    return node;
}

static bool add_child(ASTNode *parent, ASTNode *child) {
    if (!parent || !child) return false;
    if (parent->child_count >= parent->child_cap) {
        int new_cap = parent->child_cap ? parent->child_cap * 2 : 4;
        ASTNode **next = realloc(parent->children, sizeof(ASTNode*) * (size_t)new_cap);
        if (!next) {
            fprintf(stderr, "Error: Failed to grow AST children\n");
            return false;
        }
        parent->children = next;
        parent->child_cap = new_cap;
    }
    parent->children[parent->child_count++] = child;
    return true;
}

/* Get current token */
static Token* current_token(ParserState *state) {
    if (!state || !state->tokens || state->token_count <= 0) return NULL;
    if (state->current >= state->token_count) {
        return &state->tokens[state->token_count - 1];
    }
    return &state->tokens[state->current];
}

/* Advance to next token */
static void advance(ParserState *state) {
    if (state && state->current < state->token_count - 1) {
        state->current++;
    }
}

/* Check if current token matches type */
static bool match(ParserState *state, TokenType type) {
    Token *tok = current_token(state);
    return tok && tok->type == type;
}

static bool check_operator(ParserState *state, const char *op) {
    Token *tok = current_token(state);
    return tok && tok->type == TOKEN_OPERATOR && tok->value && strcmp(tok->value, op) == 0;
}

/* Error reporting */
static void parser_error(ParserState *state, const char *fmt, ...) {
    state->had_error = 1;
    Token *tok = current_token(state);

    char msg[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);

    int line = tok ? tok->line : 0;
    int col  = tok ? tok->column : 0;
    fprintf(stderr, "[line %d, col %d] Parse error", line, col);
    if (tok && tok->value) {
        fprintf(stderr, " near '%s'", tok->value);
    }
    fprintf(stderr, ": %s\n", msg);

    const char *help = NULL;
    if (tok && tok->type == TOKEN_EOF) {
        if (strstr(msg, "'}'")) help = "check for an unclosed '{' block above";
        else if (strstr(msg, "')'")) help = "check for an unclosed '(' parenthesis above";
        else if (strstr(msg, "']'")) help = "check for an unclosed '[' bracket above";
    } else if (tok && tok->value && strcmp(tok->value, "=") == 0 && strstr(msg, "Expected")) {
        help = "use '==' for equality comparison, or '=' only in assignments";
    }

    int span = (tok && tok->value && tok->value[0]) ? (int)strlen(tok->value) : 1;
    diag_print_snippet(line, col, span, help);

    if (!state->panic_mode) {
        state->panic_mode = 1;
    }
}

static void synchronize(ParserState *state) {
    state->panic_mode = 0;
    while (!match(state, TOKEN_EOF)) {
        if (match(state, TOKEN_NEWLINE) || match(state, TOKEN_SEMICOLON)) {
            advance(state);
            return;
        }
        switch (current_token(state)->type) {
            case TOKEN_VAR:
            case TOKEN_CONST:
            case TOKEN_LET:
            case TOKEN_FUNCTION:
            case TOKEN_RETURN:
            case TOKEN_IF:
            case TOKEN_FOR:
            case TOKEN_WHILE:
            case TOKEN_DO:
            case TOKEN_TRY:
            case TOKEN_THROW:
            case TOKEN_BREAK:
            case TOKEN_CONTINUE:
            case TOKEN_IMPORT:
            case TOKEN_FFI:
                return;
            default:
                advance(state);
        }
    }
}

/* Expect a specific token type */
static Token* expect(ParserState *state, TokenType type, const char *message) {
    if (match(state, type)) {
        Token *tok = current_token(state);
        advance(state);
        return tok;
    }
    parser_error(state, "%s", message);
    return NULL;
}

static void skip_separators(ParserState *state) {
    while (match(state, TOKEN_NEWLINE) || match(state, TOKEN_SEMICOLON)) {
        advance(state);
    }
}

static bool peek_after_separators_is(ParserState *state, TokenType a, TokenType b) {
    if (!state || !state->tokens) return false;
    int i = state->current;
    while (i < state->token_count &&
           (state->tokens[i].type == TOKEN_NEWLINE ||
            state->tokens[i].type == TOKEN_SEMICOLON)) {
        i++;
    }
    if (i >= state->token_count) return false;
    TokenType t = state->tokens[i].type;
    return t == a || t == b;
}

/* Type parsing helpers */
static DataType data_type_from_token(Token *tok) {
    if (!tok) return TYPE_UNKNOWN;
    switch (tok->type) {
        case TOKEN_INT: return TYPE_INT;
        case TOKEN_FLOAT: return TYPE_FLOAT;
        case TOKEN_STRING: return TYPE_STRING;
        case TOKEN_BOOL: return TYPE_BOOL;
        case TOKEN_VOID: return TYPE_VOID;
        case TOKEN_AUTO: return TYPE_AUTO;
        default: return TYPE_UNKNOWN;
    }
}


/* ========================================
   Expression Parsing
   ======================================== */

static ASTNode* parse_expression(ParserState *state);

static ASTNode* parse_primary(ParserState *state) {
    Token *tok = current_token(state);
    if (!tok) return NULL;

    if (match(state, TOKEN_WHY)) {
        advance(state);
        ASTNode *node = create_node(AST_WHY_EXPR, tok, "why");
        if (!node) return NULL;
        if (match(state, TOKEN_LPAREN)) {
            advance(state);
            node->right = parse_expression(state);
            expect(state, TOKEN_RPAREN, "Expected ')' after why expression");
        } else {
            node->right = parse_unary(state);
        }
        return node;
    }

    if (match(state, TOKEN_NUMBER)) {
        ASTNode *node = create_node(AST_LITERAL, tok, tok->value);
        if (!node) return NULL;
        bool is_f = false;
        if (sub_classify_number_literal(tok->value, &is_f, NULL)) {
            node->data_type = is_f ? TYPE_FLOAT : TYPE_INT;
        } else {
            node->data_type = strchr(tok->value, '.') ? TYPE_FLOAT : TYPE_INT;
        }
        advance(state);
        return node;
    }

    if (match(state, TOKEN_STRING_LITERAL)) {
        ASTNode *node = create_node(AST_LITERAL, tok, tok->value);
        if (!node) return NULL;
        node->data_type = TYPE_STRING;
        advance(state);
        return node;
    }

    if (match(state, TOKEN_TRUE) || match(state, TOKEN_FALSE)) {
        ASTNode *node = create_node(AST_LITERAL, tok, tok->value);
        if (!node) return NULL;
        node->data_type = TYPE_BOOL;
        advance(state);
        return node;
    }

    if (match(state, TOKEN_NULL)) {
        ASTNode *node = create_node(AST_LITERAL, tok, tok->value);
        if (!node) return NULL;
        node->data_type = TYPE_NULL;
        advance(state);
        return node;
    }

    if (match(state, TOKEN_IDENTIFIER) || match(state, TOKEN_INT) || match(state, TOKEN_FLOAT) || match(state, TOKEN_STRING) || match(state, TOKEN_BOOL) || match(state, TOKEN_UI)) {
        ASTNode *ident = create_node(AST_IDENTIFIER, tok, tok->value ? tok->value : "ui");
        if (!ident) return NULL;
        advance(state);
        return ident;
    }

    if (match(state, TOKEN_LPAREN)) {
        advance(state);
        ASTNode *expr = parse_expression(state);
        expect(state, TOKEN_RPAREN, "Expected ')' after expression");
        return expr;
    }

    if (match(state, TOKEN_LBRACKET)) {
        Token *start = tok;
        advance(state);
        ASTNode *array = create_node(AST_ARRAY_LITERAL, start, NULL);
        if (!array) return NULL;

        skip_separators(state);
        if (!match(state, TOKEN_RBRACKET)) {
            while (true) {
                ASTNode *elem = parse_expression(state);
                if (elem) {
                    if (!add_child(array, elem)) {
                        parser_free_ast(elem);
                        parser_free_ast(array);
                        return NULL;
                    }
                }
                if (match(state, TOKEN_COMMA)) {
                    advance(state);
                    skip_separators(state);
                    if (match(state, TOKEN_RBRACKET)) break;
                    continue;
                }
                break;
            }
        }
        skip_separators(state);
        expect(state, TOKEN_RBRACKET, "Expected ']' after array literal");
        return array;
    }

    if (match(state, TOKEN_LBRACE)) {
        Token *start = tok;
        advance(state);
        ASTNode *obj = create_node(AST_OBJECT_LITERAL, start, NULL);
        if (!obj) return NULL;

        skip_separators(state);
        if (!match(state, TOKEN_RBRACE)) {
            while (true) {
                Token *key_tok = current_token(state);
                ASTNode *pair = NULL;
                if (match(state, TOKEN_IDENTIFIER) || match(state, TOKEN_STRING_LITERAL)) {
                    advance(state);
                    expect(state, TOKEN_COLON, "Expected ':' after object key");
                    skip_separators(state);
                    ASTNode *value = parse_expression(state);
                    pair = create_node(AST_VAR_DECL, key_tok, key_tok->value);
                    if (!pair) {
                        parser_free_ast(value);
                        parser_free_ast(obj);
                        return NULL;
                    }
                    pair->right = value;
                } else {
                    parser_error(state, "Expected object key");
                }

                if (pair) {
                    if (!add_child(obj, pair)) {
                        parser_free_ast(pair);
                        parser_free_ast(obj);
                        return NULL;
                    }
                }

                if (match(state, TOKEN_COMMA)) {
                    advance(state);
                    skip_separators(state);
                    if (match(state, TOKEN_RBRACE)) break;
                    continue;
                }
                break;
            }
        }
        skip_separators(state);
        expect(state, TOKEN_RBRACE, "Expected '}' after object literal");
        return obj;
    }

    parser_error(state, "Unexpected token in expression");
    advance(state);
    return NULL;
}

static ASTNode* parse_call(ParserState *state) {
    ASTNode *expr = parse_primary(state);
    if (!expr) return NULL;

    while (true) {
        if (match(state, TOKEN_LPAREN)) {
            Token *lparen = current_token(state);
            advance(state);
            ASTNode *call = create_node(AST_CALL_EXPR, lparen, NULL);
            if (!call) {
                parser_free_ast(expr);
                return NULL;
            }

            if (expr->type == AST_IDENTIFIER) {
                call->value = strdup(expr->value ? expr->value : "");
                if (!call->value) {
                    parser_free_ast(expr);
                    parser_free_ast(call);
                    return NULL;
                }
            } else {
                call->left = expr;
            }

            if (!match(state, TOKEN_RPAREN)) {
                while (true) {
                    ASTNode *arg = parse_expression(state);
                    if (arg) {
                        if (!add_child(call, arg)) {
                            parser_free_ast(arg);
                            parser_free_ast(call);
                            return NULL;
                        }
                    }
                    if (match(state, TOKEN_COMMA)) {
                        advance(state);
                        continue;
                    }
                    break;
                }
            }
            expect(state, TOKEN_RPAREN, "Expected ')' after arguments");
            if (expr->type == AST_IDENTIFIER) {
                parser_free_ast(expr);
            }
            expr = call;
            continue;
        }

        if (match(state, TOKEN_LBRACKET)) {
            Token *start = current_token(state);
            advance(state);
            ASTNode *index = parse_expression(state);
            expect(state, TOKEN_RBRACKET, "Expected ']' after index expression");
            ASTNode *access = create_node(AST_ARRAY_ACCESS, start, NULL);
            if (!access) {
                parser_free_ast(expr);
                parser_free_ast(index);
                return NULL;
            }
            access->left = expr;
            access->right = index;
            expr = access;
            continue;
        }

        if (match(state, TOKEN_DOT)) {
            Token *dot = current_token(state);
            advance(state);
            Token *name = current_token(state);
            const char *mname = NULL;
            if (name && name->value) {
                mname = name->value;
                advance(state);
            } else {
                parser_error(state, "Expected member name after '.'");
            }
            ASTNode *member = create_node(AST_MEMBER_ACCESS, dot, mname);
            if (!member) {
                parser_free_ast(expr);
                return NULL;
            }
            member->left = expr;
            expr = member;
            continue;
        }

        break;
    }

    return expr;
}

static ASTNode* parse_unary(ParserState *state);

/* Power (**) - right-associative, higher precedence than *,/,% */
static ASTNode* parse_power(ParserState *state) {
    ASTNode *expr = parse_call(state);
    if (check_operator(state, "**")) {
        Token *op = current_token(state);
        advance(state);
        /* Parse the exponent through parse_unary, not parse_power: the
           exponent may carry a sign, and parse_power bottoms out at
           parse_call, which cannot start with '-'. That is why `2 ** -1`
           was a parse error while `2 * -1` was fine. parse_unary falls
           through to parse_power, so right-associativity is unchanged. */
        ASTNode *right = parse_unary(state);
        ASTNode *node = create_node(AST_BINARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(expr);
            parser_free_ast(right);
            return NULL;
        }
        node->left = expr;
        node->right = right;
        return node;
    }
    return expr;
}

static ASTNode* parse_unary(ParserState *state) {
    if (check_operator(state, "!") || check_operator(state, "-") || check_operator(state, "+")) {
        Token *op = current_token(state);
        advance(state);
        ASTNode *right = parse_unary(state);
        ASTNode *node = create_node(AST_UNARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(right);
            return NULL;
        }
        node->right = right;
        return node;
    }

    /* Prefix ++ and -- */
    if (check_operator(state, "++") || check_operator(state, "--")) {
        Token *op = current_token(state);
        advance(state);
        ASTNode *operand = parse_call(state);
        ASTNode *node = create_node(AST_UNARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(operand);
            return NULL;
        }
        node->right = operand;
        return node;
    }

    /* Bitwise NOT */
    if (check_operator(state, "~")) {
        Token *op = current_token(state);
        advance(state);
        ASTNode *right = parse_unary(state);
        ASTNode *node = create_node(AST_UNARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(right);
            return NULL;
        }
        node->right = right;
        return node;
    }

    return parse_power(state);
}

static ASTNode* parse_factor(ParserState *state) {
    ASTNode *expr = parse_unary(state);
    while (check_operator(state, "*") || check_operator(state, "/") || check_operator(state, "%")) {
        Token *op = current_token(state);
        advance(state);
        ASTNode *right = parse_unary(state);
        ASTNode *node = create_node(AST_BINARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(expr);
            parser_free_ast(right);
            return NULL;
        }
        node->left = expr;
        node->right = right;
        expr = node;
    }
    return expr;
}

static ASTNode* parse_term(ParserState *state) {
    ASTNode *expr = parse_factor(state);
    while (check_operator(state, "+") || check_operator(state, "-")) {
        Token *op = current_token(state);
        advance(state);
        ASTNode *right = parse_factor(state);
        ASTNode *node = create_node(AST_BINARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(expr);
            parser_free_ast(right);
            return NULL;
        }
        node->left = expr;
        node->right = right;
        expr = node;
    }
    return expr;
}

static ASTNode* parse_comparison(ParserState *state) {
    ASTNode *expr = parse_term(state);
    while (check_operator(state, "<") || check_operator(state, ">") ||
           check_operator(state, "<=") || check_operator(state, ">=")) {
        Token *op = current_token(state);
        advance(state);
        ASTNode *right = parse_term(state);
        ASTNode *node = create_node(AST_BINARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(expr);
            parser_free_ast(right);
            return NULL;
        }
        node->left = expr;
        node->right = right;
        expr = node;
    }
    return expr;
}

static ASTNode* parse_equality(ParserState *state) {
    ASTNode *expr = parse_comparison(state);
    while (check_operator(state, "==") || check_operator(state, "!=")) {
        Token *op = current_token(state);
        advance(state);
        ASTNode *right = parse_comparison(state);
        ASTNode *node = create_node(AST_BINARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(expr);
            parser_free_ast(right);
            return NULL;
        }
        node->left = expr;
        node->right = right;
        expr = node;
    }
    return expr;
}

static ASTNode* parse_bitwise_and(ParserState *state) {
    ASTNode *expr = parse_equality(state);
    while (check_operator(state, "&")) {
        Token *op = current_token(state);
        advance(state);
        ASTNode *right = parse_equality(state);
        ASTNode *node = create_node(AST_BINARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(expr);
            parser_free_ast(right);
            return NULL;
        }
        node->left = expr;
        node->right = right;
        expr = node;
    }
    return expr;
}

static ASTNode* parse_bitwise_xor(ParserState *state) {
    ASTNode *expr = parse_bitwise_and(state);
    while (check_operator(state, "^")) {
        Token *op = current_token(state);
        advance(state);
        ASTNode *right = parse_bitwise_and(state);
        ASTNode *node = create_node(AST_BINARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(expr);
            parser_free_ast(right);
            return NULL;
        }
        node->left = expr;
        node->right = right;
        expr = node;
    }
    return expr;
}

static ASTNode* parse_bitwise_or(ParserState *state) {
    ASTNode *expr = parse_bitwise_xor(state);
    while (check_operator(state, "|")) {
        Token *op = current_token(state);
        advance(state);
        ASTNode *right = parse_bitwise_xor(state);
        ASTNode *node = create_node(AST_BINARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(expr);
            parser_free_ast(right);
            return NULL;
        }
        node->left = expr;
        node->right = right;
        expr = node;
    }
    return expr;
}

static ASTNode* parse_bitwise_shift(ParserState *state) {
    ASTNode *expr = parse_bitwise_or(state);
    while (check_operator(state, "<<") || check_operator(state, ">>")) {
        Token *op = current_token(state);
        advance(state);
        ASTNode *right = parse_bitwise_or(state);
        ASTNode *node = create_node(AST_BINARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(expr);
            parser_free_ast(right);
            return NULL;
        }
        node->left = expr;
        node->right = right;
        expr = node;
    }
    return expr;
}

static ASTNode* parse_logical_and(ParserState *state) {
    ASTNode *expr = parse_bitwise_shift(state);
    while (check_operator(state, "&&")) {
        Token *op = current_token(state);
        advance(state);
        skip_separators(state);
        ASTNode *right = parse_bitwise_shift(state);
        ASTNode *node = create_node(AST_BINARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(expr);
            parser_free_ast(right);
            return NULL;
        }
        node->left = expr;
        node->right = right;
        expr = node;
    }
    return expr;
}

static ASTNode* parse_logical_or(ParserState *state) {
    ASTNode *expr = parse_logical_and(state);
    while (check_operator(state, "||")) {
        Token *op = current_token(state);
        advance(state);
        skip_separators(state);
        ASTNode *right = parse_logical_and(state);
        ASTNode *node = create_node(AST_BINARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(expr);
            parser_free_ast(right);
            return NULL;
        }
        node->left = expr;
        node->right = right;
        expr = node;
    }
    return expr;
}

static ASTNode* parse_ternary(ParserState *state) {
    ASTNode *expr = parse_logical_or(state);
    if (match(state, TOKEN_QUESTION)) {
        Token *q = current_token(state);
        advance(state);
        ASTNode *then_expr = parse_expression(state);
        expect(state, TOKEN_COLON, "Expected ':' in ternary expression");
        ASTNode *else_expr = parse_expression(state);
        ASTNode *node = create_node(AST_TERNARY_EXPR, q, NULL);
        if (!node) {
            parser_free_ast(expr);
            parser_free_ast(then_expr);
            parser_free_ast(else_expr);
            return NULL;
        }
        node->condition = expr;
        node->left = then_expr;
        node->right = else_expr;
        return node;
    }
    return expr;
}

static ASTNode* parse_assignment(ParserState *state) {
    ASTNode *expr = parse_ternary(state);
    /* Check for compound assignment operators: +=, -=, *=, /=, %=, **=, &=, |=, ^=, <<=, >>= */
    const char *compound_ops[] = {"=", "+=", "-=", "*=", "/=", "%=", "**=", "&=", "|=", "^=", "<<=", ">>=", NULL};
    for (int i = 0; compound_ops[i]; i++) {
        if (check_operator(state, compound_ops[i])) {
            Token *op = current_token(state);
            advance(state);
            ASTNode *value = parse_assignment(state);
            ASTNode *assign = create_node(AST_ASSIGN_STMT, op, compound_ops[i]);
            if (!assign) {
                parser_free_ast(expr);
                parser_free_ast(value);
                return NULL;
            }
            assign->left = expr;
            assign->right = value;
            return assign;
        }
    }
    /* Postfix ++ and -- */
    if (check_operator(state, "++") || check_operator(state, "--")) {
        Token *op = current_token(state);
        advance(state);
        ASTNode *node = create_node(AST_UNARY_EXPR, op, op->value);
        if (!node) {
            parser_free_ast(expr);
            return NULL;
        }
        node->left = expr; /* operand in left for postfix */
        return node;
    }
    return expr;
}

static ASTNode* parse_expression(ParserState *state) {
    return parse_assignment(state);
}

/* ========================================
   Statement Parsing
   ======================================== */

static ASTNode* parse_block_braced(ParserState *state) {
    Token *start = expect(state, TOKEN_LBRACE, "Expected '{' to start block");
    if (!start) return NULL;

    ASTNode *block = create_node(AST_BLOCK, start, NULL);
    if (!block) return NULL;

    skip_separators(state);
    ASTNode *first_stmt = NULL;
    ASTNode *last_stmt = NULL;

    while (!match(state, TOKEN_RBRACE) && !match(state, TOKEN_EOF)) {
        ASTNode *stmt = parse_statement(state);
        if (stmt) {
            if (!first_stmt) {
                first_stmt = stmt;
                last_stmt = stmt;
            } else {
                last_stmt->next = stmt;
                last_stmt = stmt;
            }
            add_child(block, stmt);
        } else {
            synchronize(state);
        }
        skip_separators(state);
    }

    expect(state, TOKEN_RBRACE, "Expected '}' to close block");
    block->body = first_stmt;
    return block;
}

static ASTNode* parse_block_until(ParserState *state, bool stop_on_else) {
    ASTNode *block = create_node(AST_BLOCK, current_token(state), NULL);
    if (!block) return NULL;

    ASTNode *first_stmt = NULL;
    ASTNode *last_stmt = NULL;

    skip_separators(state);
    while (!match(state, TOKEN_EOF)) {
        /* Check for bare end/elif/else (without #) */
        if (match(state, TOKEN_END) || match(state, TOKEN_RBRACE)) {
            break;
        }
        if (stop_on_else && (match(state, TOKEN_ELIF) || match(state, TOKEN_ELSE))) {
            break;
        }



        ASTNode *stmt = parse_statement(state);
        if (stmt) {
            if (!first_stmt) {
                first_stmt = stmt;
                last_stmt = stmt;
            } else {
                last_stmt->next = stmt;
                last_stmt = stmt;
            }
            add_child(block, stmt);
        } else {
            synchronize(state);
        }
        skip_separators(state);
    }

    block->body = first_stmt;
    return block;
}

static ASTNode* parse_block(ParserState *state, bool stop_on_else) {
    if (match(state, TOKEN_LBRACE)) {
        return parse_block_braced(state);
    }
    return parse_block_until(state, stop_on_else);
}

static ASTNode* parse_embed_block(ParserState *state) {
    Token *embed = expect(state, TOKEN_EMBED, "Expected 'embed'");
    if (!embed) return NULL;
    Token *hash = embed;

    Token *lang = current_token(state);
    if (!lang) return NULL;
    const char *lang_name = lang->value ? lang->value : 
        (lang->type == TOKEN_CPP ? "cpp" :
        (lang->type == TOKEN_PYTHON ? "python" :
        (lang->type == TOKEN_JAVASCRIPT ? "javascript" :
        (lang->type == TOKEN_RUST ? "rust" : "c"))));

    ASTNodeType node_type = AST_EMBED_CODE;
    if (lang->type == TOKEN_CPP || (lang->value && strcasecmp(lang->value, "cpp") == 0)) node_type = AST_EMBED_CPP;
    else if (lang->type == TOKEN_C || (lang->value && strcasecmp(lang->value, "c") == 0)) node_type = AST_EMBED_C;
    advance(state);

    StringBuffer sb;
    if (!sb_init(&sb)) {
        fprintf(stderr, "Error: Failed to allocate embed buffer\n");
        return NULL;
    }

    while (!match(state, TOKEN_EOF)) {
        if (match(state, TOKEN_ENDEMBED)) {
            advance(state);
            break;
        }

        Token *tok = current_token(state);
        if (!tok) break;

        if (tok->type == TOKEN_NEWLINE) {
            if (!sb_append_char(&sb, '\n')) {
                sb_free(&sb);
                return NULL;
            }
        } else if (tok->type == TOKEN_STRING_LITERAL) {
            sb_append(&sb, "\"");
            if (tok->value) sb_append(&sb, tok->value);
            sb_append(&sb, "\" ");
        } else if (tok->value) {
            if (!sb_append(&sb, tok->value)) {
                sb_free(&sb);
                return NULL;
            }
            if (!sb_append_char(&sb, ' ')) {
                sb_free(&sb);
                return NULL;
            }
        }
        advance(state);
    }

    ASTNode *node = create_node(node_type, hash, sb.data);
    if (node && lang_name) {
        node->metadata = strdup(lang_name);
    }
    sb_free(&sb);
    return node;
}

static ASTNode* parse_var_decl(ParserState *state, ASTNodeType decl_type) {
    Token *start = current_token(state);
    advance(state);

    Token *name = expect(state, TOKEN_IDENTIFIER, "Expected variable name");
    if (!name) return NULL;

    ASTNode *decl = create_node(decl_type, name, name->value);
    if (!decl) return NULL;

    if (match(state, TOKEN_COLON)) {
        advance(state);
        Token *type_tok = current_token(state);
        if (type_tok) {
            DataType dt = data_type_from_token(type_tok);
            if (dt != TYPE_UNKNOWN) {
                decl->data_type = dt;
                advance(state);
            } else if (match(state, TOKEN_IDENTIFIER)) {
                decl->metadata = strdup(type_tok->value);
                if (!decl->metadata) {
                    parser_free_ast(decl);
                    return NULL;
                }
                advance(state);
            } else {
                parser_error(state, "Expected type name after ':'");
            }
        }
    }

    if (check_operator(state, "=")) {
        advance(state);
        decl->right = parse_expression(state);
    }

    decl->line = start->line;
    decl->column = start->column;
    return decl;
}

static ASTNode* parse_function(ParserState *state) {
    Token *start = current_token(state);
    advance(state);

    Token *name = expect(state, TOKEN_IDENTIFIER, "Expected function name");
    if (!name) return NULL;

    ASTNode *func = create_node(AST_FUNCTION_DECL, name, name->value);
    if (!func) return NULL;

    expect(state, TOKEN_LPAREN, "Expected '(' after function name");

    if (!match(state, TOKEN_RPAREN)) {
        while (true) {
            Token *param_tok = expect(state, TOKEN_IDENTIFIER, "Expected parameter name");
            if (!param_tok) break;
            ASTNode *param = create_node(AST_PARAM_DECL, param_tok, param_tok->value);
            if (!param) {
                parser_free_ast(func);
                return NULL;
            }

            if (match(state, TOKEN_COLON)) {
                advance(state);
                Token *type_tok = current_token(state);
                DataType dt = data_type_from_token(type_tok);
                if (dt != TYPE_UNKNOWN) {
                    param->data_type = dt;
                    param->explicit_type = 1;
                    advance(state);
                } else if (match(state, TOKEN_IDENTIFIER)) {
                    param->metadata = strdup(type_tok->value);
                    if (!param->metadata) {
                        parser_free_ast(param);
                        parser_free_ast(func);
                        return NULL;
                    }
                    advance(state);
                } else {
                    parser_error(state, "Expected parameter type after ':'");
                }
            }

            if (!add_child(func, param)) {
                parser_free_ast(param);
                parser_free_ast(func);
                return NULL;
            }

            if (match(state, TOKEN_COMMA)) {
                advance(state);
                continue;
            }
            break;
        }
    }

    expect(state, TOKEN_RPAREN, "Expected ')' after parameters");

    if (match(state, TOKEN_COLON) || match(state, TOKEN_ARROW)) {
        advance(state);
        Token *type_tok = current_token(state);
        DataType dt = data_type_from_token(type_tok);
        if (dt != TYPE_UNKNOWN) {
            func->data_type = dt;
            func->explicit_type = 1;
            advance(state);
        } else if (match(state, TOKEN_IDENTIFIER)) {
            func->metadata = strdup(type_tok->value);
            if (!func->metadata) {
                parser_free_ast(func);
                return NULL;
            }
            advance(state);
        } else {
            parser_error(state, "Expected return type after ':'");
        }
    }

    skip_separators(state);
    func->body = parse_block(state, false);

    if (match(state, TOKEN_END)) {
        advance(state);
    }

    func->line = start->line;
    func->column = start->column;
    return func;
}

static ASTNode* parse_if(ParserState *state) {
    Token *start = current_token(state);
    advance(state);

    ASTNode *if_node = create_node(AST_IF_STMT, start, NULL);
    if (!if_node) return NULL;

    if_node->condition = parse_expression(state);
    skip_separators(state);

    if_node->body = parse_block(state, true);
    if (peek_after_separators_is(state, TOKEN_ELIF, TOKEN_ELSE)) {
        skip_separators(state);
    }

    if (match(state, TOKEN_ELIF)) {
        if_node->right = parse_if(state);
    } else if (match(state, TOKEN_ELSE)) {
        advance(state);
        skip_separators(state);
        if (match(state, TOKEN_IF)) {
            if_node->right = parse_if(state);
        } else {
            if_node->right = parse_block(state, false);
        }
    }

    if (match(state, TOKEN_END)) {
        advance(state);
    }

    return if_node;
}

static ASTNode* parse_for(ParserState *state) {
    Token *start = current_token(state);
    advance(state);

    ASTNode *for_node = create_node(AST_FOR_STMT, start, NULL);
    if (!for_node) return NULL;

    Token *var = expect(state, TOKEN_IDENTIFIER, "Expected loop variable after 'for'");
    if (!var) {
        parser_free_ast(for_node);
        return NULL;
    }
    for_node->value = strdup(var->value);
    if (!for_node->value) {
        parser_free_ast(for_node);
        return NULL;
    }

    if (!match(state, TOKEN_IDENTIFIER) || strcmp(current_token(state)->value, "in") != 0) {
        parser_error(state, "Expected 'in' after loop variable");
    } else {
        advance(state);
    }

    ASTNode *iter_expr = parse_expression(state);
    if (iter_expr && iter_expr->type == AST_CALL_EXPR && iter_expr->value && strcmp(iter_expr->value, "range") == 0) {
        ASTNode *range = create_node(AST_RANGE_EXPR, start, "range");
        if (range) {
            if (iter_expr->child_count > 0) range->left = iter_expr->children[0];
            if (iter_expr->child_count > 1) range->right = iter_expr->children[1];
            add_child(for_node, range);
        }
        if (iter_expr->children) {
            iter_expr->children = NULL;
            iter_expr->child_count = 0;
        }
        parser_free_ast(iter_expr);
    } else if (iter_expr) {
        for_node->condition = iter_expr;
    }

    skip_separators(state);
    for_node->body = parse_block(state, false);

    if (match(state, TOKEN_END)) {
        advance(state);
    }

    return for_node;
}

static ASTNode* parse_while(ParserState *state) {
    Token *start = current_token(state);
    advance(state);

    ASTNode *while_node = create_node(AST_WHILE_STMT, start, NULL);
    if (!while_node) return NULL;

    while_node->condition = parse_expression(state);
    skip_separators(state);
    while_node->body = parse_block(state, false);

    if (match(state, TOKEN_END)) {
        advance(state);
    }

    return while_node;
}

static ASTNode* parse_return(ParserState *state) {
    Token *start = current_token(state);
    advance(state);
    ASTNode *ret = create_node(AST_RETURN_STMT, start, NULL);
    if (!ret) return NULL;

    if (!match(state, TOKEN_NEWLINE) && !match(state, TOKEN_SEMICOLON) &&
        !match(state, TOKEN_END) && !match(state, TOKEN_RBRACE) &&
        !match(state, TOKEN_EOF)) {
        ret->right = parse_expression(state);
    }

    return ret;
}

/* ========================================
   do-while Statement Parsing
   Parses:  do <body> while <condition> end
            do { <body> } while (<condition>)
   ======================================== */

static ASTNode* parse_do_while(ParserState *state) {
    Token *start = current_token(state);
    advance(state); /* consume 'do' */

    ASTNode *do_node = create_node(AST_DO_WHILE_STMT, start, NULL);
    if (!do_node) return NULL;

    skip_separators(state);

    /* Parse body block - supports both braced and end-delimited forms */
    do_node->body = parse_block(state, false);

    skip_separators(state);

    /* For end-delimited form: consume 'end' before 'while' */
    if (match(state, TOKEN_END)) {
        advance(state);
        skip_separators(state);
    }

    /* Expect 'while' keyword */
    Token *while_tok = expect(state, TOKEN_WHILE, "Expected 'while' after do-while body");
    if (!while_tok) {
        parser_free_ast(do_node);
        return NULL;
    }

    skip_separators(state);

    /* Optionally consume '(' around condition for C-style: while (expr) */
    if (match(state, TOKEN_LPAREN)) {
        advance(state);
        do_node->condition = parse_expression(state);
        expect(state, TOKEN_RPAREN, "Expected ')' after do-while condition");
    } else {
        do_node->condition = parse_expression(state);
    }

    return do_node;
}

/* ========================================
   Atomic Transaction Block Parsing
   Parses:  tx obj { ... }
            tx a, b { ... }
            tx a, b ... end
   ======================================== */

static ASTNode* parse_tx(ParserState *state) {
    Token *start = current_token(state);
    advance(state); /* consume 'tx' */

    ASTNode *tx_node = create_node(AST_TX_STMT, start, NULL);
    if (!tx_node) return NULL;

    /* Parse one or more comma-separated target expressions */
    if (!match(state, TOKEN_LBRACE) && !match(state, TOKEN_NEWLINE) &&
        !match(state, TOKEN_SEMICOLON) && !match(state, TOKEN_EOF)) {
        ASTNode *target = parse_expression(state);
        if (target) add_child(tx_node, target);
        while (match(state, TOKEN_COMMA)) {
            advance(state);
            ASTNode *next_target = parse_expression(state);
            if (next_target) add_child(tx_node, next_target);
        }
    }

    skip_separators(state);
    tx_node->body = parse_block(state, false);
    if (match(state, TOKEN_END)) {
        advance(state);
    }

    return tx_node;
}

/* ========================================
   try/catch/finally Statement Parsing
   Parses:  try <body> [catch (<var>) <handler>] [finally <body>] end
            try { <body> } [catch (<var>) { <handler> }] [finally { <body> }]
   ======================================== */

static ASTNode* parse_try(ParserState *state) {
    Token *start = current_token(state);
    advance(state); /* consume 'try' */

    ASTNode *try_node = create_node(AST_TRY_STMT, start, NULL);
    if (!try_node) return NULL;

    skip_separators(state);

    /* Parse try body - stop at catch/finally/end as well as } */
    if (match(state, TOKEN_LBRACE)) {
        try_node->body = parse_block(state, false);
    } else {
        /* Custom block parsing for try body that also stops at catch/finally */
        ASTNode *block = create_node(AST_BLOCK, current_token(state), NULL);
        if (!block) { parser_free_ast(try_node); return NULL; }
        ASTNode *first_stmt = NULL;
        ASTNode *last_stmt = NULL;
        skip_separators(state);
        while (!match(state, TOKEN_EOF)) {
            if (match(state, TOKEN_END) || match(state, TOKEN_RBRACE) ||
                match(state, TOKEN_CATCH) || match(state, TOKEN_FINALLY)) {
                break;
            }
            ASTNode *stmt = parse_statement(state);
            if (stmt) {
                if (!first_stmt) { first_stmt = stmt; last_stmt = stmt; }
                else { last_stmt->next = stmt; last_stmt = stmt; }
                add_child(block, stmt);
            } else {
                synchronize(state);
            }
            skip_separators(state);
        }
        block->body = first_stmt;
        try_node->body = block;
    }

    skip_separators(state);

    /* Optionally parse catch clause */
    if (match(state, TOKEN_CATCH)) {
        Token *catch_tok = current_token(state);
        advance(state);

        ASTNode *catch_node = create_node(AST_CATCH_CLAUSE, catch_tok, NULL);
        if (!catch_node) {
            parser_free_ast(try_node);
            return NULL;
        }

        /* Expect '(' <identifier> ')' or just an identifier for exception variable */
        if (match(state, TOKEN_LPAREN)) {
            advance(state);
            Token *exc_var = expect(state, TOKEN_IDENTIFIER, "Expected exception variable name in catch");
            if (exc_var) {
                catch_node->value = strdup(exc_var->value);
                if (!catch_node->value) {
                    parser_free_ast(catch_node);
                    parser_free_ast(try_node);
                    return NULL;
                }
            }
            expect(state, TOKEN_RPAREN, "Expected ')' after catch variable");
        } else if (match(state, TOKEN_IDENTIFIER)) {
            Token *exc_var = current_token(state);
            catch_node->value = strdup(exc_var->value);
            advance(state);
        }

        skip_separators(state);

        /* Parse catch handler body - also stop at finally/end */
        if (match(state, TOKEN_LBRACE)) {
            catch_node->body = parse_block(state, false);
        } else {
            ASTNode *cblock = create_node(AST_BLOCK, current_token(state), NULL);
            if (!cblock) { parser_free_ast(catch_node); parser_free_ast(try_node); return NULL; }
            ASTNode *first_stmt = NULL;
            ASTNode *last_stmt = NULL;
            skip_separators(state);
            while (!match(state, TOKEN_EOF)) {
                if (match(state, TOKEN_END) || match(state, TOKEN_RBRACE) ||
                    match(state, TOKEN_FINALLY)) {
                    break;
                }
                ASTNode *stmt = parse_statement(state);
                if (stmt) {
                    if (!first_stmt) { first_stmt = stmt; last_stmt = stmt; }
                    else { last_stmt->next = stmt; last_stmt = stmt; }
                    add_child(cblock, stmt);
                } else {
                    synchronize(state);
                }
                skip_separators(state);
            }
            cblock->body = first_stmt;
            catch_node->body = cblock;
        }

        /* Chain catch as try_node->right */
        try_node->right = catch_node;

        skip_separators(state);
    }

    /* Optionally parse finally clause */
    if (match(state, TOKEN_FINALLY)) {
        Token *finally_tok = current_token(state);
        advance(state);

        ASTNode *finally_node = create_node(AST_FINALLY_CLAUSE, finally_tok, NULL);
        if (!finally_node) {
            parser_free_ast(try_node);
            return NULL;
        }

        skip_separators(state);

        /* Parse finally body */
        finally_node->body = parse_block(state, false);

        /* Chain finally */
        if (try_node->right) {
            try_node->right->next = finally_node;
        } else {
            try_node->right = finally_node;
        }

        skip_separators(state);
    }

    /* Consume closing 'end' */
    if (match(state, TOKEN_END)) {
        advance(state);
    }

    return try_node;
}

/* ========================================
   throw Statement Parsing
   Parses:  throw <expression>
   ======================================== */

static ASTNode* parse_throw(ParserState *state) {
    Token *start = current_token(state);
    advance(state); /* consume 'throw' */

    ASTNode *throw_node = create_node(AST_THROW_STMT, start, NULL);
    if (!throw_node) return NULL;

    /* Parse the expression to throw */
    if (!match(state, TOKEN_NEWLINE) && !match(state, TOKEN_SEMICOLON) &&
        !match(state, TOKEN_END) && !match(state, TOKEN_RBRACE) &&
        !match(state, TOKEN_EOF)) {
        throw_node->right = parse_expression(state);
    }

    return throw_node;
}

/* ========================================
   switch/match Statement Parsing
   Parses:  switch <expr> { case <value>: <body> ... default: <body> }
            match <expr> { case <value> => <body> ... default => <body> }
   ======================================== */

/* Statements of one `case`/`default`, gathered into a block.

   They have to be a block rather than children of the clause: a clause's
   children[] are its match values, and a body statement sitting in the same
   array is indistinguishable from a value to every consumer downstream. */
static ASTNode* parse_clause_body(ParserState *state, int braced) {
    ASTNode *block = create_node(AST_BLOCK, current_token(state), NULL);
    if (!block) return NULL;

    ASTNode *first_stmt = NULL;
    ASTNode *last_stmt = NULL;
    while (!match(state, TOKEN_EOF)) {
        if (braced && match(state, TOKEN_RBRACE)) break;
        if (!braced && match(state, TOKEN_END)) break;
        if (match(state, TOKEN_IDENTIFIER) &&
            current_token(state)->value &&
            (strcmp(current_token(state)->value, "case") == 0 ||
             strcmp(current_token(state)->value, "default") == 0)) {
            break;
        }
        ASTNode *stmt = parse_statement(state);
        if (stmt) {
            if (!first_stmt) { first_stmt = stmt; last_stmt = stmt; }
            else { last_stmt->next = stmt; last_stmt = stmt; }
            add_child(block, stmt);
        } else {
            synchronize(state);
        }
        skip_separators(state);
    }

    /* Cases do not fall through, so a `break` in tail position -- the way
       almost every switch is written -- says nothing the next `}` does not
       already say. Dropping it here means no backend has to invent a way to
       express "leave the switch" for the common shape; C has no statement
       for it inside an if/else chain, and Python and Ruby have none at all. */
    if (block->child_count > 0 &&
        block->children[block->child_count - 1]->type == AST_BREAK_STMT) {
        ASTNode *tail = block->children[--block->child_count];
        block->children[block->child_count] = NULL;
        if (first_stmt == tail) {
            first_stmt = NULL;
        } else {
            ASTNode *prev = first_stmt;
            while (prev && prev->next != tail) prev = prev->next;
            if (prev) prev->next = NULL;
        }
        tail->next = NULL;
        parser_free_ast(tail);
    }

    block->body = first_stmt;
    return block;
}

static ASTNode* parse_switch(ParserState *state) {
    Token *start = current_token(state);
    advance(state); /* consume 'switch' or 'match' identifier */

    ASTNode *switch_node = create_node(AST_SWITCH_STMT, start, NULL);
    if (!switch_node) return NULL;

    skip_separators(state);

    /* Parse the switch expression (the value being matched) */
    switch_node->condition = parse_expression(state);

    skip_separators(state);

    /* Support both braced { } and end-delimited forms */
    int braced = 0;
    if (match(state, TOKEN_LBRACE)) {
        advance(state);
        braced = 1;
    }

    skip_separators(state);

    /* Parse case clauses until '}' or 'end' */
    while (!match(state, TOKEN_EOF)) {
        if (braced && match(state, TOKEN_RBRACE)) break;
        if (!braced && match(state, TOKEN_END)) break;
        /* Check for 'default' clause (identifier with value "default") */
        if (match(state, TOKEN_IDENTIFIER) &&
            current_token(state)->value &&
            strcmp(current_token(state)->value, "default") == 0) {

            Token *def_tok = current_token(state);
            advance(state);

            ASTNode *def_node = create_node(AST_DEFAULT_CLAUSE, def_tok, "default");
            if (!def_node) {
                parser_free_ast(switch_node);
                return NULL;
            }

            /* Consume ':' or '=>' separator */
            if (match(state, TOKEN_COLON)) {
                advance(state);
            } else if (match(state, TOKEN_ARROW)) {
                advance(state);
            } else {
                parser_error(state, "Expected ':' or '=>' after 'default'");
            }

            skip_separators(state);

            def_node->body = parse_clause_body(state, braced);

            add_child(switch_node, def_node);
            skip_separators(state);
            continue;
        }

        /* Check for 'case' clause (identifier with value "case") */
        if (match(state, TOKEN_IDENTIFIER) &&
            current_token(state)->value &&
            strcmp(current_token(state)->value, "case") == 0) {

            Token *case_tok = current_token(state);
            advance(state);

            ASTNode *case_node = create_node(AST_CASE_CLAUSE, case_tok, NULL);
            if (!case_node) {
                parser_free_ast(switch_node);
                return NULL;
            }

            /* Parse case value(s) */
            while (true) {
                skip_separators(state);
                ASTNode *case_val = parse_expression(state);
                if (case_val) {
                    add_child(case_node, case_val);
                }
                skip_separators(state);

                /* Consume ':' or '=>' separator */
                if (match(state, TOKEN_COLON)) {
                    advance(state);
                    break;
                } else if (match(state, TOKEN_ARROW)) {
                    advance(state);
                    break;
                } else if (match(state, TOKEN_COMMA)) {
                    /* Multiple case values: case 1, 2, 3: ... */
                    advance(state);
                    continue;
                } else {
                    break;
                }
            }

            skip_separators(state);

            case_node->body = parse_clause_body(state, braced);

            add_child(switch_node, case_node);
            skip_separators(state);
            continue;
        }

        /* Unknown token inside switch - skip it */
        parser_error(state, "Expected 'case' or 'default' inside switch");
        advance(state);
        skip_separators(state);
    }

    /* Consume closing brace or end */
    if (braced) {
        expect(state, TOKEN_RBRACE, "Expected '}' to close switch statement");
    } else if (match(state, TOKEN_END)) {
        advance(state);
    }

    return switch_node;
}

static int is_foreign_import_prefix(const char *s, char *lang_out, size_t lang_sz,
                                    const char **spec_out) {
    if (!s) return 0;
    const char *colon = strchr(s, ':');
    if (!colon || colon == s) return 0;
    size_t plen = (size_t)(colon - s);
    if (plen >= lang_sz) return 0;
    static const char *const prefixes[] = {
        "python", "py", "js", "node", "javascript",
        "rust", "rs", "c", "cpp", "native", NULL
    };
    for (int i = 0; prefixes[i]; i++) {
        if (strlen(prefixes[i]) == plen && strncmp(s, prefixes[i], plen) == 0) {
            memcpy(lang_out, s, plen);
            lang_out[plen] = '\0';
            *spec_out = colon + 1;
            return 1;
        }
    }
    return 0;
}

static void derive_foreign_alias(const char *spec, char *out, size_t out_sz) {
    if (!spec || !spec[0] || out_sz < 2) {
        snprintf(out, out_sz, "foreign_mod");
        return;
    }
    /* Take the last path/module component */
    const char *seg = spec;
    for (const char *p = spec; *p; p++) {
        if (*p == '/' || *p == '\\' || *p == ':') seg = p + 1;
    }
    /* For dotted module paths like "torch.nn", use last segment unless it is a shared-lib ext */
    const char *last_dot = strrchr(seg, '.');
    int is_lib_ext = last_dot &&
                     (strcmp(last_dot, ".so") == 0 || strcmp(last_dot, ".dylib") == 0 ||
                      strcmp(last_dot, ".dll") == 0 || strcmp(last_dot, ".mjs") == 0 ||
                      strcmp(last_dot, ".cjs") == 0 || strcmp(last_dot, ".js") == 0 ||
                      strcmp(last_dot, ".py") == 0 || strstr(seg, ".so.") != NULL);
    const char *start = seg;
    const char *end = spec + strlen(spec);
    if (is_lib_ext) {
        const char *dot = strchr(seg, '.');
        if (dot && dot > seg) end = dot;
    } else if (last_dot && last_dot[1] != '\0') {
        start = last_dot + 1;
    }

    size_t j = 0;
    for (const char *p = start; p < end && j + 1 < out_sz; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '_') {
            if (j == 0 && isdigit(c) && j + 2 < out_sz) out[j++] = '_';
            out[j++] = (char)c;
        } else if (c == '-') {
            out[j++] = '_';
        }
    }
    if (j == 0) {
        snprintf(out, out_sz, "foreign_mod");
    } else {
        out[j] = '\0';
    }
}

static ASTNode* parse_import(ParserState *state) {
    Token *start = current_token(state);
    advance(state); /* consume 'import' */

    Token *module_tok = current_token(state);
    if (!module_tok) {
        parser_error(state, "Expected module name after 'import'");
        return NULL;
    }

    const char *module_name = NULL;
    int is_string_lit = 0;
    if (module_tok->type == TOKEN_STRING_LITERAL) {
        module_name = module_tok->value;
        is_string_lit = 1;
        advance(state);
    } else if (module_tok->type == TOKEN_IDENTIFIER) {
        module_name = module_tok->value;
        advance(state);
    } else {
        parser_error(state, "Expected string literal or identifier as module name");
        return NULL;
    }

    /* Universal Polyglot Bridge import:
         import "python:torch" as torch
         import "js:crypto" as crypto
         import "rust:candle_core" as candle
         import "c:libm.so.6" as libm
       Desugars directly into `let <alias> = foreign_import("<lang>", "<spec>")`
       so zero new reserved keywords are needed ('as' is parsed contextually). */
    char flang[32];
    const char *fspec = NULL;
    if (is_string_lit && is_foreign_import_prefix(module_name, flang, sizeof(flang), &fspec)) {
        char alias_buf[128];
        Token *next_tok = current_token(state);
        if (next_tok && next_tok->type == TOKEN_IDENTIFIER &&
            next_tok->value && strcmp(next_tok->value, "as") == 0) {
            advance(state); /* consume contextual 'as' */
            Token *alias_tok = expect(state, TOKEN_IDENTIFIER,
                                      "Expected alias identifier after 'as'");
            if (!alias_tok || !alias_tok->value) return NULL;
            snprintf(alias_buf, sizeof(alias_buf), "%s", alias_tok->value);
        } else {
            derive_foreign_alias(fspec, alias_buf, sizeof(alias_buf));
        }

        ASTNode *call = create_node(AST_CALL_EXPR, start, "foreign_import");
        ASTNode *arg_lang = create_node(AST_LITERAL, module_tok, flang);
        ASTNode *arg_spec = create_node(AST_LITERAL, module_tok, fspec);
        ASTNode *decl = create_node(AST_VAR_DECL, start, alias_buf);
        if (!call || !arg_lang || !arg_spec || !decl) {
            parser_free_ast(call);
            parser_free_ast(arg_lang);
            parser_free_ast(arg_spec);
            parser_free_ast(decl);
            return NULL;
        }
        arg_lang->data_type = TYPE_STRING;
        arg_spec->data_type = TYPE_STRING;
        if (!add_child(call, arg_lang) || !add_child(call, arg_spec)) {
            parser_free_ast(call);
            parser_free_ast(decl);
            return NULL;
        }
        decl->data_type = TYPE_AUTO;
        decl->right = call;
        return decl;
    }

    /* Resolve and splice. The module's statements are returned inside an
       AST_PROGRAM, which parser_parse() unwraps into the importing program so
       the result is flat: a module's functions are ordinary functions and a
       module's `let` is an ordinary global. */
    char *tried = NULL;
    char *path = module_resolve(module_name, module_current_source(), &tried);
    if (!path) {
        parser_error(state, "cannot find module '%s'; looked in:\n%s",
                     module_name, tried ? tried : "  (nowhere)");
        free(tried);
        return NULL;
    }
    free(tried);

    if (module_in_progress(path)) {
        parser_error(state, "import cycle: '%s' is already being imported",
                     module_name);
        free(path);
        return NULL;
    }
    /* Importing the same module twice is normal -- two modules both wanting
       `math` -- and splicing it twice would redeclare everything in it. */
    if (module_already_included(path)) {
        free(path);
        ASTNode *empty = create_node(AST_PROGRAM, start, "module");
        if (empty) { empty->line = start->line; empty->column = start->column; }
        return empty;
    }

    char *src = module_read(path);
    if (!src) {
        parser_error(state, "cannot read module '%s' (%s)", module_name, path);
        free(path);
        return NULL;
    }

    const char *saved_diag_file = diag_get_filename();
    const char *saved_diag_src  = diag_get_source();
    diag_set_source(path, src);

    int ntok = 0;
    Token *toks = lexer_tokenize(src, &ntok);
    if (!toks) {
        diag_set_source(saved_diag_file, saved_diag_src);
        free(src);
        parser_error(state, "module '%s' could not be tokenized", module_name);
        free(path);
        return NULL;
    }

    /* Imports inside the module resolve relative to the module, not to
       whatever imported it. */
    const char *outer = module_current_source();
    char *saved = outer ? strdup(outer) : NULL;
    module_set_source(path);
    module_push(path);

    ASTNode *mod = parser_parse(toks, ntok);

    module_pop();
    module_set_source(saved);
    diag_set_source(saved_diag_file, saved_diag_src);
    free(saved);
    free(src);
    lexer_free_tokens(toks, ntok);
    free(path);

    if (!mod) {
        parser_error(state, "module '%s' failed to parse", module_name);
        return NULL;
    }
    if (mod->value) { free(mod->value); }
    mod->value = strdup("module");
    mod->line = start->line;
    mod->column = start->column;
    return mod;
}

static ASTNode* parse_class(ParserState *state) {
    Token *start = current_token(state);
    advance(state); /* consume 'class' */

    Token *name = expect(state, TOKEN_IDENTIFIER, "Expected class name after 'class'");
    ASTNode *cls = create_node(AST_CLASS_DECL, start, name ? name->value : "Point");
    if (!cls) return NULL;

    skip_separators(state);
    cls->body = parse_block(state, false);

    if (match(state, TOKEN_END)) {
        advance(state);
    }

    return cls;
}

static ASTNode* parse_ffi(ParserState *state) {
    Token *start = current_token(state);
    advance(state); /* consume 'ffi' */

    ASTNode *ffi_node = create_node(AST_FFI_DECL, start, "");
    if (!ffi_node) return NULL;

    /* Optional shorthand library path: ffi "libc.so.6" { ... } */
    if (match(state, TOKEN_STRING_LITERAL)) {
        Token *lib_tok = current_token(state);
        free(ffi_node->value);
        ffi_node->value = strdup(lib_tok->value ? lib_tok->value : "");
        advance(state);
    }

    skip_separators(state);
    bool is_braced = false;
    if (match(state, TOKEN_LBRACE)) {
        is_braced = true;
        advance(state);
    }

    while (!match(state, TOKEN_EOF)) {
        skip_separators(state);
        if (is_braced && match(state, TOKEN_RBRACE)) {
            advance(state);
            break;
        }
        if (!is_braced && match(state, TOKEN_END)) {
            advance(state);
            break;
        }
        if (match(state, TOKEN_EOF)) {
            parser_error(state, is_braced ? "Expected '}' to close ffi block"
                                           : "Expected 'end' to close ffi block");
            break;
        }

        Token *tok = current_token(state);
        /* library: "path" or library = "path" */
        if (match(state, TOKEN_IDENTIFIER) && tok->value &&
            strcmp(tok->value, "library") == 0) {
            advance(state);
            if (match(state, TOKEN_COLON) || check_operator(state, "=")) {
                advance(state);
            } else {
                parser_error(state, "Expected ':' or '=' after 'library' in ffi block");
            }
            Token *lib_str = expect(state, TOKEN_STRING_LITERAL,
                                    "Expected library path string in ffi block");
            if (lib_str) {
                free(ffi_node->value);
                ffi_node->value = strdup(lib_str->value ? lib_str->value : "");
            }
            continue;
        }

        if (match(state, TOKEN_FUNCTION)) {
            Token *fn_tok = current_token(state);
            advance(state); /* consume fn/function/def */
            Token *name = expect(state, TOKEN_IDENTIFIER,
                                 "Expected function name in ffi block");
            ASTNode *fn = create_node(AST_FUNCTION_DECL, fn_tok,
                                      name && name->value ? name->value : "ffi_fn");
            if (!fn) {
                parser_free_ast(ffi_node);
                return NULL;
            }
            fn->data_type = TYPE_VOID;
            fn->explicit_type = 1;

            expect(state, TOKEN_LPAREN, "Expected '(' after ffi function name");
            if (!match(state, TOKEN_RPAREN)) {
                while (true) {
                    Token *ptok = expect(state, TOKEN_IDENTIFIER,
                                         "Expected parameter name in ffi signature");
                    ASTNode *param = create_node(AST_PARAM_DECL, ptok,
                                                 ptok && ptok->value ? ptok->value : "arg");
                    if (!param) {
                        parser_free_ast(fn);
                        parser_free_ast(ffi_node);
                        return NULL;
                    }
                    param->data_type = TYPE_INT;
                    if (match(state, TOKEN_COLON)) {
                        advance(state);
                        Token *type_tok = current_token(state);
                        DataType dt = data_type_from_token(type_tok);
                        if (dt != TYPE_UNKNOWN) {
                            param->data_type = dt;
                            param->explicit_type = 1;
                            advance(state);
                        } else if (match(state, TOKEN_IDENTIFIER) && type_tok->value &&
                                   (strcmp(type_tok->value, "ptr") == 0 ||
                                    strcmp(type_tok->value, "pointer") == 0)) {
                            param->data_type = TYPE_INT;
                            param->explicit_type = 1;
                            param->metadata = strdup(type_tok->value);
                            advance(state);
                        } else if (match(state, TOKEN_IDENTIFIER) && type_tok->value &&
                                   strcmp(type_tok->value, "double") == 0) {
                            param->data_type = TYPE_FLOAT;
                            param->explicit_type = 1;
                            advance(state);
                        } else if (match(state, TOKEN_IDENTIFIER) && type_tok->value &&
                                   strcmp(type_tok->value, "str") == 0) {
                            param->data_type = TYPE_STRING;
                            param->explicit_type = 1;
                            advance(state);
                        } else if (match(state, TOKEN_IDENTIFIER)) {
                            param->metadata = strdup(type_tok->value);
                            advance(state);
                        } else {
                            parser_error(state, "Expected parameter type after ':'");
                        }
                    }
                    if (!add_child(fn, param)) {
                        parser_free_ast(param);
                        parser_free_ast(fn);
                        parser_free_ast(ffi_node);
                        return NULL;
                    }
                    if (match(state, TOKEN_COMMA)) {
                        advance(state);
                        continue;
                    }
                    break;
                }
            }
            expect(state, TOKEN_RPAREN, "Expected ')' after ffi parameters");

            if (match(state, TOKEN_COLON) || match(state, TOKEN_ARROW)) {
                advance(state);
                Token *type_tok = current_token(state);
                DataType dt = data_type_from_token(type_tok);
                if (dt != TYPE_UNKNOWN) {
                    fn->data_type = dt;
                    fn->explicit_type = 1;
                    advance(state);
                } else if (match(state, TOKEN_IDENTIFIER) && type_tok->value &&
                           (strcmp(type_tok->value, "ptr") == 0 ||
                            strcmp(type_tok->value, "pointer") == 0)) {
                    fn->data_type = TYPE_INT;
                    fn->explicit_type = 1;
                    fn->metadata = strdup(type_tok->value);
                    advance(state);
                } else if (match(state, TOKEN_IDENTIFIER) && type_tok->value &&
                           strcmp(type_tok->value, "double") == 0) {
                    fn->data_type = TYPE_FLOAT;
                    fn->explicit_type = 1;
                    advance(state);
                } else if (match(state, TOKEN_IDENTIFIER) && type_tok->value &&
                           strcmp(type_tok->value, "str") == 0) {
                    fn->data_type = TYPE_STRING;
                    fn->explicit_type = 1;
                    advance(state);
                } else if (match(state, TOKEN_IDENTIFIER)) {
                    fn->metadata = strdup(type_tok->value);
                    advance(state);
                } else {
                    parser_error(state, "Expected return type after ':'");
                }
            }

            if (!add_child(ffi_node, fn)) {
                parser_free_ast(fn);
                parser_free_ast(ffi_node);
                return NULL;
            }
            continue;
        }

        parser_error(state, "Unexpected token in ffi block (expected 'library:' or 'fn')");
        advance(state);
    }

    return ffi_node;
}

static ASTNode* parse_statement(ParserState *state) {
    skip_separators(state);

    Token *tok = current_token(state);
    if (!tok) return NULL;

    if (match(state, TOKEN_CLASS)) {
        return parse_class(state);
    }

    if (match(state, TOKEN_EMBED)) {
        return parse_embed_block(state);
    }

    if (match(state, TOKEN_IMPORT)) {
        return parse_import(state);
    }

    if (match(state, TOKEN_FFI)) {
        return parse_ffi(state);
    }

    if (match(state, TOKEN_VAR)) {
        return parse_var_decl(state, AST_VAR_DECL);
    }
    if (match(state, TOKEN_CONST)) {
        return parse_var_decl(state, AST_CONST_DECL);
    }
    if (match(state, TOKEN_LET)) {
        return parse_var_decl(state, AST_VAR_DECL);
    }

    if (match(state, TOKEN_FUNCTION)) {
        return parse_function(state);
    }

    if (match(state, TOKEN_IF)) {
        return parse_if(state);
    }

    if (match(state, TOKEN_FOR)) {
        return parse_for(state);
    }

    if (match(state, TOKEN_WHILE)) {
        return parse_while(state);
    }

    if (match(state, TOKEN_DO)) {
        return parse_do_while(state);
    }

    if (match(state, TOKEN_TRY)) {
        return parse_try(state);
    }

    if (match(state, TOKEN_THROW)) {
        return parse_throw(state);
    }

    if (match(state, TOKEN_TX)) {
        return parse_tx(state);
    }

    /* switch/match recognized as identifiers */
    if (match(state, TOKEN_IDENTIFIER) && tok->value &&
        (strcmp(tok->value, "switch") == 0 || strcmp(tok->value, "match") == 0)) {
        return parse_switch(state);
    }

    if (match(state, TOKEN_RETURN)) {
        return parse_return(state);
    }

    if (match(state, TOKEN_BREAK)) {
        ASTNode *node = create_node(AST_BREAK_STMT, tok, NULL);
        advance(state);
        return node;
    }

    if (match(state, TOKEN_CONTINUE)) {
        ASTNode *node = create_node(AST_CONTINUE_STMT, tok, NULL);
        advance(state);
        return node;
    }

    if (match(state, TOKEN_END)) {
        advance(state);
        return NULL;
    }

    if (match(state, TOKEN_LBRACE)) {
        return parse_block_braced(state);
    }

    ASTNode *expr = parse_expression(state);
    skip_separators(state);
    if (match(state, TOKEN_END)) {
        advance(state);
    }
    return expr;
}

/* SUB writes the string builtins two ways -- substring(s, 0, 3) and
   s.substring(0, 3) -- and they mean the same call. Rewriting the method
   spelling into the function one here, once, is what keeps the interpreter
   and the ten backends from each needing two dispatch paths: the method form
   was documented in the README and worked in about half of them.

   Only these names are rewritten. A user class is free to define a method of
   any other name, and `obj.field` untouched by a call is left alone. */
static int is_builtin_method(const char *name) {
    static const char *names[] = {
        "substring", "char_at", "contains", "replace", "split", "join", NULL
    };
    if (!name) return 0;
    for (int i = 0; names[i]; i++)
        if (strcmp(names[i], name) == 0) return 1;
    return 0;
}

/* Single-visit walk for normalize_builtin_methods: statements live on both
   the `next` chain and in `children[]`, so the naive walk visits each
   statement of an m-statement block O(m) times. Marking visited nodes makes
   it O(m); the rewrite is idempotent (a normalized call no longer matches
   the pattern), so the result is identical. */
typedef struct {
    ASTNode **items;
    int len, cap;
} NormSet;

static int norm_set_has(NormSet *set, ASTNode *n) {
    if (!n || set->cap == 0) return 0;
    unsigned h = (unsigned)((uintptr_t)n) * 0x9E3779B9U;
    h &= (unsigned)(set->cap - 1);
    while (set->items[h]) {
        if (set->items[h] == n) return 1;
        h = (h + 1) & (unsigned)(set->cap - 1);
    }
    return 0;
}

static void norm_set_add(NormSet *set, ASTNode *n) {
    if (!n) return;
    if (set->len + 1 > set->cap * 3 / 4) {
        int ncap = set->cap ? set->cap * 2 : 64;
        ASTNode **ni = calloc((size_t)ncap, sizeof(ASTNode *));
        if (!ni) abort();
        for (int i = 0; i < set->cap; i++) {
            if (!set->items[i]) continue;
            unsigned h = (unsigned)((uintptr_t)set->items[i]) * 0x9E3779B9U;
            h &= (unsigned)(ncap - 1);
            while (ni[h]) h = (h + 1) & (unsigned)(ncap - 1);
            ni[h] = set->items[i];
        }
        free(set->items);
        set->items = ni;
        set->cap = ncap;
    }
    unsigned h = (unsigned)((uintptr_t)n) * 0x9E3779B9U;
    h &= (unsigned)(set->cap - 1);
    while (set->items[h]) h = (h + 1) & (unsigned)(set->cap - 1);
    set->items[h] = n;
    set->len++;
}

#define NORM_WALK_ENTER(set, n) do {                  \
    if (!n || norm_set_has(set, n)) return;           \
    norm_set_add(set, n);                             \
} while (0)

static void normalize_builtin_methods(ASTNode *node, NormSet *seen) {
    NORM_WALK_ENTER(seen, node);

    if (node->type == AST_CALL_EXPR && !node->value &&
        node->left && node->left->type == AST_MEMBER_ACCESS &&
        is_builtin_method(node->left->value) && node->left->left) {
        ASTNode *access   = node->left;
        ASTNode *receiver = access->left;

        ASTNode **args = malloc(sizeof(ASTNode*) * (size_t)(node->child_count + 1));
        if (args) {
            args[0] = receiver;
            for (int i = 0; i < node->child_count; i++) args[i + 1] = node->children[i];
            free(node->children);
            node->children    = args;
            node->child_count = node->child_count + 1;
            node->value       = access->value;   /* taken over, not copied */
            node->left        = NULL;
            /* The member access node itself is all that is discarded; its
               name and its receiver both live on in the call. */
            access->value = NULL;
            access->left  = NULL;
            parser_free_ast(access);
        }
    }

    normalize_builtin_methods(node->left, seen);
    normalize_builtin_methods(node->right, seen);
    normalize_builtin_methods(node->condition, seen);
    normalize_builtin_methods(node->body, seen);
    for (int i = 0; i < node->child_count; i++)
        normalize_builtin_methods(node->children[i], seen);
    normalize_builtin_methods(node->next, seen);
}

/* Main parser function */
ASTNode* parser_parse(Token *tokens, int token_count) {
    if (!tokens || token_count <= 0) {
        fprintf(stderr, "Error: Invalid tokens or token count\n");
        return NULL;
    }

    ParserState state = {tokens, token_count, 0, 0, 0};
    ASTNode *root = create_node(AST_PROGRAM, current_token(&state), "program");
    if (!root) return NULL;

    ASTNode *first_stmt = NULL;
    ASTNode *last_stmt = NULL;

    while (!match(&state, TOKEN_EOF)) {
        skip_separators(&state);
        if (match(&state, TOKEN_EOF)) break;

        ASTNode *stmt = parse_statement(&state);

        /* An import parses to the module's own program. Splice its statements
           in one by one rather than nesting them: every backend separates
           top-level functions from top-level code by walking this list, and a
           module's functions have to land in that walk. */
        if (stmt && stmt->type == AST_PROGRAM) {
            ASTNode *next = NULL;
            for (ASTNode *m = stmt->body; m; m = next) {
                next = m->next;
                m->next = NULL;
                if (!first_stmt) { first_stmt = m; last_stmt = m; }
                else { last_stmt->next = m; last_stmt = m; }
                add_child(root, m);
            }
            /* The children[] array shares those nodes with the list just
               spliced; drop it so freeing the wrapper does not free them. */
            free(stmt->children);
            stmt->children = NULL;
            stmt->child_count = 0;
            stmt->body = NULL;
            parser_free_ast(stmt);
            continue;
        }

        if (stmt) {
            if (!first_stmt) {
                first_stmt = stmt;
                last_stmt = stmt;
            } else {
                last_stmt->next = stmt;
                last_stmt = stmt;
            }
            add_child(root, stmt);
        } else {
            synchronize(&state);
        }
    }

    root->body = first_stmt;
    {
        NormSet seen = {NULL, 0, 0};
        normalize_builtin_methods(root, &seen);
        free(seen.items);
    }

    if (state.had_error) {
        fprintf(stderr, "Parser completed with errors\n");
        parser_free_ast(root);
        return NULL;
    }

    return root;
}

ASTNode* parser_parse_expression(CompilerContext *ctx) {
    if (!ctx || !ctx->tokens) return NULL;
    ParserState state = {ctx->tokens, ctx->token_count, ctx->current_token, 0, 0};
    ASTNode *expr = parse_expression(&state);
    ctx->current_token = state.current;
    return expr;
}

ASTNode* parser_parse_statement(CompilerContext *ctx) {
    if (!ctx || !ctx->tokens) return NULL;
    ParserState state = {ctx->tokens, ctx->token_count, ctx->current_token, 0, 0};
    ASTNode *stmt = parse_statement(&state);
    ctx->current_token = state.current;
    return stmt;
}

/* Free AST — tracks visited nodes to prevent double-free from shared references.
   The next-chain is traversed iteratively to avoid stack overflow on platforms
   with small default stacks (macOS: 512KB vs Linux: 8MB). */
typedef struct {
    void **ptrs;
    int count;
    int capacity;
} FreeSet;

static bool freeset_contains(FreeSet *fs, void *p) {
    if (!p || fs->capacity == 0) return false;
    unsigned h = (unsigned)((uintptr_t)p) * 0x9E3779B9U;
    h &= (unsigned)(fs->capacity - 1);
    while (fs->ptrs[h]) {
        if (fs->ptrs[h] == p) return true;
        h = (h + 1) & (unsigned)(fs->capacity - 1);
    }
    return false;
}

static void freeset_add(FreeSet *fs, void *p) {
    if (!p) return;
    if (fs->capacity == 0 || fs->count + 1 > fs->capacity * 3 / 4) {
        int ncap = fs->capacity ? fs->capacity * 2 : 64;
        void **tmp = calloc((size_t)ncap, sizeof(void *));
        if (!tmp) return; /* keep the old set; lookups may miss once */
        for (int i = 0; i < fs->capacity; i++) {
            if (!fs->ptrs[i]) continue;
            unsigned h = (unsigned)((uintptr_t)fs->ptrs[i]) * 0x9E3779B9U;
            h &= (unsigned)(ncap - 1);
            while (tmp[h]) h = (h + 1) & (unsigned)(ncap - 1);
            tmp[h] = fs->ptrs[i];
        }
        free(fs->ptrs);
        fs->ptrs = tmp;
        fs->capacity = ncap;
    }
    unsigned h = (unsigned)((uintptr_t)p) * 0x9E3779B9U;
    h &= (unsigned)(fs->capacity - 1);
    while (fs->ptrs[h]) h = (h + 1) & (unsigned)(fs->capacity - 1);
    fs->ptrs[h] = p;
    fs->count++;
}

static void free_ast_impl(ASTNode *node, FreeSet *fs) {
    while (node) {
        if (freeset_contains(fs, node)) return;
        freeset_add(fs, node);

        free(node->value);
        free(node->metadata);

        free_ast_impl(node->left, fs);
        free_ast_impl(node->right, fs);
        free_ast_impl(node->condition, fs);
        free_ast_impl(node->body, fs);

        if (node->children) {
            for (int i = 0; i < node->child_count; i++) {
                free_ast_impl(node->children[i], fs);
            }
            free(node->children);
        }

        ASTNode *next = node->next;
        free(node);
        node = next; /* iterate instead of recurse for next-chain */
    }
}

void parser_free_ast(ASTNode *node) {
    FreeSet fs = {NULL, 0, 0};
    free_ast_impl(node, &fs);
    free(fs.ptrs);
}
