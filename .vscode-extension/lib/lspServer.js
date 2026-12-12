'use strict';

const fs = require('fs');
const path = require('path');
const { fileURLToPath, pathToFileURL } = require('url');
const {
  KEYWORDS,
  KEYWORD_MAP,
  BUILTINS,
  BUILTIN_MAP,
  STDLIB_MODULES,
  STDLIB_MAP,
  POLYGLOT_PREFIXES,
} = require('./languageData');
const {
  SEMANTIC_TOKEN_TYPES,
  SEMANTIC_TOKEN_MODIFIERS,
  splitLines,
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
} = require('./parser');
const { runDiagnostics, buildQuickFixes } = require('./diagnostics');
const { LspMessageReader, writeLspMessage } = require('./lspProtocol');

const SERVER_VERSION = '1.3.0';

// LSP SymbolKind enum
const SYMBOL_KIND = {
  File: 1,
  Module: 2,
  Namespace: 3,
  Class: 5,
  Method: 6,
  Property: 7,
  Field: 8,
  Constructor: 9,
  Function: 12,
  Variable: 13,
  Constant: 14,
};

// LSP CompletionItemKind enum
const COMPLETION_KIND = {
  Method: 2,
  Function: 3,
  Field: 5,
  Variable: 6,
  Class: 7,
  Module: 9,
  Property: 10,
  Keyword: 14,
  Snippet: 15,
  File: 17,
  Constant: 21,
  TypeParameter: 25,
};

function uriToFsPath(uri) {
  if (!uri || typeof uri !== 'string') return '';
  if (uri.startsWith('file://')) {
    try {
      return fileURLToPath(uri);
    } catch (_) {
      return '';
    }
  }
  return uri;
}

function fsPathToUri(fsPath) {
  if (!fsPath) return '';
  try {
    return pathToFileURL(path.resolve(fsPath)).toString();
  } catch (_) {
    return `file://${fsPath}`;
  }
}

/**
 * Convert a (line, character) position to a string offset in `text`.
 */
function positionToOffset(text, position) {
  let line = 0;
  let idx = 0;
  while (line < position.line && idx < text.length) {
    const nl = text.indexOf('\n', idx);
    if (nl === -1) return text.length;
    idx = nl + 1;
    line++;
  }
  return Math.min(text.length, idx + Math.max(0, position.character));
}

/**
 * Apply LSP full or incremental `contentChanges` to document text.
 */
function applyContentChanges(text, contentChanges) {
  let current = text;
  for (const change of contentChanges || []) {
    if (!change.range) {
      current = change.text;
    } else {
      const start = positionToOffset(current, change.range.start);
      const end = positionToOffset(current, change.range.end);
      current = current.slice(0, start) + change.text + current.slice(end);
    }
  }
  return current;
}

function symbolKindToLsp(kind) {
  switch (kind) {
    case 'class': return SYMBOL_KIND.Class;
    case 'method': return SYMBOL_KIND.Method;
    case 'function': return SYMBOL_KIND.Function;
    case 'constant': return SYMBOL_KIND.Constant;
    case 'property': return SYMBOL_KIND.Property;
    case 'namespace': return SYMBOL_KIND.Namespace;
    case 'parameter':
    case 'variable':
    default:
      return SYMBOL_KIND.Variable;
  }
}

function toDocumentSymbol(sym) {
  const startLine = Math.max(0, sym.line || 0);
  const endLine = Math.max(startLine, sym.endLine || startLine);
  const startCol = Math.max(0, sym.startCol || 0);
  const endCol = Math.max(startCol, sym.endCol || startCol + (sym.name ? sym.name.length : 1));
  const selRange = {
    start: { line: startLine, character: startCol },
    end: { line: startLine, character: endCol },
  };
  const fullRange = {
    start: { line: startLine, character: 0 },
    end: { line: endLine, character: endLine === startLine ? endCol : 1000 },
  };
  const out = {
    name: sym.name,
    detail: sym.detail || '',
    kind: symbolKindToLsp(sym.kind),
    range: fullRange,
    selectionRange: selRange,
  };
  if (sym.children && sym.children.length > 0) {
    out.children = sym.children
      .filter((c) => c.kind !== 'parameter')
      .map(toDocumentSymbol);
  }
  return out;
}

