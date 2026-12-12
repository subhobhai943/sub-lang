'use strict';

const fs = require('fs');
const os = require('os');
const path = require('path');
const { KEYWORD_MAP, BUILTIN_MAP, STDLIB_MAP } = require('./languageData');

/**
 * Semantic token legend shared between `sub-lsp` and VS Code extension.
 */
const SEMANTIC_TOKEN_TYPES = [
  'keyword',
  'type',
  'class',
  'function',
  'method',
  'parameter',
  'variable',
  'property',
  'string',
  'number',
  'comment',
  'operator',
  'namespace',
];

const SEMANTIC_TOKEN_MODIFIERS = [
  'declaration',
  'readonly',
  'defaultLibrary',
  'deprecated',
];

const TOKEN_TYPE_INDEX = new Map(SEMANTIC_TOKEN_TYPES.map((t, i) => [t, i]));
const TOKEN_MOD_BIT = new Map(SEMANTIC_TOKEN_MODIFIERS.map((m, i) => [m, 1 << i]));

/**
 * Split document text into lines (handling CRLF and LF cleanly).
 */
function splitLines(text) {
  return String(text || '').split(/\r?\n/);
}

/**
 * Tokenize a SUB source document into positioned tokens while preserving
 * comments, strings, `#embed ... #endembed` regions, numbers, identifiers,
 * and punctuation/operators. Fault-tolerant on incomplete code while typing.
 */
function tokenize(text) {
  const lines = splitLines(text);
  const tokens = [];
  let inBlockComment = false;
  let inEmbed = false;

  for (let lineIdx = 0; lineIdx < lines.length; lineIdx++) {
    const line = lines[lineIdx];
    const n = line.length;
    let col = 0;

    // Handle #embed / #endembed directives at line start
    const trimmed = line.trim();
    if (!inBlockComment && /^#embed\b/.test(trimmed)) {
      const startCol = line.indexOf('#');
      tokens.push({ type: 'directive', value: trimmed, line: lineIdx, startCol, endCol: n });
      inEmbed = true;
      continue;
    }
    if (!inBlockComment && inEmbed) {
      if (/^#endembed\b/.test(trimmed)) {
        const startCol = line.indexOf('#');
        tokens.push({ type: 'directive', value: trimmed, line: lineIdx, startCol, endCol: n });
        inEmbed = false;
      } else {
        tokens.push({ type: 'embed', value: line, line: lineIdx, startCol: 0, endCol: n });
      }
      continue;
    }

    while (col < n) {
      if (inBlockComment) {
        const endIdx = line.indexOf('*/', col);
        if (endIdx === -1) {
          tokens.push({ type: 'comment', value: line.slice(col), line: lineIdx, startCol: col, endCol: n });
          col = n;
        } else {
          tokens.push({ type: 'comment', value: line.slice(col, endIdx + 2), line: lineIdx, startCol: col, endCol: endIdx + 2 });
          col = endIdx + 2;
          inBlockComment = false;
        }
        continue;
      }

      const ch = line[col];
      if (ch === ' ' || ch === '\t') {
        col++;
        continue;
      }

      // Line comments: # or //
      if (ch === '#' || (ch === '/' && line[col + 1] === '/')) {
        tokens.push({ type: 'comment', value: line.slice(col), line: lineIdx, startCol: col, endCol: n });
        break;
      }

      // Block comment start /*
      if (ch === '/' && line[col + 1] === '*') {
        const endIdx = line.indexOf('*/', col + 2);
        if (endIdx === -1) {
          tokens.push({ type: 'comment', value: line.slice(col), line: lineIdx, startCol: col, endCol: n });
          inBlockComment = true;
          break;
        }
        tokens.push({ type: 'comment', value: line.slice(col, endIdx + 2), line: lineIdx, startCol: col, endCol: endIdx + 2 });
        col = endIdx + 2;
        continue;
      }

      // Strings ("..." or '...')
      if (ch === '"' || ch === "'") {
        const quote = ch;
        const start = col;
        col++;
        while (col < n) {
          if (line[col] === '\\' && col + 1 < n) {
            col += 2;
            continue;
          }
          if (line[col] === quote) {
            col++;
            break;
          }
          col++;
        }
        tokens.push({ type: 'string', value: line.slice(start, col), line: lineIdx, startCol: start, endCol: col });
        continue;
      }

      // Numbers (hex, bin, oct, float, int)
      if (ch >= '0' && ch <= '9') {
        const start = col;
        if (ch === '0' && (line[col + 1] === 'x' || line[col + 1] === 'X')) {
          col += 2;
          while (col < n && /[0-9a-fA-F]/.test(line[col])) col++;
        } else if (ch === '0' && (line[col + 1] === 'b' || line[col + 1] === 'B')) {
          col += 2;
          while (col < n && /[01]/.test(line[col])) col++;
        } else if (ch === '0' && (line[col + 1] === 'o' || line[col + 1] === 'O')) {
          col += 2;
          while (col < n && /[0-7]/.test(line[col])) col++;
        } else {
          while (col < n && /[0-9]/.test(line[col])) col++;
          if (line[col] === '.' && col + 1 < n && /[0-9]/.test(line[col + 1])) {
            col++;
            while (col < n && /[0-9]/.test(line[col])) col++;
          }
          if ((line[col] === 'e' || line[col] === 'E') && col + 1 < n) {
            let eCol = col + 1;
            if (line[eCol] === '+' || line[eCol] === '-') eCol++;
            if (eCol < n && /[0-9]/.test(line[eCol])) {
              col = eCol;
              while (col < n && /[0-9]/.test(line[col])) col++;
            }
          }
        }
        tokens.push({ type: 'number', value: line.slice(start, col), line: lineIdx, startCol: start, endCol: col });
        continue;
      }

      // Identifiers & keywords
      if (/[A-Za-z_]/.test(ch)) {
        const start = col;
        col++;
        while (col < n && /[A-Za-z0-9_]/.test(line[col])) col++;
        const word = line.slice(start, col);
        const type = KEYWORD_MAP.has(word) ? 'keyword' : 'ident';
        tokens.push({ type, value: word, line: lineIdx, startCol: start, endCol: col });
        continue;
      }

      // Two-char operators
      const two = line.slice(col, col + 2);
      if (['==', '!=', '<=', '>=', '&&', '||', '**', '+=', '-=', '*=', '/=', '%=', '<<', '>>', '->'].includes(two)) {
        tokens.push({ type: 'operator', value: two, line: lineIdx, startCol: col, endCol: col + 2 });
        col += 2;
        continue;
      }

      // Single-char punctuation/operators
      const punct = '(){}[],.:;'.includes(ch) ? 'punct' : 'operator';
      tokens.push({ type: punct, value: ch, line: lineIdx, startCol: col, endCol: col + 1 });
      col++;
    }
  }

  return tokens;
}

