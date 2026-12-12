'use strict';

const fs = require('fs');
const path = require('path');
const { execFile } = require('child_process');
const vscode = require('vscode');
const { NATIVE_CROSS_TARGETS, TRANSPILE_TARGETS } = require('./lib/languageData');
const { SEMANTIC_TOKEN_TYPES, SEMANTIC_TOKEN_MODIFIERS } = require('./lib/parser');
const { findToolBinary } = require('./lib/diagnostics');
const { LspClientConnection } = require('./lib/lspProtocol');

const SUB_SELECTOR = [{ language: 'sub', scheme: 'file' }, { language: 'sub', scheme: 'untitled' }];

function toLspPos(pos) {
  return { line: pos.line, character: pos.character };
}

function toLspRange(range) {
  return { start: toLspPos(range.start), end: toLspPos(range.end) };
}

function fromLspPos(pos) {
  return new vscode.Position(Math.max(0, pos.line || 0), Math.max(0, pos.character || 0));
}

function fromLspRange(range) {
  return new vscode.Range(fromLspPos(range.start), fromLspPos(range.end));
}

function fromLspSeverity(sev) {
  switch (sev) {
    case 1: return vscode.DiagnosticSeverity.Error;
    case 2: return vscode.DiagnosticSeverity.Warning;
    case 3: return vscode.DiagnosticSeverity.Information;
    case 4: return vscode.DiagnosticSeverity.Hint;
    default: return vscode.DiagnosticSeverity.Error;
  }
}

function fromLspSymbolKind(kind) {
  switch (kind) {
    case 1: return vscode.SymbolKind.File;
    case 2: return vscode.SymbolKind.Module;
    case 3: return vscode.SymbolKind.Namespace;
    case 5: return vscode.SymbolKind.Class;
    case 6: return vscode.SymbolKind.Method;
    case 7: return vscode.SymbolKind.Property;
    case 8: return vscode.SymbolKind.Field;
    case 9: return vscode.SymbolKind.Constructor;
    case 12: return vscode.SymbolKind.Function;
    case 13: return vscode.SymbolKind.Variable;
    case 14: return vscode.SymbolKind.Constant;
    default: return vscode.SymbolKind.Variable;
  }
}

function fromLspCompletionKind(kind) {
  switch (kind) {
    case 2: return vscode.CompletionItemKind.Method;
    case 3: return vscode.CompletionItemKind.Function;
    case 5: return vscode.CompletionItemKind.Field;
    case 6: return vscode.CompletionItemKind.Variable;
    case 7: return vscode.CompletionItemKind.Class;
    case 9: return vscode.CompletionItemKind.Module;
    case 10: return vscode.CompletionItemKind.Property;
    case 14: return vscode.CompletionItemKind.Keyword;
    case 15: return vscode.CompletionItemKind.Snippet;
    case 17: return vscode.CompletionItemKind.File;
    case 21: return vscode.CompletionItemKind.Constant;
    case 25: return vscode.CompletionItemKind.TypeParameter;
    default: return vscode.CompletionItemKind.Text;
  }
}

function fromLspDocumentSymbol(sym) {
  const ds = new vscode.DocumentSymbol(
    sym.name,
    sym.detail || '',
    fromLspSymbolKind(sym.kind),
    fromLspRange(sym.range),
    fromLspRange(sym.selectionRange)
  );
  if (Array.isArray(sym.children) && sym.children.length > 0) {
    ds.children = sym.children.map(fromLspDocumentSymbol);
  }
  return ds;
}

function fromLspWorkspaceEdit(lspEdit) {
  const edit = new vscode.WorkspaceEdit();
  if (lspEdit && lspEdit.changes) {
    for (const [uriStr, edits] of Object.entries(lspEdit.changes)) {
      const uri = vscode.Uri.parse(uriStr);
      for (const te of edits) {
        edit.replace(uri, fromLspRange(te.range), te.newText);
      }
    }
  }
  return edit;
}

function getWorkspaceRoots() {
  return (vscode.workspace.workspaceFolders || []).map((f) => f.uri.fsPath);
}