function collectWorkspaceSbFiles(roots, maxFiles = 200) {
  const results = [];
  const skipDirs = new Set(['.git', 'node_modules', 'target', '.sub_pkgs', 'dist', 'build', '.vscode-test']);

  const walk = (dir, depth) => {
    if (depth > 5 || results.length >= maxFiles) return;
    let entries;
    try {
      entries = fs.readdirSync(dir, { withFileTypes: true });
    } catch (_) {
      return;
    }
    for (const ent of entries) {
      if (results.length >= maxFiles) break;
      if (ent.name.startsWith('.') && ent.name !== '.vscode-extension') continue;
      const full = path.join(dir, ent.name);
      if (ent.isDirectory()) {
        if (!skipDirs.has(ent.name)) walk(full, depth + 1);
      } else if (ent.isFile() && (ent.name.endsWith('.sb') || ent.name.endsWith('.sub'))) {
        results.push(full);
      }
    }
  };

  for (const r of roots) {
    if (r) walk(r, 0);
  }
  return results;
}

/**
 * Core SUB Language Server Protocol (LSP 3.17) implementation.
 */
class SubLanguageServer {
  constructor(options = {}) {
    this._input = options.input || process.stdin;
    this._output = options.output || process.stdout;
    this._onExit = options.onExit || ((code) => process.exit(code));
    this._reader = null;

    this._initialized = false;
    this._shutdownRequested = false;
    this._workspaceRoots = [];
    this._settings = {
      subPath: options.subPath || '',
      diagnostics: {
        enable: true,
        runOnType: true,
        debounceMs: 220,
      },
      format: {
        indentSize: 4,
      },
      inlayHints: {
        enable: true,
      },
    };

    // uri -> { uri, filePath, version, text, parsed, diagnostics, diagSeq, diagTimer }
    this._docs = new Map();
    // resolvedPath -> parsedDocument cache for imported modules
    this._importCache = new Map();
  }

  start() {
    this._reader = new LspMessageReader(this._input);
    this._reader.on('message', (msg) => {
      this._dispatch(msg).catch((err) => {
        this._logError(`Unhandled LSP error: ${err.stack || err.message}`);
      });
    });
    this._reader.on('error', (err) => {
      this._logError(`LSP transport error: ${err.message}`);
    });
    this._reader.on('close', () => {
      this._cleanupTimers();
      this._onExit(this._shutdownRequested ? 0 : 1);
    });
  }

  _send(payload) {
    writeLspMessage(this._output, payload);
  }

  _sendNotification(method, params) {
    this._send({ jsonrpc: '2.0', method, params });
  }

  _logInfo(message) {
    this._sendNotification('window/logMessage', { type: 3, message: `[sub-lsp] ${message}` });
  }

  _logError(message) {
    this._sendNotification('window/logMessage', { type: 1, message: `[sub-lsp] ${message}` });
  }

  _cleanupTimers() {
    for (const doc of this._docs.values()) {
      if (doc.diagTimer) {
        clearTimeout(doc.diagTimer);
        doc.diagTimer = null;
      }
    }
  }

  async _dispatch(msg) {
    if (!msg || typeof msg !== 'object') return;
    const isRequest = msg.id !== undefined && typeof msg.method === 'string';

    if (msg.method === 'exit') {
      this._cleanupTimers();
      this._onExit(this._shutdownRequested ? 0 : 1);
      return;
    }

    if (this._shutdownRequested && isRequest) {
      this._send({
        jsonrpc: '2.0',
        id: msg.id,
        error: { code: -32600, message: 'Server is shutting down' },
      });
      return;
    }

    try {
      const result = await this._handleMethod(msg.method, msg.params);
      if (isRequest) {
        this._send({ jsonrpc: '2.0', id: msg.id, result: result === undefined ? null : result });
      }
    } catch (err) {
      if (isRequest) {
        this._send({
          jsonrpc: '2.0',
          id: msg.id,
          error: {
            code: err.lspCode || -32603,
            message: err.message || String(err),
          },
        });
      }
    }
  }