/**
 * Strip comments and strings from a single line (for quick brace counting / formatting).
 */
function stripStringsAndComments(line, state) {
  let out = '';
  let i = 0;
  let inBlock = state && state.inBlockComment ? true : false;
  while (i < line.length) {
    if (inBlock) {
      const end = line.indexOf('*/', i);
      if (end === -1) {
        if (state) state.inBlockComment = true;
        return out;
      }
      i = end + 2;
      inBlock = false;
      continue;
    }
    const ch = line[i];
    if (ch === '#' || (ch === '/' && line[i + 1] === '/')) {
      break;
    }
    if (ch === '/' && line[i + 1] === '*') {
      inBlock = true;
      i += 2;
      continue;
    }
    if (ch === '"' || ch === "'") {
      const q = ch;
      out += ' ';
      i++;
      while (i < line.length) {
        if (line[i] === '\\' && i + 1 < line.length) {
          i += 2;
          continue;
        }
        if (line[i] === q) {
          i++;
          break;
        }
        i++;
      }
      continue;
    }
    out += ch;
    i++;
  }
  if (state) state.inBlockComment = inBlock;
  return out;
}

/**
 * Extract doc-comment block immediately preceding `declLine` (0-indexed).
 */
function extractDocComment(lines, declLine) {
  const collected = [];
  let i = declLine - 1;
  while (i >= 0) {
    const trimmed = lines[i].trim();
    if (trimmed === '') {
      if (collected.length > 0) break;
      i--;
      continue;
    }
    if (trimmed.startsWith('#') && !/^#(?:embed|endembed)\b/.test(trimmed)) {
      const cleaned = trimmed.replace(/^#+\s?/, '');
      // Skip decorative divider lines like # =====
      if (!/^[=\-*_]{4,}$/.test(cleaned.trim())) {
        collected.unshift(cleaned);
      }
      i--;
      continue;
    }
    if (trimmed.startsWith('//')) {
      collected.unshift(trimmed.replace(/^\/\/+\s?/, ''));
      i--;
      continue;
    }
    if (trimmed.endsWith('*/')) {
      const block = [];
      let j = i;
      while (j >= 0) {
        const t = lines[j].trim();
        block.unshift(t.replace(/^\/\*\*?/, '').replace(/\*\/$/, '').replace(/^\*\s?/, '').trim());
        if (t.startsWith('/*')) break;
        j--;
      }
      return block.filter(Boolean).join('\n').trim();
    }
    break;
  }
  return collected.join('\n').trim();
}

/**
 * Parse parameter list string `a: int, b: string = "x"` into structured params.
 */
function parseParamList(rawParams) {
  if (!rawParams || !rawParams.trim()) return [];
  const params = [];
  let depth = 0;
  let current = '';
  for (let i = 0; i < rawParams.length; i++) {
    const ch = rawParams[i];
    if (ch === '(' || ch === '[' || ch === '{') depth++;
    else if (ch === ')' || ch === ']' || ch === '}') depth = Math.max(0, depth - 1);
    if (ch === ',' && depth === 0) {
      if (current.trim()) params.push(current.trim());
      current = '';
    } else {
      current += ch;
    }
  }
  if (current.trim()) params.push(current.trim());

  return params.map((p) => {
    const clean = p.replace(/=.*$/, '').trim();
    const colon = clean.indexOf(':');
    if (colon >= 0) {
      return {
        name: clean.slice(0, colon).trim(),
        type: clean.slice(colon + 1).trim() || 'auto',
        label: p.trim(),
      };
    }
    return { name: clean, type: 'auto', label: p.trim() };
  }).filter((p) => /^[A-Za-z_][A-Za-z0-9_]*$/.test(p.name));
}

/**
 * Find the matching closing brace line for a declaration starting on `startLine`.
 */
function findBlockEndLine(lines, startLine) {
  let depth = 0;
  let sawOpen = false;
  const state = { inBlockComment: false };
  for (let i = startLine; i < lines.length; i++) {
    const stripped = stripStringsAndComments(lines[i], state);
    for (let j = 0; j < stripped.length; j++) {
      if (stripped[j] === '{') {
        depth++;
        sawOpen = true;
      } else if (stripped[j] === '}') {
        depth--;
        if (sawOpen && depth <= 0) return i;
      }
    }
    if (!sawOpen && /^\s*end\b/.test(stripped) && i > startLine) {
      return i;
    }
  }
  return startLine;
}

/**
 * Parse a SUB document into symbols (hierarchical + flat), imports, classes,
 * functions, variables, constants, FFI functions, and folding ranges.
 */
function parseDocument(text, filePath = '') {
  const lines = splitLines(text);
  const tokens = tokenize(text);
  const symbols = [];
  const topLevelSymbols = [];
  const imports = [];
  const foldingRanges = [];

  // Track class & function scopes by brace depth
  const braceStack = [];
  let braceDepth = 0;
  let embedStart = -1;
  let blockCommentStart = -1;
  const stripState = { inBlockComment: false };

  for (let lineIdx = 0; lineIdx < lines.length; lineIdx++) {
    const line = lines[lineIdx];
    const trimmed = line.trim();

    // Folding for #embed ... #endembed
    if (/^#embed\b/.test(trimmed)) {
      embedStart = lineIdx;
      continue;
    }
    if (embedStart >= 0) {
      if (/^#endembed\b/.test(trimmed)) {
        if (lineIdx > embedStart) {
          foldingRanges.push({ startLine: embedStart, endLine: lineIdx, kind: 'region' });
        }
        embedStart = -1;
      }
      continue;
    }

    // Track multi-line block comments for folding
    const wasInComment = stripState.inBlockComment;
    if (!wasInComment && trimmed.startsWith('/*') && !trimmed.includes('*/')) {
      blockCommentStart = lineIdx;
    }
    const stripped = stripStringsAndComments(line, stripState);
    if (blockCommentStart >= 0 && !stripState.inBlockComment) {
      if (lineIdx > blockCommentStart) {
        foldingRanges.push({ startLine: blockCommentStart, endLine: lineIdx, kind: 'comment' });
      }
      blockCommentStart = -1;
    }

    // Current enclosing class/function
    const currentContainer = braceStack.length > 0 ? braceStack[braceStack.length - 1].symbol : null;
    const enclosingClass = [...braceStack].reverse().find((b) => b.symbol && b.symbol.kind === 'class');

    // 1. Imports: import "mod" [as alias]
    const importMatch = line.match(/^\s*import\s+["']([^"']+)["'](?:\s+as\s+([A-Za-z_][A-Za-z0-9_]*))?/);
    if (importMatch) {
      const modName = importMatch[1];
      const alias = importMatch[2] || null;
      const startCol = line.indexOf(modName);
      imports.push({
        module: modName,
        alias,
        line: lineIdx,
        startCol,
        endCol: startCol + modName.length,
        isPolyglot: /^(python|js|rust|c):/.test(modName),
      });
      if (alias) {
        const aliasCol = line.lastIndexOf(alias);
        const sym = {
          name: alias,
          kind: 'namespace',
          detail: `import "${modName}" as ${alias}`,
          doc: `Aliased import of \`"${modName}"\`.`,
          line: lineIdx,
          startCol: aliasCol,
          endCol: aliasCol + alias.length,
          endLine: lineIdx,
          children: [],
          module: modName,
          filePath,
        };
        symbols.push(sym);
        topLevelSymbols.push(sym);
      }
    }

    // 2. Class declaration: class Foo [extends Bar] {
    const classMatch = stripped.match(/^\s*class\s+([A-Za-z_][A-Za-z0-9_]*)(?:\s+extends\s+([A-Za-z_][A-Za-z0-9_]*))?/);
    if (classMatch) {
      const name = classMatch[1];
      const base = classMatch[2] || null;
      const startCol = line.indexOf(name, line.indexOf('class') + 5);
      const endLine = findBlockEndLine(lines, lineIdx);
      const doc = extractDocComment(lines, lineIdx);
      const sym = {
        name,
        kind: 'class',
        base,
        detail: base ? `class ${name} extends ${base}` : `class ${name}`,
        signature: base ? `class ${name} extends ${base}` : `class ${name}`,
        doc,
        line: lineIdx,
        startCol,
        endCol: startCol + name.length,
        endLine,
        children: [],
        filePath,
      };
      symbols.push(sym);
      topLevelSymbols.push(sym);
      if (stripped.includes('{')) {
        braceStack.push({ depth: braceDepth + 1, symbol: sym, startLine: lineIdx });
      }
    }

    // 3. Function / method declaration: [static|private|public|async] (fn|function|def) name(params)[: ret]
    const fnMatch = stripped.match(
      /^\s*(?:(?:public|private|protected|static|async)\s+)*(fn|function|def)\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)(?:\s*:\s*([A-Za-z_][A-Za-z0-9_]*))?/
    );
    if (fnMatch) {
      const kw = fnMatch[1];
      const name = fnMatch[2];
      const rawParams = fnMatch[3] || '';
      const returnType = fnMatch[4] || 'auto';
      const params = parseParamList(rawParams);
      const kwPos = line.indexOf(kw);
      const startCol = line.indexOf(name, kwPos + kw.length);
      const endLine = findBlockEndLine(lines, lineIdx);
      const doc = extractDocComment(lines, lineIdx);
      const isMethod = Boolean(enclosingClass);
      const sig = `fn ${name}(${rawParams.trim()})${returnType && returnType !== 'auto' ? `: ${returnType}` : ''}`;
      const sym = {
        name,
        kind: isMethod ? 'method' : 'function',
        containerName: enclosingClass ? enclosingClass.symbol.name : undefined,
        params,
        returnType,
        signature: sig,
        detail: sig,
        doc,
        line: lineIdx,
        startCol,
        endCol: startCol + name.length,
        endLine,
        children: [],
        filePath,
      };
      symbols.push(sym);
      if (currentContainer) {
        currentContainer.children.push(sym);
      } else {
        topLevelSymbols.push(sym);
      }

      // Register parameters as child symbols inside the function
      const parenOpen = line.indexOf('(', startCol);
      let searchFrom = parenOpen >= 0 ? parenOpen + 1 : startCol;
      for (const p of params) {
        const pCol = line.indexOf(p.name, searchFrom);
        if (pCol >= 0) {
          searchFrom = pCol + p.name.length;
          const pSym = {
            name: p.name,
            kind: 'parameter',
            type: p.type,
            containerName: name,
            detail: `${p.name}: ${p.type}`,
            signature: `(parameter) ${p.name}: ${p.type}`,
            doc: '',
            line: lineIdx,
            startCol: pCol,
            endCol: pCol + p.name.length,
            endLine,
            scopeStartLine: lineIdx,
            scopeEndLine: endLine,
            children: [],
            filePath,
          };
          symbols.push(pSym);
          sym.children.push(pSym);
        }
      }

      if (stripped.includes('{')) {
        braceStack.push({ depth: braceDepth + 1, symbol: sym, startLine: lineIdx });
      }
    }

    // 4. Variable / constant / class-field declaration: (let|const|var) name[: type] = ...
    const varMatch = stripped.match(/^\s*(let|const|var)\s+([A-Za-z_][A-Za-z0-9_]*)(?:\s*:\s*([A-Za-z_][A-Za-z0-9_]*))?\s*=/);
    if (varMatch) {
      const kw = varMatch[1];
      const name = varMatch[2];
      const explicitType = varMatch[3] || null;
      const kwPos = line.indexOf(kw);
      const startCol = line.indexOf(name, kwPos + kw.length);
      const rhs = line.slice(line.indexOf('=', startCol) + 1).trim();
      const inferredType = explicitType || inferSimpleType(rhs);
      const isConst = kw === 'const';
      const isClassField = Boolean(currentContainer && currentContainer.kind === 'class');
      const sym = {
        name,
        kind: isClassField ? 'property' : (isConst ? 'constant' : 'variable'),
        containerName: currentContainer ? currentContainer.name : undefined,
        type: inferredType,
        detail: isClassField ? `${currentContainer.name}.${name}: ${inferredType}` : `${kw} ${name}: ${inferredType}`,
        signature: isClassField ? `(property) ${currentContainer.name}.${name}: ${inferredType}` : `${kw} ${name}: ${inferredType}`,
        doc: extractDocComment(lines, lineIdx),
        line: lineIdx,
        startCol,
        endCol: startCol + name.length,
        endLine: lineIdx,
        scopeStartLine: currentContainer ? currentContainer.line : 0,
        scopeEndLine: currentContainer ? currentContainer.endLine : lines.length - 1,
        children: [],
        filePath,
      };
      symbols.push(sym);
      if (currentContainer) {
        currentContainer.children.push(sym);
      } else {
        topLevelSymbols.push(sym);
      }
    }

    // 5. Class field assignment inside methods: this.field = ... or self.field = ...
    if (enclosingClass) {
      const fieldMatch = stripped.match(/\b(this|self)\.([A-Za-z_][A-Za-z0-9_]*)\s*=/);
      if (fieldMatch) {
        const prefix = fieldMatch[1] + '.';
        const fieldName = fieldMatch[2];
        const exists = enclosingClass.symbol.children.some((c) => c.kind === 'property' && c.name === fieldName);
        if (!exists) {
          const startCol = line.indexOf(prefix + fieldName) + prefix.length;
          const propSym = {
            name: fieldName,
            kind: 'property',
            containerName: enclosingClass.symbol.name,
            detail: `${enclosingClass.symbol.name}.${fieldName}`,
            signature: `(property) ${enclosingClass.symbol.name}.${fieldName}`,
            doc: '',
            line: lineIdx,
            startCol,
            endCol: startCol + fieldName.length,
            endLine: lineIdx,
            children: [],
            filePath,
          };
          symbols.push(propSym);
          enclosingClass.symbol.children.push(propSym);
        }
      }
    }

    // 6. Track braces for folding & scope stack
    let openOnLine = 0;
    let closeOnLine = 0;
    for (let j = 0; j < stripped.length; j++) {
      if (stripped[j] === '{') {
        braceDepth++;
        openOnLine++;
        const alreadyPushed = braceStack.length > 0 && braceStack[braceStack.length - 1].startLine === lineIdx && braceStack[braceStack.length - 1].depth === braceDepth;
        if (!alreadyPushed) {
          braceStack.push({ depth: braceDepth, symbol: null, startLine: lineIdx });
        }
      } else if (stripped[j] === '}') {
        closeOnLine++;
        while (braceStack.length > 0 && braceStack[braceStack.length - 1].depth >= braceDepth) {
          const popped = braceStack.pop();
          if (lineIdx > popped.startLine) {
            foldingRanges.push({ startLine: popped.startLine, endLine: lineIdx });
          }
        }
        braceDepth = Math.max(0, braceDepth - 1);
      }
    }
    void openOnLine;
    void closeOnLine;
  }

  return {
    lines,
    tokens,
    symbols,
    topLevelSymbols,
    imports,
    foldingRanges,
    filePath,
  };
}

