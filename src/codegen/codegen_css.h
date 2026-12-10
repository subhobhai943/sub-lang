/* ========================================
   SUB Language - CSS3 Transpiler
   File: src/codegen/codegen_css.h
   ======================================== */

#ifndef CODEGEN_CSS_H
#define CODEGEN_CSS_H

#include "sub_compiler.h"

/* Transpile SUB design tokens, style objects, classes, UI declarations,
   and #embed css blocks into clean, valid CSS3. */
char* codegen_css(ASTNode *ast, const char *source);

#endif /* CODEGEN_CSS_H */