  async _handleMethod(method, params) {
    switch (method) {
      case 'initialize':
        return this._onInitialize(params || {});
      case 'initialized':
        this._initialized = true;
        this._logInfo(`SUB Language Server v${SERVER_VERSION} ready`);
        return null;
      case 'shutdown':
        this._shutdownRequested = true;
        this._cleanupTimers();
        return null;
      case '$/cancelRequest':
      case '$/setTrace':
        return null;

      case 'workspace/didChangeConfiguration':
        this._onDidChangeConfiguration(params || {});
        return null;
      case 'workspace/didChangeWatchedFiles':
        this._importCache.clear();
        return null;

      case 'textDocument/didOpen':
        this._onDidOpen(params);
        return null;
      case 'textDocument/didChange':
        this._onDidChange(params);
        return null;
      case 'textDocument/didSave':
        this._onDidSave(params);
        return null;
      case 'textDocument/didClose':
        this._onDidClose(params);
        return null;

      case 'textDocument/completion':
        return this._onCompletion(params);
      case 'textDocument/hover':
        return this._onHover(params);
      case 'textDocument/signatureHelp':
        return this._onSignatureHelp(params);
      case 'textDocument/definition':
        return this._onDefinition(params);
      case 'textDocument/references':
        return this._onReferences(params);
      case 'textDocument/documentHighlight':
        return this._onDocumentHighlight(params);
      case 'textDocument/documentSymbol':
        return this._onDocumentSymbol(params);
      case 'workspace/symbol':
        return this._onWorkspaceSymbol(params);
      case 'textDocument/prepareRename':
        return this._onPrepareRename(params);
      case 'textDocument/rename':
        return this._onRename(params);
      case 'textDocument/codeAction':
        return this._onCodeAction(params);
      case 'textDocument/formatting':
        return this._onFormatting(params);
      case 'textDocument/foldingRange':
        return this._onFoldingRange(params);
      case 'textDocument/semanticTokens/full':
        return this._onSemanticTokensFull(params);
      case 'textDocument/inlayHint':
        return this._onInlayHint(params);

      // Custom request for explicit check command
      case 'sub/checkFile':
        return this._onCheckFileRequest(params || {});

      default:
        return null;
    }
  }

  _onInitialize(params) {
    this._workspaceRoots = [];
    if (Array.isArray(params.workspaceFolders)) {
      for (const f of params.workspaceFolders) {
        const p = uriToFsPath(f.uri);
        if (p) this._workspaceRoots.push(p);
      }
    } else if (params.rootUri) {
      const p = uriToFsPath(params.rootUri);
      if (p) this._workspaceRoots.push(p);
    } else if (params.rootPath) {
      this._workspaceRoots.push(params.rootPath);
    }

    if (params.initializationOptions) {
      this._applySettings(params.initializationOptions);
    }

    return {
      serverInfo: {
        name: 'sub-lsp',
        version: SERVER_VERSION,
      },
      capabilities: {
        textDocumentSync: {
          openClose: true,
          change: 2, // Incremental
          save: { includeText: true },
        },
        completionProvider: {
          triggerCharacters: ['.', '"', "'", ':', '/'],
          resolveProvider: false,
        },
        hoverProvider: true,
        signatureHelpProvider: {
          triggerCharacters: ['(', ','],
          retriggerCharacters: [','],
        },
        definitionProvider: true,
        referencesProvider: true,
        documentHighlightProvider: true,
        documentSymbolProvider: true,
        workspaceSymbolProvider: true,
        renameProvider: { prepareProvider: true },
        codeActionProvider: {
          codeActionKinds: ['quickfix', 'source.fixAll'],
        },
        documentFormattingProvider: true,
        foldingRangeProvider: true,
        semanticTokensProvider: {
          legend: {
            tokenTypes: SEMANTIC_TOKEN_TYPES,
            tokenModifiers: SEMANTIC_TOKEN_MODIFIERS,
          },
          full: true,
        },
        inlayHintProvider: true,
      },
    };
  }

  _applySettings(cfg) {
    if (!cfg || typeof cfg !== 'object') return;
    const subCfg = cfg.sub && typeof cfg.sub === 'object' ? cfg.sub : cfg;
    if (typeof subCfg.subPath === 'string') {
      this._settings.subPath = subCfg.subPath;
    }
    if (subCfg.diagnostics && typeof subCfg.diagnostics === 'object') {
      if (typeof subCfg.diagnostics.enable === 'boolean') {
        this._settings.diagnostics.enable = subCfg.diagnostics.enable;
      }
      if (typeof subCfg.diagnostics.runOnType === 'boolean') {
        this._settings.diagnostics.runOnType = subCfg.diagnostics.runOnType;
      }
      if (typeof subCfg.diagnostics.debounceMs === 'number') {
        this._settings.diagnostics.debounceMs = Math.max(0, subCfg.diagnostics.debounceMs);
      }
    }
    if (subCfg.format && typeof subCfg.format.indentSize === 'number') {
      this._settings.format.indentSize = subCfg.format.indentSize;
    }
    if (subCfg.inlayHints && typeof subCfg.inlayHints.enable === 'boolean') {
      this._settings.inlayHints.enable = subCfg.inlayHints.enable;
    }
  }

  _onDidChangeConfiguration(params) {
    if (params.settings) {
      this._applySettings(params.settings);
      for (const doc of this._docs.values()) {
        this._scheduleDiagnostics(doc, 0);
      }
    }
  }