function inferSimpleType(rhs) {
  if (!rhs) return 'auto';
  if (/^["']/.test(rhs)) return 'string';
  if (/^(true|false)\b/.test(rhs)) return 'bool';
  if (/^null\b/.test(rhs)) return 'null';
  if (/^\[/.test(rhs)) return 'array';
  if (/^\{/.test(rhs)) return 'object';
  if (/^(0[xXbBoO][0-9a-fA-F]+|\d+)\s*(?:[#//].*)?$/.test(rhs)) return 'int';
  if (/^\d+\.\d+/.test(rhs)) return 'float';
  const newMatch = rhs.match(/^new\s+([A-Za-z_][A-Za-z0-9_]*)/);
  if (newMatch) return newMatch[1];
  const subNewMatch = rhs.match(/^([A-Za-z_][A-Za-z0-9_]*)\.new\b/);
  if (subNewMatch) return subNewMatch[1];
  const callMatch = rhs.match(/^([A-Za-z_][A-Za-z0-9_]*)\s*\(/);
  if (callMatch && BUILTIN_MAP.has(callMatch[1])) {
    return BUILTIN_MAP.get(callMatch[1]).returns;
  }
  return 'auto';
}

/**
 * Get identifier word and its range at (line, character).
 */
function getWordAtPosition(text, line, character) {
  const lines = splitLines(text);
  if (line < 0 || line >= lines.length) return null;
  const src = lines[line];
  if (character < 0 || character > src.length) return null;

  let start = character;
  let end = character;
  // If cursor is right after an identifier, look left
  if (start > 0 && (start >= src.length || !/[A-Za-z0-9_]/.test(src[start])) && /[A-Za-z0-9_]/.test(src[start - 1])) {
    start--;
    end = start;
  }
  if (start >= src.length || !/[A-Za-z0-9_]/.test(src[start])) return null;

  while (start > 0 && /[A-Za-z0-9_]/.test(src[start - 1])) start--;
  while (end < src.length && /[A-Za-z0-9_]/.test(src[end])) end++;
  const word = src.slice(start, end);
  if (!/^[A-Za-z_][A-Za-z0-9_]*$/.test(word)) return null;
  return { word, line, startCol: start, endCol: end };
}

/**
 * Detect whether cursor is inside an `import "..."` string literal.
 */
function getImportContext(text, line, character) {
  const lines = splitLines(text);
  if (line < 0 || line >= lines.length) return null;
  const before = lines[line].slice(0, character);
  const m = before.match(/^\s*import\s+["']([^"']*)$/);
  if (!m) return null;
  return {
    prefix: m[1],
    startCol: before.length - m[1].length,
    endCol: character,
  };
}

/**
 * Detect active function call context (callee name + 0-based active parameter index)
 * for Signature Help.
 */
function getCallContext(text, line, character) {
  const lines = splitLines(text);
  if (line < 0 || line >= lines.length) return null;

  // Scan backward across up to 8 lines to find the enclosing `callee(`
  const startLine = Math.max(0, line - 8);
  let slice = '';
  for (let l = startLine; l < line; l++) slice += lines[l] + '\n';
  slice += lines[line].slice(0, character);

  let parenDepth = 0;
  let bracketDepth = 0;
  let braceDepth = 0;
  let activeParam = 0;
  let inSingle = false;
  let inDouble = false;

  // Walk forward to mark quote state at each char, then walk backward cleanly
  const quoteMask = new Uint8Array(slice.length);
  for (let i = 0; i < slice.length; i++) {
    const c = slice[i];
    if (inDouble) {
      quoteMask[i] = 1;
      if (c === '\\') { i++; if (i < slice.length) quoteMask[i] = 1; }
      else if (c === '"') inDouble = false;
    } else if (inSingle) {
      quoteMask[i] = 1;
      if (c === '\\') { i++; if (i < slice.length) quoteMask[i] = 1; }
      else if (c === "'") inSingle = false;
    } else if (c === '"') {
      inDouble = true;
      quoteMask[i] = 1;
    } else if (c === "'") {
      inSingle = true;
      quoteMask[i] = 1;
    }
  }

  for (let i = slice.length - 1; i >= 0; i--) {
    if (quoteMask[i]) continue;
    const c = slice[i];
    if (c === ')') parenDepth++;
    else if (c === ']') bracketDepth++;
    else if (c === '}') braceDepth++;
    else if (c === '[') bracketDepth = Math.max(0, bracketDepth - 1);
    else if (c === '{') braceDepth = Math.max(0, braceDepth - 1);
    else if (c === ',' && parenDepth === 0 && bracketDepth === 0 && braceDepth === 0) {
      activeParam++;
    } else if (c === '(') {
      if (parenDepth === 0 && bracketDepth === 0 && braceDepth === 0) {
        const beforeParen = slice.slice(0, i).trimEnd();
        const nameMatch = beforeParen.match(/([A-Za-z_][A-Za-z0-9_]*)$/);
        if (!nameMatch) return null;
        return { callee: nameMatch[1], activeParameter: activeParam };
      }
      parenDepth--;
    }
  }
  return null;
}

/**
 * Resolve an `import "..."` specifier to an on-disk `.sb` file path.
 * Checks: relative to current file, workspace root, workspace `stdlib/`,
 * local `.sub_pkgs/sb/`, global `$SUB_HOME/sb/` / `~/.sub_pkgs/sb/`, and bundled stdlib.
 */
function resolveImportPath(modSpec, currentFilePath, workspaceRoots = []) {
  if (!modSpec || /^(python|js|rust|c):/.test(modSpec)) return null;

  const candidates = [];
  const pushFileOrMod = (base) => {
    if (base.endsWith('.sb') || base.endsWith('.sub')) {
      candidates.push(base);
    } else {
      candidates.push(base + '.sb');
      candidates.push(path.join(base, 'mod.sb'));
      candidates.push(path.join(base, 'index.sb'));
      candidates.push(path.join(base, 'src', 'mod.sb'));
    }
  };

  // 1. Relative to current file
  if (currentFilePath) {
    const dir = path.dirname(currentFilePath);
    pushFileOrMod(path.resolve(dir, modSpec));
    pushFileOrMod(path.join(dir, '.sub_pkgs', 'sb', modSpec));
    // Walk up to find repo stdlib/
    let cur = dir;
    for (let depth = 0; depth < 6; depth++) {
      pushFileOrMod(path.join(cur, 'stdlib', modSpec));
      pushFileOrMod(path.join(cur, '.sub_pkgs', 'sb', modSpec));
      const parent = path.dirname(cur);
      if (parent === cur) break;
      cur = parent;
    }
  }

  // 2. Workspace roots
  for (const root of workspaceRoots) {
    if (!root) continue;
    pushFileOrMod(path.join(root, modSpec));
    pushFileOrMod(path.join(root, 'stdlib', modSpec));
    pushFileOrMod(path.join(root, '.sub_pkgs', 'sb', modSpec));
  }

  // 3. Global SUB_HOME / ~/.sub_pkgs/sb
  const subHome = process.env.SUB_HOME || path.join(os.homedir(), '.sub_pkgs');
  pushFileOrMod(path.join(subHome, 'sb', modSpec));

  // 4. Repository stdlib relative to extension directory (`../stdlib`)
  const repoStdlib = path.resolve(__dirname, '..', '..', 'stdlib');
  pushFileOrMod(path.join(repoStdlib, modSpec));

  // 5. Installed system stdlib
  if (process.platform !== 'win32') {
    pushFileOrMod(path.join('/usr/local/lib/sub/stdlib', modSpec));
    pushFileOrMod(path.join('/usr/lib/sub/stdlib', modSpec));
  }

  for (const c of candidates) {
    try {
      if (fs.existsSync(c) && fs.statSync(c).isFile()) {
        return c;
      }
    } catch (_) {
      // ignore permission errors
    }
  }
  return null;
}

/**
 * Load and parse exported top-level symbols from all imported `.sb` files.
 */
function resolveImportedSymbols(parsedDoc, workspaceRoots = [], fileCache = new Map()) {
  const imported = [];
  for (const imp of parsedDoc.imports) {
    if (imp.isPolyglot) continue;
    const resolved = resolveImportPath(imp.module, parsedDoc.filePath, workspaceRoots);
    if (!resolved) continue;
    let modParsed = fileCache.get(resolved);
    if (!modParsed) {
      try {
        const content = fs.readFileSync(resolved, 'utf8');
        modParsed = parseDocument(content, resolved);
        fileCache.set(resolved, modParsed);
      } catch (_) {
        continue;
      }
    }
    for (const sym of modParsed.topLevelSymbols) {
      if (sym.name.startsWith('_')) continue; // skip internal stdlib helpers
      imported.push({
        ...sym,
        fromModule: imp.module,
        alias: imp.alias || null,
        resolvedPath: resolved,
      });
    }
  }
  return imported;
}

/**
 * Find all identifier occurrences of `word` in `parsedDoc` (excluding comments/strings).
 */
function findReferencesInDoc(parsedDoc, word) {
  const refs = [];
  for (const tok of parsedDoc.tokens) {
    if ((tok.type === 'ident' || tok.type === 'keyword') && tok.value === word) {
      refs.push({
        line: tok.line,
        startCol: tok.startCol,
        endCol: tok.endCol,
      });
    }
  }
  return refs;
}

/**
 * Resolve the best symbol declaration visible at `(line, word)`.
 */
function resolveSymbol(parsedDoc, word, line, importedSymbols = []) {
  // 1. Prefer innermost local variable/parameter whose scope contains `line`
  const scoped = parsedDoc.symbols.filter(
    (s) =>
      s.name === word &&
      (s.kind === 'parameter' || s.kind === 'variable' || s.kind === 'constant') &&
      (s.scopeStartLine === undefined || (line >= s.scopeStartLine && line <= s.scopeEndLine))
  );
  if (scoped.length > 0) {
    scoped.sort((a, b) => (b.scopeStartLine || 0) - (a.scopeStartLine || 0));
    return scoped[0];
  }

  // 2. Any top-level function, class, method, constant, variable, namespace
  const local = parsedDoc.symbols.find((s) => s.name === word);
  if (local) return local;

  // 3. Imported symbol from stdlib or local `.sb` file
  const imp = importedSymbols.find((s) => s.name === word);
  if (imp) return imp;

  return null;
}

/**
 * Compute LSP delta-encoded Semantic Tokens (`data: number[]`).
 */
function computeSemanticTokens(parsedDoc) {
  const data = [];
  let prevLine = 0;
  let prevChar = 0;

  const symbolKindMap = new Map();
  for (const s of parsedDoc.symbols) {
    if (!symbolKindMap.has(s.name)) {
      symbolKindMap.set(s.name, s.kind);
    }
  }

  const pushTok = (line, startCol, length, typeName, mods = []) => {
    if (length <= 0) return;
    const typeIdx = TOKEN_TYPE_INDEX.get(typeName);
    if (typeIdx === undefined) return;
    let modMask = 0;
    for (const m of mods) {
      modMask |= TOKEN_MOD_BIT.get(m) || 0;
    }
    const deltaLine = line - prevLine;
    const deltaStart = deltaLine === 0 ? startCol - prevChar : startCol;
    data.push(deltaLine, deltaStart, length, typeIdx, modMask);
    prevLine = line;
    prevChar = startCol;
  };

  const tokens = parsedDoc.tokens;
  for (let i = 0; i < tokens.length; i++) {
    const tok = tokens[i];
    const len = tok.endCol - tok.startCol;
    if (len <= 0) continue;

    if (tok.type === 'comment') {
      pushTok(tok.line, tok.startCol, len, 'comment');
    } else if (tok.type === 'string') {
      pushTok(tok.line, tok.startCol, len, 'string');
    } else if (tok.type === 'number') {
      pushTok(tok.line, tok.startCol, len, 'number');
    } else if (tok.type === 'keyword') {
      const kw = KEYWORD_MAP.get(tok.value);
      const mods = kw && kw.deprecated ? ['deprecated'] : [];
      if (kw && kw.kind === 'type') {
        pushTok(tok.line, tok.startCol, len, 'type', mods);
      } else {
        pushTok(tok.line, tok.startCol, len, 'keyword', mods);
      }
    } else if (tok.type === 'ident') {
      const prev = i > 0 ? tokens[i - 1] : null;
      const next = i + 1 < tokens.length ? tokens[i + 1] : null;
      const isDecl = prev && prev.type === 'keyword' && ['fn', 'function', 'def', 'class', 'let', 'const', 'var'].includes(prev.value);
      const isCall = next && next.type === 'punct' && next.value === '(';

      if (BUILTIN_MAP.has(tok.value) && isCall) {
        pushTok(tok.line, tok.startCol, len, 'function', ['defaultLibrary']);
      } else if (prev && prev.value === '.') {
        pushTok(tok.line, tok.startCol, len, isCall ? 'method' : 'property');
      } else {
        const symKind = symbolKindMap.get(tok.value);
        if (symKind === 'class') {
          pushTok(tok.line, tok.startCol, len, 'class', isDecl ? ['declaration'] : []);
        } else if (symKind === 'function' || symKind === 'method') {
          pushTok(tok.line, tok.startCol, len, symKind, isDecl ? ['declaration'] : []);
        } else if (symKind === 'parameter') {
          pushTok(tok.line, tok.startCol, len, 'parameter', isDecl ? ['declaration'] : []);
        } else if (symKind === 'constant') {
          pushTok(tok.line, tok.startCol, len, 'variable', isDecl ? ['declaration', 'readonly'] : ['readonly']);
        } else if (symKind === 'namespace') {
          pushTok(tok.line, tok.startCol, len, 'namespace', isDecl ? ['declaration'] : []);
        } else if (isCall) {
          pushTok(tok.line, tok.startCol, len, 'function');
        } else {
          pushTok(tok.line, tok.startCol, len, 'variable', isDecl ? ['declaration'] : []);
        }
      }
    }
  }

  return data;
}

/**
 * Compute parameter-name inlay hints for function calls within `range` (optional).
 */
function computeInlayHints(parsedDoc, importedSymbols = [], range = null) {
  const hints = [];
  const fnMap = new Map();
  for (const b of BUILTIN_MAP.values()) {
    fnMap.set(b.name, b.params);
  }
  for (const s of importedSymbols) {
    if ((s.kind === 'function' || s.kind === 'method') && s.params) {
      fnMap.set(s.name, s.params);
    }
  }
  for (const s of parsedDoc.symbols) {
    if ((s.kind === 'function' || s.kind === 'method') && s.params) {
      fnMap.set(s.name, s.params);
    }
  }

  const tokens = parsedDoc.tokens;
  for (let i = 0; i < tokens.length - 2; i++) {
    const tok = tokens[i];
    if (tok.type !== 'ident') continue;
    if (range && (tok.line < range.start.line || tok.line > range.end.line)) continue;
    // Skip function declarations (`fn foo(...)`)
    if (i > 0 && tokens[i - 1].type === 'keyword' && ['fn', 'function', 'def'].includes(tokens[i - 1].value)) {
      continue;
    }
    const next = tokens[i + 1];
    if (next.type !== 'punct' || next.value !== '(') continue;

    const params = fnMap.get(tok.value);
    if (!params || params.length < 2) continue;
    if (params.some((p) => p.name.startsWith('...'))) continue;

    // Collect top-level argument start tokens inside `(...)`
    let depth = 0;
    let argIndex = 0;
    let expectArgStart = true;
    for (let j = i + 2; j < tokens.length; j++) {
      const t = tokens[j];
      if (t.type === 'punct' && (t.value === '(' || t.value === '[' || t.value === '{')) {
        if (expectArgStart && depth === 0 && argIndex < params.length) {
          hints.push({
            position: { line: t.line, character: t.startCol },
            label: `${params[argIndex].name.replace(/\?$/, '')}:`,
            kind: 2, // Parameter
            paddingRight: true,
          });
          expectArgStart = false;
        }
        depth++;
      } else if (t.type === 'punct' && (t.value === ')' || t.value === ']' || t.value === '}')) {
        if (depth === 0 && t.value === ')') break;
        depth = Math.max(0, depth - 1);
      } else if (t.type === 'punct' && t.value === ',' && depth === 0) {
        argIndex++;
        expectArgStart = true;
      } else if (expectArgStart && depth === 0) {
        expectArgStart = false;
        if (argIndex < params.length) {
          const pName = params[argIndex].name.replace(/\?$/, '');
          // Skip redundant hint if argument identifier already matches parameter name
          if (!(t.type === 'ident' && t.value === pName)) {
            hints.push({
              position: { line: t.line, character: t.startCol },
              label: `${pName}:`,
              kind: 2,
              paddingRight: true,
            });
          }
        }
      }
    }
  }
  return hints;
}

/**
 * Brace-aware SUB source formatter that preserves strings, comments,
 * and `#embed ... #endembed` verbatim blocks.
 */
function formatDocument(text, options = {}) {
  const indentSize = Number.isInteger(options.indentSize) && options.indentSize > 0 ? options.indentSize : 4;
  const indentUnit = options.insertSpaces === false ? '\t' : ' '.repeat(indentSize);
  const eol = text.includes('\r\n') ? '\r\n' : '\n';
  const lines = splitLines(text);
  const formatted = [];

  let indent = 0;
  let inEmbed = false;
  const stripState = { inBlockComment: false };

  for (let i = 0; i < lines.length; i++) {
    const raw = lines[i];
    const trimmed = raw.trim();

    if (/^#embed\b/.test(trimmed)) {
      formatted.push(indentUnit.repeat(indent) + trimmed);
      inEmbed = true;
      continue;
    }
    if (inEmbed) {
      if (/^#endembed\b/.test(trimmed)) {
        formatted.push(indentUnit.repeat(indent) + trimmed);
        inEmbed = false;
      } else {
        formatted.push(raw.replace(/[ \t]+$/, ''));
      }
      continue;
    }

    if (trimmed === '') {
      // Avoid duplicate trailing blank lines
      if (formatted.length > 0 && formatted[formatted.length - 1] !== '') {
        formatted.push('');
      }
      continue;
    }

    const wasInBlockComment = stripState.inBlockComment;
    const stripped = stripStringsAndComments(raw, stripState);

    // Preserve continuation indentation inside multi-line block comments
    if (wasInBlockComment) {
      const prefix = trimmed.startsWith('*') ? indentUnit.repeat(indent) + ' ' : indentUnit.repeat(indent);
      formatted.push(prefix + trimmed);
      continue;
    }

    // Count leading closing braces/brackets/end/case/default for dedent before printing line
    let leadingClose = 0;
    const trimmedStripped = stripped.trim();
    for (let j = 0; j < trimmedStripped.length; j++) {
      if (trimmedStripped[j] === '}' || trimmedStripped[j] === ']') leadingClose++;
      else break;
    }
    if (leadingClose === 0 && /^(?:end\b|elif\b|else\b|catch\b|finally\b)/.test(trimmedStripped)) {
      if (/^end\b/.test(trimmedStripped)) leadingClose = 1;
    }

    const isCaseLabel = /^(?:case\b.*:|default\s*:)/.test(trimmedStripped);
    const lineIndent = Math.max(0, indent - leadingClose - (isCaseLabel && indent > 0 ? 0 : 0));
    formatted.push(indentUnit.repeat(lineIndent) + trimmed);

    // Update net brace depth for subsequent lines
    let opens = 0;
    let closes = 0;
    for (let j = 0; j < trimmedStripped.length; j++) {
      const c = trimmedStripped[j];
      if (c === '{' || c === '[') opens++;
      else if (c === '}' || c === ']') closes++;
    }
    if (/^end\b/.test(trimmedStripped) && closes === 0) closes = 1;
    indent = Math.max(0, indent + opens - closes);
  }

  // Ensure single trailing newline if original had content
  while (formatted.length > 0 && formatted[formatted.length - 1] === '') {
    formatted.pop();
  }
  return formatted.length > 0 ? formatted.join(eol) + eol : '';
}

module.exports = {
  SEMANTIC_TOKEN_TYPES,
  SEMANTIC_TOKEN_MODIFIERS,
  splitLines,
  tokenize,
  parseDocument,
  getWordAtPosition,
  getImportContext,
  getCallContext,
  resolveImportPath,
  resolveImportedSymbols,
  findReferencesInDoc,
  resolveSymbol,
  computeSemanticTokens,
  computeInlayHints,
  formatDocument,
  STDLIB_MAP,
};