function getSubSettings() {
  const cfg = vscode.workspace.getConfiguration('sub');
  return {
    subPath: cfg.get('subPath', ''),
    subcPath: cfg.get('subcPath', ''),
    subiPath: cfg.get('subiPath', ''),
    lsp: {
      enable: cfg.get('lsp.enable', true),
      path: cfg.get('lsp.path', ''),
    },
    diagnostics: {
      enable: cfg.get('diagnostics.enable', true),
      runOnType: cfg.get('diagnostics.runOnType', true),
    },
    format: {
      indentSize: cfg.get('format.indentSize', 4),
    },
    inlayHints: {
      enable: cfg.get('inlayHints.enable', true),
    },
    transpile: {
      openOutput: cfg.get('transpile.openOutput', true),
    },
  };
}

function shellQuote(arg) {
  if (process.platform === 'win32') {
    return `"${String(arg).replace(/"/g, '\\"')}"`;
  }
  return `'${String(arg).replace(/'/g, "'\\''")}'`;
}

let activeClient = null;

/**
 * VS Code extension entry point.
 */
async function activate(context) {
  const output = vscode.window.createOutputChannel('SUB Language Server');
  const diagnosticsCollection = vscode.languages.createDiagnosticCollection('sub');
  const statusBar = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Right, 95);
  statusBar.command = 'sub.restartLsp';
  statusBar.tooltip = 'SUB Language Server (click to restart)';
  statusBar.text = '$(sync~spin) SUB LSP';
  statusBar.show();

  context.subscriptions.push(output, diagnosticsCollection, statusBar);

  let client = null;
  let restartCount = 0;
  let isStopping = false;

  const getServerLaunchSpec = () => {
    const settings = getSubSettings();
    const customLsp = (settings.lsp.path || '').trim();
    if (customLsp && fs.existsSync(customLsp)) {
      return { command: customLsp, args: ['--stdio'], env: process.env };
    }
    const serverScript = context.asAbsolutePath(path.join('server', 'sub-lsp.js'));
    // In VS Code's Extension Host, process.execPath is Electron/Code which supports
    // ELECTRON_RUN_AS_NODE=1, guaranteeing Node execution even without `node` on PATH.
    const env = { ...process.env, ELECTRON_RUN_AS_NODE: '1' };
    return {
      command: process.execPath,
      args: [serverScript, '--stdio'],
      env,
    };
  };

  const syncOpenSubDocuments = () => {
    if (!client || !client.isRunning()) return;
    for (const doc of vscode.workspace.textDocuments) {
      if (doc.languageId === 'sub') {
        client.sendNotification('textDocument/didOpen', {
          textDocument: {
            uri: doc.uri.toString(),
            languageId: 'sub',
            version: doc.version,
            text: doc.getText(),
          },
        });
      }
    }
  };

  const updateStatusVersion = () => {
    const settings = getSubSettings();
    const subBin = findToolBinary('sub', settings.subPath, getWorkspaceRoots());
    if (!subBin) {
      statusBar.text = client && client.isRunning() ? '$(check) SUB LSP' : '$(warning) SUB';
      statusBar.tooltip = 'SUB Language Server (install `sub` for compiler diagnostics)';
      return;
    }
    execFile(subBin, ['--version'], { timeout: 3000, windowsHide: true }, (err, stdout) => {
      const ver = !err && stdout ? stdout.trim().replace(/^sub\s+/i, 'v') : '';
      statusBar.text = client && client.isRunning()
        ? `$(check) SUB ${ver}`.trim()
        : `$(warning) SUB ${ver}`.trim();
      statusBar.tooltip = `SUB Language Server (${subBin}) — click to restart`;
    });
  };

  const startLanguageServer = async () => {
    const settings = getSubSettings();
    if (!settings.lsp.enable) {
      statusBar.text = '$(circle-slash) SUB LSP (off)';
      return;
    }
    if (client) {
      isStopping = true;
      await client.stop();
      isStopping = false;
      client = null;
      activeClient = null;
    }

    const spec = getServerLaunchSpec();
    const roots = getWorkspaceRoots();
    const conn = new LspClientConnection(spec.command, spec.args, {
      cwd: roots[0] || undefined,
      env: spec.env,
    });

    conn.onNotification('textDocument/publishDiagnostics', (params) => {
      if (!params || !params.uri) return;
      const uri = vscode.Uri.parse(params.uri);
      const list = (params.diagnostics || []).map((d) => {
        const diag = new vscode.Diagnostic(fromLspRange(d.range), d.message, fromLspSeverity(d.severity));
        diag.source = d.source || 'sub';
        if (d.code !== undefined) diag.code = d.code;
        if (Array.isArray(d.tags)) {
          diag.tags = d.tags.map((t) => (t === 2 ? vscode.DiagnosticTag.Deprecated : vscode.DiagnosticTag.Unnecessary));
        }
        return diag;
      });
      diagnosticsCollection.set(uri, list);
    });

    conn.onNotification('window/logMessage', (params) => {
      if (params && params.message) {
        output.appendLine(params.message);
      }
    });

    conn.onNotification('window/showMessage', (params) => {
      if (!params || !params.message) return;
      if (params.type === 1) vscode.window.showErrorMessage(params.message);
      else if (params.type === 2) vscode.window.showWarningMessage(params.message);
      else vscode.window.showInformationMessage(params.message);
    });

    conn.on('stderr', (text) => {
      output.append(text);
    });

    conn.on('error', (err) => {
      output.appendLine(`[sub-lsp error] ${err.message}`);
    });

    conn.on('exit', (code) => {
      if (isStopping) return;
      output.appendLine(`[sub-lsp] exited unexpectedly with code ${code}`);
      statusBar.text = '$(error) SUB LSP';
      if (restartCount < 3) {
        restartCount++;
        output.appendLine(`[sub-lsp] restarting (${restartCount}/3)...`);
        setTimeout(() => { startLanguageServer(); }, 800);
      }
    });

    conn.start();
    client = conn;
    activeClient = conn;

    try {
      const initResult = await conn.sendRequest('initialize', {
        processId: process.pid,
        clientInfo: { name: 'vscode-sub-language-support', version: '1.3.0' },
        rootUri: roots[0] ? vscode.Uri.file(roots[0]).toString() : null,
        workspaceFolders: (vscode.workspace.workspaceFolders || []).map((f) => ({
          uri: f.uri.toString(),
          name: f.name,
        })),
        initializationOptions: { sub: settings },
        capabilities: {
          textDocument: {
            completion: { completionItem: { snippetSupport: false } },
            hover: { contentFormat: ['markdown', 'plaintext'] },
            documentSymbol: { hierarchicalDocumentSymbolSupport: true },
            rename: { prepareSupport: true },
          },
        },
      });
      conn.sendNotification('initialized', {});
      restartCount = 0;
      const srvVer = initResult && initResult.serverInfo ? initResult.serverInfo.version : '';
      output.appendLine(`[sub-lsp] connected (v${srvVer})`);
      syncOpenSubDocuments();
      updateStatusVersion();
    } catch (err) {
      output.appendLine(`[sub-lsp] failed to initialize: ${err.message}`);
      statusBar.text = '$(error) SUB LSP';
    }
  };

  await startLanguageServer();

  // Document lifecycle sync with LSP server
  context.subscriptions.push(
    vscode.workspace.onDidOpenTextDocument((doc) => {
      if (doc.languageId !== 'sub' || !client || !client.isRunning()) return;
      client.sendNotification('textDocument/didOpen', {
        textDocument: {
          uri: doc.uri.toString(),
          languageId: 'sub',
          version: doc.version,
          text: doc.getText(),
        },
      });
    }),
    vscode.workspace.onDidChangeTextDocument((event) => {
      if (event.document.languageId !== 'sub' || !client || !client.isRunning()) return;
      if (event.contentChanges.length === 0) return;
      client.sendNotification('textDocument/didChange', {
        textDocument: {
          uri: event.document.uri.toString(),
          version: event.document.version,
        },
        contentChanges: event.contentChanges.map((ch) => ({
          range: toLspRange(ch.range),
          rangeLength: ch.rangeLength,
          text: ch.text,
        })),
      });
    }),
    vscode.workspace.onDidSaveTextDocument((doc) => {
      if (doc.languageId !== 'sub' || !client || !client.isRunning()) return;
      client.sendNotification('textDocument/didSave', {
        textDocument: { uri: doc.uri.toString() },
        text: doc.getText(),
      });
    }),
    vscode.workspace.onDidCloseTextDocument((doc) => {
      if (doc.languageId !== 'sub') return;
      diagnosticsCollection.delete(doc.uri);
      if (client && client.isRunning()) {
        client.sendNotification('textDocument/didClose', {
          textDocument: { uri: doc.uri.toString() },
        });
      }
    }),
    vscode.workspace.onDidChangeConfiguration((event) => {
      if (!event.affectsConfiguration('sub')) return;
      if (event.affectsConfiguration('sub.lsp.enable') || event.affectsConfiguration('sub.lsp.path')) {
        startLanguageServer();
        return;
      }
      if (client && client.isRunning()) {
        client.sendNotification('workspace/didChangeConfiguration', {
          settings: { sub: getSubSettings() },
        });
      }
      updateStatusVersion();
    })
  );

  const safeRequest = async (method, params) => {
    if (!client || !client.isRunning()) return null;
    try {
      return await client.sendRequest(method, params);
    } catch (_) {
      return null;
    }
  };

  // ── LSP-backed VS Code language providers ──

  const semanticLegend = new vscode.SemanticTokensLegend(
    SEMANTIC_TOKEN_TYPES,
    SEMANTIC_TOKEN_MODIFIERS
  );

  context.subscriptions.push(
    vscode.languages.registerCompletionItemProvider(
      SUB_SELECTOR,
      {
        async provideCompletionItems(document, position) {
          const res = await safeRequest('textDocument/completion', {
            textDocument: { uri: document.uri.toString() },
            position: toLspPos(position),
          });
          const list = Array.isArray(res) ? res : (res && res.items) || [];
          return list.map((item) => {
            const ci = new vscode.CompletionItem(item.label, fromLspCompletionKind(item.kind));
            if (item.detail) ci.detail = item.detail;
            if (item.sortText) ci.sortText = item.sortText;
            if (item.documentation) {
              const md = typeof item.documentation === 'string'
                ? item.documentation
                : item.documentation.value;
              ci.documentation = new vscode.MarkdownString(md);
            }
            if (Array.isArray(item.tags) && item.tags.includes(1)) {
              ci.tags = [vscode.CompletionItemTag.Deprecated];
            }
            return ci;
          });
        },
      },
      '.', '"', "'", ':', '/'
    ),

    vscode.languages.registerHoverProvider(SUB_SELECTOR, {
      async provideHover(document, position) {
        const res = await safeRequest('textDocument/hover', {
          textDocument: { uri: document.uri.toString() },
          position: toLspPos(position),
        });
        if (!res || !res.contents) return null;
        const val = typeof res.contents === 'string' ? res.contents : res.contents.value;
        const md = new vscode.MarkdownString(val);
        return new vscode.Hover(md, res.range ? fromLspRange(res.range) : undefined);
      },
    }),

    vscode.languages.registerSignatureHelpProvider(
      SUB_SELECTOR,
      {
        async provideSignatureHelp(document, position) {
          const res = await safeRequest('textDocument/signatureHelp', {
            textDocument: { uri: document.uri.toString() },
            position: toLspPos(position),
          });
          if (!res || !Array.isArray(res.signatures) || res.signatures.length === 0) return null;
          const help = new vscode.SignatureHelp();
          help.activeSignature = res.activeSignature || 0;
          help.activeParameter = res.activeParameter || 0;
          help.signatures = res.signatures.map((s) => {
            const doc = s.documentation
              ? new vscode.MarkdownString(typeof s.documentation === 'string' ? s.documentation : s.documentation.value)
              : undefined;
            const info = new vscode.SignatureInformation(s.label, doc);
            info.parameters = (s.parameters || []).map((p) => new vscode.ParameterInformation(p.label));
            return info;
          });
          return help;
        },
      },
      '(', ','
    ),

    vscode.languages.registerDefinitionProvider(SUB_SELECTOR, {
      async provideDefinition(document, position) {
        const res = await safeRequest('textDocument/definition', {
          textDocument: { uri: document.uri.toString() },
          position: toLspPos(position),
        });
        if (!res) return null;
        const locs = Array.isArray(res) ? res : [res];
        return locs.map((l) => new vscode.Location(vscode.Uri.parse(l.uri), fromLspRange(l.range)));
      },
    }),

    vscode.languages.registerReferenceProvider(SUB_SELECTOR, {
      async provideReferences(document, position, ctx) {
        const res = await safeRequest('textDocument/references', {
          textDocument: { uri: document.uri.toString() },
          position: toLspPos(position),
          context: { includeDeclaration: ctx.includeDeclaration },
        });
        return (res || []).map((l) => new vscode.Location(vscode.Uri.parse(l.uri), fromLspRange(l.range)));
      },
    }),

    vscode.languages.registerDocumentHighlightProvider(SUB_SELECTOR, {
      async provideDocumentHighlights(document, position) {
        const res = await safeRequest('textDocument/documentHighlight', {
          textDocument: { uri: document.uri.toString() },
          position: toLspPos(position),
        });
        return (res || []).map((h) => new vscode.DocumentHighlight(
          fromLspRange(h.range),
          h.kind === 3 ? vscode.DocumentHighlightKind.Write : vscode.DocumentHighlightKind.Read
        ));
      },
    }),

    vscode.languages.registerDocumentSymbolProvider(SUB_SELECTOR, {
      async provideDocumentSymbols(document) {
        const res = await safeRequest('textDocument/documentSymbol', {
          textDocument: { uri: document.uri.toString() },
        });
        return (res || []).map(fromLspDocumentSymbol);
      },
    }),

    vscode.languages.registerWorkspaceSymbolProvider({
      async provideWorkspaceSymbols(query) {
        const res = await safeRequest('workspace/symbol', { query });
        return (res || []).map((s) => new vscode.SymbolInformation(
          s.name,
          fromLspSymbolKind(s.kind),
          s.containerName || '',
          new vscode.Location(vscode.Uri.parse(s.location.uri), fromLspRange(s.location.range))
        ));
      },
    }),

    vscode.languages.registerRenameProvider(SUB_SELECTOR, {
      async prepareRename(document, position) {
        if (!client || !client.isRunning()) return null;
        const res = await client.sendRequest('textDocument/prepareRename', {
          textDocument: { uri: document.uri.toString() },
          position: toLspPos(position),
        });
        if (!res) return null;
        return { range: fromLspRange(res.range), placeholder: res.placeholder };
      },
      async provideRenameEdits(document, position, newName) {
        if (!client || !client.isRunning()) return null;
        const res = await client.sendRequest('textDocument/rename', {
          textDocument: { uri: document.uri.toString() },
          position: toLspPos(position),
          newName,
        });
        return res ? fromLspWorkspaceEdit(res) : null;
      },
    }),

    vscode.languages.registerCodeActionsProvider(
      SUB_SELECTOR,
      {
        async provideCodeActions(document, range, ctx) {
          const res = await safeRequest('textDocument/codeAction', {
            textDocument: { uri: document.uri.toString() },
            range: toLspRange(range),
            context: {
              diagnostics: ctx.diagnostics.map((d) => ({
                range: toLspRange(d.range),
                message: d.message,
                code: d.code,
                source: d.source,
                severity: d.severity === vscode.DiagnosticSeverity.Error ? 1 : 2,
              })),
            },
          });
          return (res || []).map((a) => {
            const kind = a.kind === 'source.fixAll'
              ? vscode.CodeActionKind.SourceFixAll
              : vscode.CodeActionKind.QuickFix;
            const action = new vscode.CodeAction(a.title, kind);
            action.isPreferred = Boolean(a.isPreferred);
            if (a.edit) action.edit = fromLspWorkspaceEdit(a.edit);
            return action;
          });
        },
      },
      { providedCodeActionKinds: [vscode.CodeActionKind.QuickFix, vscode.CodeActionKind.SourceFixAll] }
    ),

    vscode.languages.registerDocumentFormattingEditProvider(SUB_SELECTOR, {
      async provideDocumentFormattingEdits(document, options) {
        const res = await safeRequest('textDocument/formatting', {
          textDocument: { uri: document.uri.toString() },
          options: { tabSize: options.tabSize, insertSpaces: options.insertSpaces },
        });
        return (res || []).map((e) => vscode.TextEdit.replace(fromLspRange(e.range), e.newText));
      },
    }),

    vscode.languages.registerFoldingRangeProvider(SUB_SELECTOR, {
      async provideFoldingRanges(document) {
        const res = await safeRequest('textDocument/foldingRange', {
          textDocument: { uri: document.uri.toString() },
        });
        return (res || []).map((r) => new vscode.FoldingRange(
          r.startLine,
          r.endLine,
          r.kind === 'comment'
            ? vscode.FoldingRangeKind.Comment
            : r.kind === 'region'
              ? vscode.FoldingRangeKind.Region
              : undefined
        ));
      },
    }),

    vscode.languages.registerDocumentSemanticTokensProvider(
      SUB_SELECTOR,
      {
        async provideDocumentSemanticTokens(document) {
          const res = await safeRequest('textDocument/semanticTokens/full', {
            textDocument: { uri: document.uri.toString() },
          });
          if (!res || !Array.isArray(res.data)) return null;
          return new vscode.SemanticTokens(new Uint32Array(res.data));
        },
      },
      semanticLegend
    ),

    vscode.languages.registerInlayHintsProvider(SUB_SELECTOR, {
      async provideInlayHints(document, range) {
        const res = await safeRequest('textDocument/inlayHint', {
          textDocument: { uri: document.uri.toString() },
          range: toLspRange(range),
        });
        return (res || []).map((h) => {
          const hint = new vscode.InlayHint(
            fromLspPos(h.position),
            h.label,
            h.kind === 2 ? vscode.InlayHintKind.Parameter : vscode.InlayHintKind.Type
          );
          hint.paddingRight = Boolean(h.paddingRight);
          return hint;
        });
      },
    })
  );

  // ── Helper to run commands in an integrated terminal ──
  const getOrCreateTerminal = () => {
    const existing = vscode.window.terminals.find((t) => t.name === 'SUB');
    if (existing) return existing;
    return vscode.window.createTerminal('SUB');
  };

  const getActiveSubFile = async () => {
    const editor = vscode.window.activeTextEditor;
    if (!editor || editor.document.languageId !== 'sub') {
      vscode.window.showWarningMessage('Open a SUB (.sb) file first.');
      return null;
    }
    if (editor.document.isDirty) {
      await editor.document.save();
    }
    return editor.document.uri.fsPath;
  };

  // ── Commands ──
  context.subscriptions.push(
    vscode.commands.registerCommand('sub.runFile', async () => {
      const filePath = await getActiveSubFile();
      if (!filePath) return;
      const subi = findToolBinary('subi', getSubSettings().subiPath, getWorkspaceRoots());
      if (!subi) {
        vscode.window.showErrorMessage('Could not find `subi`. Set `sub.subiPath` or add SUB to PATH.');
        return;
      }
      const term = getOrCreateTerminal();
      term.show(true);
      term.sendText(`${shellQuote(subi)} ${shellQuote(filePath)}`);
    }),

    vscode.commands.registerCommand('sub.compileNative', async () => {
      const filePath = await getActiveSubFile();
      if (!filePath) return;
      const subc = findToolBinary('subc', getSubSettings().subcPath, getWorkspaceRoots());
      if (!subc) {
        vscode.window.showErrorMessage('Could not find `subc`. Set `sub.subcPath` or add SUB to PATH.');
        return;
      }
      const outPath = filePath.replace(/\.(sb|sub)$/i, '');
      const term = getOrCreateTerminal();
      term.show(true);
      term.sendText(`${shellQuote(subc)} ${shellQuote(filePath)} -o ${shellQuote(outPath)}`);
    }),

    vscode.commands.registerCommand('sub.compileCrossTarget', async () => {
      const filePath = await getActiveSubFile();
      if (!filePath) return;
      const pick = await vscode.window.showQuickPick(NATIVE_CROSS_TARGETS, {
        placeHolder: 'Select native cross-compilation target (zero GCC/MinGW/NDK required)',
      });
      if (!pick) return;
      const subc = findToolBinary('subc', getSubSettings().subcPath, getWorkspaceRoots());
      if (!subc) {
        vscode.window.showErrorMessage('Could not find `subc`. Set `sub.subcPath` or add SUB to PATH.');
        return;
      }
      const suffix = pick.label.includes('windows') ? '.exe' : '';
      const outPath = `${filePath.replace(/\.(sb|sub)$/i, '')}_${pick.label}${suffix}`;
      const term = getOrCreateTerminal();
      term.show(true);
      term.sendText(`${shellQuote(subc)} ${shellQuote(filePath)} --target ${pick.label} -o ${shellQuote(outPath)}`);
    }),

    vscode.commands.registerCommand('sub.transpile', async () => {
      const filePath = await getActiveSubFile();
      if (!filePath) return;
      const pick = await vscode.window.showQuickPick(TRANSPILE_TARGETS, {
        placeHolder: 'Select target language or platform to transpile to',
      });
      if (!pick) return;
      const settings = getSubSettings();
      const subBin = findToolBinary('sub', settings.subPath, getWorkspaceRoots());
      if (!subBin) {
        vscode.window.showErrorMessage('Could not find `sub`. Set `sub.subPath` or add SUB to PATH.');
        return;
      }
      const cwd = path.dirname(filePath);
      const outFile = filePath.replace(/\.(sb|sub)$/i, '') + pick.extension;
      execFile(subBin, [filePath, pick.label, outFile], { cwd, windowsHide: true }, async (err, stdout, stderr) => {
        if (err) {
          output.appendLine(stderr || err.message);
          output.show(true);
          vscode.window.showErrorMessage(`SUB transpile failed: ${stderr || err.message}`);
          return;
        }
        output.appendLine(stdout || `Transpiled to ${outFile}`);
        if (settings.transpile.openOutput && fs.existsSync(outFile)) {
          const doc = await vscode.workspace.openTextDocument(outFile);
          await vscode.window.showTextDocument(doc, { viewColumn: vscode.ViewColumn.Beside, preview: true });
        } else {
          vscode.window.showInformationMessage(`Transpiled to ${path.basename(outFile)}`);
        }
      });
    }),

    vscode.commands.registerCommand('sub.openRepl', () => {
      const subi = findToolBinary('subi', getSubSettings().subiPath, getWorkspaceRoots());
      if (!subi) {
        vscode.window.showErrorMessage('Could not find `subi`. Set `sub.subiPath` or add SUB to PATH.');
        return;
      }
      const term = vscode.window.createTerminal('SUB REPL');
      term.show(true);
      term.sendText(shellQuote(subi));
    }),

    vscode.commands.registerCommand('sub.listPackages', () => {
      const subBin = findToolBinary('sub', getSubSettings().subPath, getWorkspaceRoots());
      if (!subBin) {
        vscode.window.showErrorMessage('Could not find `sub`. Set `sub.subPath` or add SUB to PATH.');
        return;
      }
      execFile(subBin, ['packages'], { cwd: getWorkspaceRoots()[0], windowsHide: true }, (err, stdout, stderr) => {
        output.show(true);
        output.appendLine(stdout || stderr || (err ? err.message : 'No packages installed.'));
      });
    }),

    vscode.commands.registerCommand('sub.checkFile', async () => {
      const editor = vscode.window.activeTextEditor;
      if (!editor || editor.document.languageId !== 'sub') {
        vscode.window.showWarningMessage('Open a SUB (.sb) file to check diagnostics.');
        return;
      }
      const res = await safeRequest('sub/checkFile', { uri: editor.document.uri.toString() });
      const count = res ? res.count : 0;
      if (count === 0) {
        vscode.window.showInformationMessage('SUB Check: No issues found.');
      } else {
        vscode.window.showWarningMessage(`SUB Check: Found ${count} issue(s).`);
      }
    }),

    vscode.commands.registerCommand('sub.restartLsp', async () => {
      output.appendLine('[sub-lsp] manual restart requested');
      restartCount = 0;
      await startLanguageServer();
      vscode.window.showInformationMessage('SUB Language Server restarted.');
    })
  );

  // ── Task Provider (`type: "sub"`) ──
  context.subscriptions.push(
    vscode.tasks.registerTaskProvider('sub', {
      provideTasks() {
        return [];
      },
      resolveTask(task) {
        const def = task.definition;
        if (!def || def.type !== 'sub' || !def.file) return undefined;
        const settings = getSubSettings();
        const roots = getWorkspaceRoots();
        let bin = '';
        let args = [];
        if (def.command === 'run') {
          bin = findToolBinary('subi', settings.subiPath, roots) || 'subi';
          args = [def.file];
        } else if (def.command === 'compile') {
          bin = findToolBinary('subc', settings.subcPath, roots) || 'subc';
          args = [def.file];
          if (def.target) args.push('--target', def.target);
          if (def.output) args.push('-o', def.output);
        } else {
          bin = findToolBinary('sub', settings.subPath, roots) || 'sub';
          args = [def.file, def.target || 'linux'];
          if (def.output) args.push(def.output);
        }
        return new vscode.Task(
          def,
          task.scope || vscode.TaskScope.Workspace,
          task.name || `SUB ${def.command}`,
          'sub',
          new vscode.ProcessExecution(bin, args)
        );
      },
    })
  );
}

async function deactivate() {
  if (activeClient) {
    await activeClient.stop();
    activeClient = null;
  }
}

module.exports = { activate, deactivate };