  _onDidOpen(params) {
    const td = params && params.textDocument;
    if (!td || !td.uri) return;
    const filePath = uriToFsPath(td.uri);
    const doc = {
      uri: td.uri,
      filePath,
      version: td.version || 0,
      text: td.text || '',
      parsed: parseDocument(td.text || '', filePath),
      diagnostics: [],
      diagSeq: 0,
      diagTimer: null,
    };
    this._docs.set(td.uri, doc);
    this._scheduleDiagnostics(doc, 0);
  }

  _onDidChange(params) {
    const td = params && params.textDocument;
    if (!td || !td.uri) return;
    const doc = this._docs.get(td.uri);
    if (!doc) return;
    doc.version = td.version;
    doc.text = applyContentChanges(doc.text, params.contentChanges);
    doc.parsed = parseDocument(doc.text, doc.filePath);
    if (doc.filePath && this._importCache.has(doc.filePath)) {
      this._importCache.set(doc.filePath, doc.parsed);
    }
    if (this._settings.diagnostics.enable && this._settings.diagnostics.runOnType) {
      this._scheduleDiagnostics(doc, this._settings.diagnostics.debounceMs);
    }
  }

  _onDidSave(params) {
    const td = params && params.textDocument;
    if (!td || !td.uri) return;
    const doc = this._docs.get(td.uri);
    if (!doc) return;
    if (typeof params.text === 'string') {
      doc.text = params.text;
      doc.parsed = parseDocument(doc.text, doc.filePath);
    }
    this._importCache.clear();
    this._scheduleDiagnostics(doc, 0);
  }

  _onDidClose(params) {
    const td = params && params.textDocument;
    if (!td || !td.uri) return;
    const doc = this._docs.get(td.uri);
    if (doc && doc.diagTimer) {
      clearTimeout(doc.diagTimer);
    }
    this._docs.delete(td.uri);
    this._sendNotification('textDocument/publishDiagnostics', {
      uri: td.uri,
      diagnostics: [],
    });
  }

  _scheduleDiagnostics(doc, delayMs) {
    if (doc.diagTimer) {
      clearTimeout(doc.diagTimer);
      doc.diagTimer = null;
    }
    if (!this._settings.diagnostics.enable) {
      doc.diagnostics = [];
      this._sendNotification('textDocument/publishDiagnostics', {
        uri: doc.uri,
        version: doc.version,
        diagnostics: [],
      });
      return;
    }
    const run = () => {
      doc.diagTimer = null;
      this._runDiagnosticsForDoc(doc);
    };
    if (delayMs <= 0) {
      run();
    } else {
      doc.diagTimer = setTimeout(run, delayMs);
    }
  }

  async _runDiagnosticsForDoc(doc) {
    const seq = ++doc.diagSeq;
    const snapshotText = doc.text;
    const snapshotVersion = doc.version;
    const result = await runDiagnostics(snapshotText, doc.filePath, {
      subPath: this._settings.subPath,
      workspaceRoots: this._workspaceRoots,
    });
    // Discard stale diagnostic results if newer edits occurred
    if (doc.diagSeq !== seq || !this._docs.has(doc.uri)) return result.diagnostics;
    doc.diagnostics = result.diagnostics;
    this._sendNotification('textDocument/publishDiagnostics', {
      uri: doc.uri,
      version: snapshotVersion,
      diagnostics: result.diagnostics,
    });
    return result.diagnostics;
  }

  async _onCheckFileRequest(params) {
    const uri = params.uri;
    const doc = this._docs.get(uri);
    if (!doc) {
      return { count: 0, diagnostics: [] };
    }
    const diagnostics = await this._runDiagnosticsForDoc(doc);
    return { count: diagnostics.length, diagnostics };
  }

  _getDoc(params) {
    const uri = params && params.textDocument && params.textDocument.uri;
    return uri ? this._docs.get(uri) : null;
  }

  _getImportedSymbols(doc) {
    return resolveImportedSymbols(doc.parsed, this._workspaceRoots, this._importCache);
  }

  _onCompletion(params) {
    const doc = this._getDoc(params);
    if (!doc) return { isIncomplete: false, items: [] };
    const { line, character } = params.position;
    const items = [];

    // 1. Inside `import "..."` -> stdlib modules, polyglot prefixes, local `.sb` files
    const importCtx = getImportContext(doc.text, line, character);
    if (importCtx) {
      for (const mod of STDLIB_MODULES) {
        items.push({
          label: mod.name,
          kind: COMPLETION_KIND.Module,
          detail: `stdlib/${mod.name}.sb`,
          documentation: { kind: 'markdown', value: mod.doc },
          sortText: `0_${mod.name}`,
        });
      }
      for (const poly of POLYGLOT_PREFIXES) {
        items.push({
          label: poly.prefix,
          kind: COMPLETION_KIND.Module,
          detail: poly.detail,
          documentation: { kind: 'markdown', value: poly.doc },
          sortText: `1_${poly.prefix}`,
        });
      }
      // Local sibling `.sb` files
      if (doc.filePath) {
        try {
          const dir = path.dirname(doc.filePath);
          const curBase = path.basename(doc.filePath);
          for (const entry of fs.readdirSync(dir)) {
            if ((entry.endsWith('.sb') || entry.endsWith('.sub')) && entry !== curBase) {
              const rel = `./${entry}`;
              items.push({
                label: rel,
                kind: COMPLETION_KIND.File,
                detail: 'Local SUB module',
                sortText: `2_${rel}`,
              });
            }
          }
        } catch (_) {
          // ignore
        }
      }
      return { isIncomplete: false, items };
    }

    // 2. Member / dot completion (`this.`, `self.`, `<Class>.`, `<instance>.`, or `<alias>.`)
    const lineText = doc.parsed.lines[line] || '';
    const beforeCursor = lineText.slice(0, character);
    const dotMatch = beforeCursor.match(/([A-Za-z_][A-Za-z0-9_]*)\.\s*[A-Za-z0-9_]*$/);
    if (dotMatch) {
      const receiver = dotMatch[1];
      const pushClassMembers = (cls) => {
        for (const member of cls.children) {
          if (member.kind === 'method' || member.kind === 'property') {
            items.push({
              label: member.name,
              kind: member.kind === 'method' ? COMPLETION_KIND.Method : COMPLETION_KIND.Property,
              detail: member.detail,
              documentation: member.doc ? { kind: 'markdown', value: member.doc } : undefined,
            });
          }
        }
      };

      if (receiver === 'this' || receiver === 'self') {
        const cls = doc.parsed.symbols.find(
          (s) => s.kind === 'class' && line >= s.line && line <= s.endLine
        );
        if (cls) {
          pushClassMembers(cls);
          return { isIncomplete: false, items };
        }
      }

      // Direct class reference (`Point.` -> `new` + members)
      const directCls = doc.parsed.symbols.find((s) => s.kind === 'class' && s.name === receiver);
      if (directCls) {
        items.push({
          label: 'new',
          kind: COMPLETION_KIND.Method,
          detail: `${directCls.name}.new`,
          documentation: { kind: 'markdown', value: `Creates a new instance of \`${directCls.name}\`.` },
        });
        pushClassMembers(directCls);
        return { isIncomplete: false, items };
      }

      // Typed instance variable (`let p = Point.new` -> `p.`)
      const varSym = resolveSymbol(doc.parsed, receiver, line, []);
      if (varSym && varSym.type) {
        const instCls = doc.parsed.symbols.find((s) => s.kind === 'class' && s.name === varSym.type);
        if (instCls) {
          pushClassMembers(instCls);
          return { isIncomplete: false, items };
        }
      }

      // Module alias completion (`import "math" as m` -> `m.`)
      const imported = this._getImportedSymbols(doc).filter((s) => s.alias === receiver);
      if (imported.length > 0) {
        for (const sym of imported) {
          items.push({
            label: sym.name,
            kind: sym.kind === 'function' ? COMPLETION_KIND.Function : COMPLETION_KIND.Constant,
            detail: `${sym.detail} (from "${sym.fromModule}")`,
            documentation: sym.doc ? { kind: 'markdown', value: sym.doc } : undefined,
          });
        }
        return { isIncomplete: false, items };
      }
    }

    // 3. General scope completion: local symbols, imported symbols, builtins, keywords
    const seen = new Set();

    // Local symbols
    for (const sym of doc.parsed.symbols) {
      if (seen.has(sym.name)) continue;
      if (
        (sym.kind === 'parameter' || sym.kind === 'variable') &&
        sym.scopeStartLine !== undefined &&
        (line < sym.scopeStartLine || line > sym.scopeEndLine)
      ) {
        continue;
      }
      seen.add(sym.name);
      const kindMap = {
        function: COMPLETION_KIND.Function,
        method: COMPLETION_KIND.Method,
        class: COMPLETION_KIND.Class,
        constant: COMPLETION_KIND.Constant,
        property: COMPLETION_KIND.Property,
        namespace: COMPLETION_KIND.Module,
      };
      items.push({
        label: sym.name,
        kind: kindMap[sym.kind] || COMPLETION_KIND.Variable,
        detail: sym.detail,
        documentation: sym.doc ? { kind: 'markdown', value: sym.doc } : undefined,
        sortText: `0_${sym.name}`,
      });
    }

    // Imported symbols from stdlib & local `.sb` files
    for (const sym of this._getImportedSymbols(doc)) {
      if (sym.alias || seen.has(sym.name)) continue;
      seen.add(sym.name);
      items.push({
        label: sym.name,
        kind: sym.kind === 'class' ? COMPLETION_KIND.Class : sym.kind === 'constant' ? COMPLETION_KIND.Constant : COMPLETION_KIND.Function,
        detail: `${sym.detail}  [${sym.fromModule}]`,
        documentation: sym.doc ? { kind: 'markdown', value: sym.doc } : undefined,
        sortText: `1_${sym.name}`,
      });
    }

    // Builtins
    for (const fn of BUILTINS) {
      if (seen.has(fn.name)) continue;
      seen.add(fn.name);
      items.push({
        label: fn.name,
        kind: COMPLETION_KIND.Function,
        detail: `${fn.signature}  [${fn.category}]`,
        documentation: { kind: 'markdown', value: `\`\`\`sub\n${fn.signature}\n\`\`\`\n\n${fn.doc}` },
        sortText: `2_${fn.name}`,
      });
    }

    // Keywords (skip deprecated from primary suggestions or sort last)
    for (const kw of KEYWORDS) {
      if (seen.has(kw.name)) continue;
      seen.add(kw.name);
      items.push({
        label: kw.name,
        kind: kw.kind === 'type' ? COMPLETION_KIND.TypeParameter : COMPLETION_KIND.Keyword,
        detail: kw.detail,
        documentation: { kind: 'markdown', value: kw.doc },
        tags: kw.deprecated ? [1] : undefined, // CompletionItemTag.Deprecated = 1
        sortText: kw.deprecated ? `9_${kw.name}` : `3_${kw.name}`,
      });
    }

    return { isIncomplete: false, items };
  }

  _onHover(params) {
    const doc = this._getDoc(params);
    if (!doc) return null;
    const { line, character } = params.position;

    // 1. Hovering inside an `import "module"` path
    for (const imp of doc.parsed.imports) {
      if (imp.line === line && character >= imp.startCol && character <= imp.endCol) {
        const std = STDLIB_MAP.get(imp.module);
        const resolved = resolveImportPath(imp.module, doc.filePath, this._workspaceRoots);
        const parts = [`**Module** \`"${imp.module}"\``];
        if (std) parts.push(std.doc);
        if (resolved) parts.push(`Resolved path: \`${resolved}\``);
        if (imp.isPolyglot) parts.push('Polyglot foreign package import.');
        return {
          contents: { kind: 'markdown', value: parts.join('\n\n') },
          range: {
            start: { line, character: imp.startCol },
            end: { line, character: imp.endCol },
          },
        };
      }
    }

    const hit = getWordAtPosition(doc.text, line, character);
    if (!hit) return null;
    const word = hit.word;
    const range = {
      start: { line: hit.line, character: hit.startCol },
      end: { line: hit.line, character: hit.endCol },
    };

    // 2. User-defined or imported symbol
    const imported = this._getImportedSymbols(doc);
    const sym = resolveSymbol(doc.parsed, word, line, imported);
    if (sym) {
      const blocks = [`\`\`\`sub\n${sym.signature || sym.detail}\n\`\`\``];
      if (sym.fromModule) {
        blocks.push(`*Imported from* \`"${sym.fromModule}"\``);
      }
      if (sym.doc) {
        blocks.push(sym.doc);
      }
      return {
        contents: { kind: 'markdown', value: blocks.join('\n\n') },
        range,
      };
    }

    // 3. Builtin function
    if (BUILTIN_MAP.has(word)) {
      const fn = BUILTIN_MAP.get(word);
      return {
        contents: {
          kind: 'markdown',
          value: `\`\`\`sub\n${fn.signature}\n\`\`\`\n\n*Builtin (${fn.category})* — ${fn.doc}`,
        },
        range,
      };
    }

    // 4. Keyword
    if (KEYWORD_MAP.has(word)) {
      const kw = KEYWORD_MAP.get(word);
      return {
        contents: {
          kind: 'markdown',
          value: `**keyword** \`${kw.name}\` — ${kw.detail}\n\n${kw.doc}`,
        },
        range,
      };
    }

    return null;
  }

  _onSignatureHelp(params) {
    const doc = this._getDoc(params);
    if (!doc) return null;
    const { line, character } = params.position;
    const ctx = getCallContext(doc.text, line, character);
    if (!ctx) return null;

    let signatureLabel = '';
    let docText = '';
    let paramInfos = [];

    const imported = this._getImportedSymbols(doc);
    const sym = resolveSymbol(doc.parsed, ctx.callee, line, imported);
    if (sym && (sym.kind === 'function' || sym.kind === 'method') && sym.params) {
      signatureLabel = sym.signature;
      docText = sym.doc || (sym.fromModule ? `Imported from "${sym.fromModule}"` : '');
      paramInfos = sym.params.map((p) => ({ label: p.label }));
    } else if (BUILTIN_MAP.has(ctx.callee)) {
      const fn = BUILTIN_MAP.get(ctx.callee);
      signatureLabel = fn.signature;
      docText = fn.doc;
      paramInfos = fn.params.map((p) => ({ label: p.label }));
    } else {
      return null;
    }

    const activeParameter = paramInfos.length > 0
      ? Math.min(ctx.activeParameter, paramInfos.length - 1)
      : 0;

    return {
      signatures: [
        {
          label: signatureLabel,
          documentation: docText ? { kind: 'markdown', value: docText } : undefined,
          parameters: paramInfos,
        },
      ],
      activeSignature: 0,
      activeParameter,
    };
  }

  _onDefinition(params) {
    const doc = this._getDoc(params);
    if (!doc) return null;
    const { line, character } = params.position;

    // 1. Go to Definition on `import "foo"` -> open resolved `.sb` file
    for (const imp of doc.parsed.imports) {
      if (imp.line === line && character >= imp.startCol && character <= imp.endCol) {
        const resolved = resolveImportPath(imp.module, doc.filePath, this._workspaceRoots);
        if (resolved) {
          return {
            uri: fsPathToUri(resolved),
            range: {
              start: { line: 0, character: 0 },
              end: { line: 0, character: 0 },
            },
          };
        }
        return null;
      }
    }

    // 2. Symbol definition (in-file or imported `.sb` / `stdlib/*.sb`)
    const hit = getWordAtPosition(doc.text, line, character);
    if (!hit) return null;
    const imported = this._getImportedSymbols(doc);
    const sym = resolveSymbol(doc.parsed, hit.word, line, imported);
    if (!sym) return null;

    const targetUri = sym.resolvedPath ? fsPathToUri(sym.resolvedPath) : doc.uri;
    return {
      uri: targetUri,
      range: {
        start: { line: sym.line, character: sym.startCol },
        end: { line: sym.line, character: sym.endCol },
      },
    };
  }

  _onReferences(params) {
    const doc = this._getDoc(params);
    if (!doc) return [];
    const { line, character } = params.position;
    const hit = getWordAtPosition(doc.text, line, character);
    if (!hit) return [];

    const includeDecl = params.context ? params.context.includeDeclaration !== false : true;
    const locations = [];

    for (const openDoc of this._docs.values()) {
      const refs = findReferencesInDoc(openDoc.parsed, hit.word);
      for (const r of refs) {
        if (!includeDecl && openDoc.uri === doc.uri) {
          const isDecl = openDoc.parsed.symbols.some(
            (s) => s.name === hit.word && s.line === r.line && s.startCol === r.startCol
          );
          if (isDecl) continue;
        }
        locations.push({
          uri: openDoc.uri,
          range: {
            start: { line: r.line, character: r.startCol },
            end: { line: r.line, character: r.endCol },
          },
        });
      }
    }
    return locations;
  }

  _onDocumentHighlight(params) {
    const doc = this._getDoc(params);
    if (!doc) return [];
    const { line, character } = params.position;
    const hit = getWordAtPosition(doc.text, line, character);
    if (!hit) return [];

    const refs = findReferencesInDoc(doc.parsed, hit.word);
    return refs.map((r) => {
      const isDecl = doc.parsed.symbols.some(
        (s) => s.name === hit.word && s.line === r.line && s.startCol === r.startCol
      );
      return {
        range: {
          start: { line: r.line, character: r.startCol },
          end: { line: r.line, character: r.endCol },
        },
        kind: isDecl ? 3 : 2, // Write : Read
      };
    });
  }

  _onDocumentSymbol(params) {
    const doc = this._getDoc(params);
    if (!doc) return [];
    return doc.parsed.topLevelSymbols.map(toDocumentSymbol);
  }

  _onWorkspaceSymbol(params) {
    const query = String((params && params.query) || '').toLowerCase();
    const results = [];
    const visitedPaths = new Set();

    const addFromParsed = (uri, parsed) => {
      for (const sym of parsed.symbols) {
        if (sym.kind === 'parameter') continue;
        if (query && !sym.name.toLowerCase().includes(query)) continue;
        results.push({
          name: sym.name,
          kind: symbolKindToLsp(sym.kind),
          containerName: sym.containerName || undefined,
          location: {
            uri,
            range: {
              start: { line: sym.line, character: sym.startCol },
              end: { line: sym.line, character: sym.endCol },
            },
          },
        });
      }
    };

    for (const openDoc of this._docs.values()) {
      if (openDoc.filePath) visitedPaths.add(path.resolve(openDoc.filePath));
      addFromParsed(openDoc.uri, openDoc.parsed);
    }

    for (const filePath of collectWorkspaceSbFiles(this._workspaceRoots)) {
      const abs = path.resolve(filePath);
      if (visitedPaths.has(abs)) continue;
      visitedPaths.add(abs);
      try {
        const text = fs.readFileSync(abs, 'utf8');
        const parsed = parseDocument(text, abs);
        addFromParsed(fsPathToUri(abs), parsed);
      } catch (_) {
        // ignore unreadable files
      }
    }

    return results.slice(0, 200);
  }

  _onPrepareRename(params) {
    const doc = this._getDoc(params);
    if (!doc) return null;
    const { line, character } = params.position;
    const hit = getWordAtPosition(doc.text, line, character);
    if (!hit) return null;
    if (KEYWORD_MAP.has(hit.word) || BUILTIN_MAP.has(hit.word)) {
      const err = new Error(`Cannot rename SUB keyword or builtin '${hit.word}'`);
      err.lspCode = -32602;
      throw err;
    }
    return {
      range: {
        start: { line: hit.line, character: hit.startCol },
        end: { line: hit.line, character: hit.endCol },
      },
      placeholder: hit.word,
    };
  }

  _onRename(params) {
    const doc = this._getDoc(params);
    if (!doc) return null;
    const newName = String((params && params.newName) || '').trim();
    if (!/^[A-Za-z_][A-Za-z0-9_]*$/.test(newName) || KEYWORD_MAP.has(newName)) {
      const err = new Error(`Invalid SUB identifier '${newName}'`);
      err.lspCode = -32602;
      throw err;
    }

    const { line, character } = params.position;
    const hit = getWordAtPosition(doc.text, line, character);
    if (!hit || KEYWORD_MAP.has(hit.word) || BUILTIN_MAP.has(hit.word)) {
      return null;
    }

    const changes = {};
    const refs = findReferencesInDoc(doc.parsed, hit.word);
    if (refs.length > 0) {
      changes[doc.uri] = refs.map((r) => ({
        range: {
          start: { line: r.line, character: r.startCol },
          end: { line: r.line, character: r.endCol },
        },
        newText: newName,
      }));
    }
    return { changes };
  }

  _onCodeAction(params) {
    const doc = this._getDoc(params);
    if (!doc) return [];
    const contextDiags = (params.context && params.context.diagnostics) || [];
    const range = params.range;
    const fallbackDiags = contextDiags.length > 0
      ? contextDiags
      : doc.diagnostics.filter(
          (d) =>
            !range ||
            (d.range.end.line >= range.start.line && d.range.start.line <= range.end.line)
        );
    return buildQuickFixes(doc.uri, doc.text, fallbackDiags);
  }

  _onFormatting(params) {
    const doc = this._getDoc(params);
    if (!doc) return [];
    const tabSize = (params.options && params.options.tabSize) || this._settings.format.indentSize;
    const insertSpaces = params.options ? params.options.insertSpaces !== false : true;
    const formatted = formatDocument(doc.text, { indentSize: tabSize, insertSpaces });
    if (formatted === doc.text) return [];
    const lines = splitLines(doc.text);
    const lastLine = Math.max(0, lines.length - 1);
    const lastChar = (lines[lastLine] || '').length;
    return [
      {
        range: {
          start: { line: 0, character: 0 },
          end: { line: lastLine, character: lastChar },
        },
        newText: formatted,
      },
    ];
  }

  _onFoldingRange(params) {
    const doc = this._getDoc(params);
    if (!doc) return [];
    return doc.parsed.foldingRanges;
  }

  _onSemanticTokensFull(params) {
    const doc = this._getDoc(params);
    if (!doc) return { data: [] };
    return { data: computeSemanticTokens(doc.parsed) };
  }

  _onInlayHint(params) {
    const doc = this._getDoc(params);
    if (!doc || !this._settings.inlayHints.enable) return [];
    const imported = this._getImportedSymbols(doc);
    return computeInlayHints(doc.parsed, imported, params.range || null);
  }
}

module.exports = {
  SERVER_VERSION,
  SubLanguageServer,
  applyContentChanges,
  uriToFsPath,
  fsPathToUri,
};
