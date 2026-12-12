'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { execFileSync } = require('node:child_process');
const { pathToFileURL } = require('node:url');

const EXT_DIR = path.resolve(__dirname, '..');
const REPO_ROOT = path.resolve(EXT_DIR, '..');
const SERVER_PATH = path.join(EXT_DIR, 'server', 'sub-lsp.js');

const {
  KEYWORDS,
  KEYWORD_MAP,
  DEPRECATED_KEYWORDS,
  BUILTINS,
  BUILTIN_MAP,
  STDLIB_MODULES,
  STDLIB_MAP,
  POLYGLOT_PREFIXES,
  NATIVE_CROSS_TARGETS,
  TRANSPILE_TARGETS,
} = require('../lib/languageData');

const {
  SEMANTIC_TOKEN_TYPES,
  SEMANTIC_TOKEN_MODIFIERS,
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
} = require('../lib/parser');

const {
  LSP_SEVERITY,
  LSP_DIAGNOSTIC_TAG,
  findToolBinary,
  parseCompilerDiagnostics,
  analyzeStaticDiagnostics,
  runDiagnostics,
  buildQuickFixes,
} = require('../lib/diagnostics');

const { LspClientConnection } = require('../lib/lspProtocol');
const { applyContentChanges, SERVER_VERSION } = require('../lib/lspServer');

// ============================================================================
// 1. Language Metadata & Manifest Parity
// ============================================================================

test('languageData keywords match src/core/lexer.c + 5 contextual parser keywords', () => {
  const lexerPath = path.join(REPO_ROOT, 'src', 'core', 'lexer.c');
  assert.ok(fs.existsSync(lexerPath), 'src/core/lexer.c must exist');
  const lexerSrc = fs.readFileSync(lexerPath, 'utf8');
  const tableMatch = lexerSrc.match(/kw_table\s*\[\s*\]\s*=\s*\{([\s\S]*?)\};/);
  assert.ok(tableMatch, 'Could not locate kw_table in src/core/lexer.c');

  const lexerKeywords = new Set();
  for (const m of tableMatch[1].matchAll(/\{\s*"([a-z_]+)"\s*,/g)) {
    lexerKeywords.add(m[1]);
  }
  for (const ctx of ['switch', 'match', 'case', 'default', 'in']) {
    lexerKeywords.add(ctx);
  }

  const dataKeywords = new Set(KEYWORDS.map((k) => k.name));
  const missingFromData = [...lexerKeywords].filter((k) => !dataKeywords.has(k));
  const extraInData = [...dataKeywords].filter((k) => !lexerKeywords.has(k));

  assert.deepEqual(missingFromData, [], `Missing lexer keywords in languageData.js: ${missingFromData.join(', ')}`);
  assert.deepEqual(extraInData, [], `Extra unknown keywords in languageData.js: ${extraInData.join(', ')}`);
  assert.equal(KEYWORDS.length, 59);
  assert.equal(KEYWORD_MAP.size, 59);
});

test('languageData stdlib modules match every stdlib/*.sb file in repository', () => {
  const stdlibDir = path.join(REPO_ROOT, 'stdlib');
  const onDisk = fs.readdirSync(stdlibDir)
    .filter((f) => f.endsWith('.sb'))
    .map((f) => f.slice(0, -3))
    .sort();

  const listed = STDLIB_MODULES.map((m) => m.name).sort();
  assert.deepEqual(listed, onDisk, 'STDLIB_MODULES must match stdlib/*.sb files');
  assert.equal(STDLIB_MAP.size, onDisk.length);
  assert.equal(POLYGLOT_PREFIXES.length, 4);
  assert.ok(NATIVE_CROSS_TARGETS.length >= 11);
  assert.ok(TRANSPILE_TARGETS.length >= 16);
});

test('languageData includes core, OS, JSON, crypto, HTTPS, DB, and FFI builtins', () => {
  assert.ok(BUILTINS.length >= 110, `Expected >= 110 builtins, got ${BUILTINS.length}`);
  for (const required of [
    'println', 'read_file', 'write_bytes', 'cwd', 'exec_argv',
    'json_parse', 'json_valid', 'sha256', 'sha256_file',
    'https_download', 'tls_listen', 'db_open', 'db_query', 'ffi_open', 'foreign_bind',
  ]) {
    assert.ok(BUILTIN_MAP.has(required), `Missing builtin: ${required}`);
  }
  assert.deepEqual(Object.keys(DEPRECATED_KEYWORDS).sort(), ['def', 'function', 'nil', 'var']);
});

test('extension manifest, syntax checks, and CLI flags are valid', () => {
  const pkg = JSON.parse(fs.readFileSync(path.join(EXT_DIR, 'package.json'), 'utf8'));
  assert.equal(pkg.version, SERVER_VERSION);
  assert.equal(pkg.main, './extension.js');
  assert.equal(pkg.bin['sub-lsp'], './server/sub-lsp.js');
  assert.ok(fs.existsSync(path.join(EXT_DIR, pkg.main)));
  assert.ok(fs.existsSync(path.join(EXT_DIR, pkg.bin['sub-lsp'])));

  // Syntax-check extension.js and server/sub-lsp.js with Node
  execFileSync(process.execPath, ['--check', path.join(EXT_DIR, 'extension.js')]);
  execFileSync(process.execPath, ['--check', SERVER_PATH]);

  // Verify standalone sub-lsp --version and --help
  const verOut = execFileSync(process.execPath, [SERVER_PATH, '--version'], { encoding: 'utf8' });
  assert.match(verOut, new RegExp(`sub-lsp\\s+${SERVER_VERSION.replace(/\./g, '\\.')}`));
  const helpOut = execFileSync(process.execPath, [SERVER_PATH, '--help'], { encoding: 'utf8' });
  assert.match(helpOut, /--stdio/);
});

// ============================================================================
// 2. Parser, Symbols, Call Context, Imports, Semantic Tokens, Inlay Hints, Formatter
// ============================================================================

test('parseDocument extracts classes, methods, properties, functions, params, doc-comments, imports, and folding', () => {
  const src = [
    'import "math"',
    'import "./helper.sb" as helper',
    '',
    '# Compute the sum of two integers',
    'fn add(a: int, b: int): int {',
    '    let result = a + b',
    '    return result',
    '}',
    '',
    'class Counter {',
    '    fn init(start: int) {',
    '        this.value = start',
    '    }',
    '    fn inc(step: int): int {',
    '        this.value = this.value + step',
    '        return this.value',
    '    }',
    '}',
    '',
    'const MAX_COUNT = 100',
  ].join('\n');

  const doc = parseDocument(src, path.join(REPO_ROOT, 'demo.sb'));
  assert.equal(doc.imports.length, 2);
  assert.equal(doc.imports[0].module, 'math');
  assert.equal(doc.imports[1].alias, 'helper');

  const addFn = doc.topLevelSymbols.find((s) => s.name === 'add');
  assert.ok(addFn);
  assert.equal(addFn.kind, 'function');
  assert.equal(addFn.returnType, 'int');
  assert.equal(addFn.doc, 'Compute the sum of two integers');
  assert.deepEqual(addFn.params.map((p) => `${p.name}:${p.type}`), ['a:int', 'b:int']);

  const counterCls = doc.topLevelSymbols.find((s) => s.name === 'Counter');
  assert.ok(counterCls);
  assert.equal(counterCls.kind, 'class');
  assert.ok(counterCls.children.some((c) => c.kind === 'method' && c.name === 'init'));
  assert.ok(counterCls.children.some((c) => c.kind === 'method' && c.name === 'inc'));
  assert.ok(counterCls.children.some((c) => c.kind === 'property' && c.name === 'value'));

  const maxConst = doc.topLevelSymbols.find((s) => s.name === 'MAX_COUNT');
  assert.ok(maxConst);
  assert.equal(maxConst.kind, 'constant');
  assert.equal(maxConst.type, 'int');

  assert.ok(doc.foldingRanges.length >= 3);
});

test('getWordAtPosition, getImportContext, getCallContext, and findReferencesInDoc work accurately', () => {
  const src = [
    'import "sem"',
    'fn greet(name: string, times: int) {',
    '    println(name)',
    '}',
    'greet("a, b", clamp(1, 2, 3))',
  ].join('\n');

  const word = getWordAtPosition(src, 1, 5);
  assert.equal(word.word, 'greet');

  const imp = getImportContext('import "sem', 0, 11);
  assert.ok(imp);
  assert.equal(imp.prefix, 'sem');

  // Inside first argument of greet("a, b", ...) — comma inside quotes must NOT bump parameter index
  const ctx0 = getCallContext(src, 4, 11);
  assert.deepEqual(ctx0, { callee: 'greet', activeParameter: 0 });

  // Inside second argument of greet("a, b", ...)
  const ctx1 = getCallContext(src, 4, 15);
  assert.deepEqual(ctx1, { callee: 'greet', activeParameter: 1 });

  // Inside inner clamp(1, 2, 3) third parameter
  const ctxInner = getCallContext(src, 4, 27);
  assert.deepEqual(ctxInner, { callee: 'clamp', activeParameter: 2 });

  const parsed = parseDocument(src);
  const refs = findReferencesInDoc(parsed, 'greet');
  assert.equal(refs.length, 2);
});

test('resolveImportPath and resolveImportedSymbols resolve stdlib and relative .sb files', () => {
  const mathPath = resolveImportPath('math', path.join(REPO_ROOT, 'main.sb'), [REPO_ROOT]);
  assert.ok(mathPath && mathPath.endsWith(path.join('stdlib', 'math.sb')));

  const parsed = parseDocument('import "semver"\nlet ok = semver_valid("1.2.3")\n', path.join(REPO_ROOT, 'main.sb'));
  const imported = resolveImportedSymbols(parsed, [REPO_ROOT]);
  const sv = imported.find((s) => s.name === 'semver_valid');
  assert.ok(sv, 'Should extract exported semver_valid from stdlib/semver.sb');
  assert.equal(sv.fromModule, 'semver');
  assert.ok(sv.resolvedPath.endsWith(path.join('stdlib', 'semver.sb')));

  const resolved = resolveSymbol(parsed, 'semver_valid', 1, imported);
  assert.equal(resolved.name, 'semver_valid');
});

test('computeSemanticTokens and computeInlayHints produce valid LSP payloads', () => {
  const src = [
    'fn calc(width: int, height: int): int {',
    '    return width * height',
    '}',
    'let area = calc(10, 20)',
  ].join('\n');
  const parsed = parseDocument(src);
  const tokens = computeSemanticTokens(parsed);
  assert.ok(tokens.length > 0 && tokens.length % 5 === 0, 'Semantic token data must be groups of 5 ints');
  assert.ok(SEMANTIC_TOKEN_TYPES.includes('function'));
  assert.ok(SEMANTIC_TOKEN_MODIFIERS.includes('deprecated'));

  const hints = computeInlayHints(parsed, []);
  assert.deepEqual(hints.map((h) => h.label), ['width:', 'height:']);
});

test('formatDocument indents braces cleanly and preserves strings, comments, and #embed blocks', () => {
  const messy = [
    'fn main() {',
    'let msg = "keep { braces } untouched"',
    'if true {',
    'println(msg)',
    '}',
    '#embed css',
    '  .btn { color: red; }',
    '#endembed',
    '}',
  ].join('\n');

  const expected = [
    'fn main() {',
    '    let msg = "keep { braces } untouched"',
    '    if true {',
    '        println(msg)',
    '    }',
    '    #embed css',
    '  .btn { color: red; }',
    '    #endembed',
    '}',
    '',
  ].join('\n');

  assert.equal(formatDocument(messy, { indentSize: 4, insertSpaces: true }), expected);
});

// ============================================================================
// 3. Diagnostics & Live `sub --check` Integration
// ============================================================================

test('parseCompilerDiagnostics parses Lexer, Parse, Semantic, and deprecation messages', () => {
  const src = [
    'var x = 1',
    'let y = (2 + )',
    'let z = unknown_var',
  ].join('\n');
  const stderr = [
    "warning: line 1: 'var' is deprecated (still supported) - use 'let' to declare a variable",
    "[line 2, col 14] Parse error near ')': Expected expression",
    '[line 3] Semantic error: Undefined variable',
  ].join('\n');

  const diags = parseCompilerDiagnostics(stderr, src);
  assert.equal(diags.length, 3);
  assert.equal(diags[0].severity, LSP_SEVERITY.Warning);
  assert.equal(diags[0].code, 'deprecated-var');
  assert.deepEqual(diags[0].tags, [LSP_DIAGNOSTIC_TAG.Deprecated]);
  assert.equal(diags[1].severity, LSP_SEVERITY.Error);
  assert.equal(diags[1].range.start.line, 1);
  assert.equal(diags[1].range.start.character, 13);
  assert.equal(diags[2].severity, LSP_SEVERITY.Error);
  assert.equal(diags[2].range.start.line, 2);
});

test('live sub --check diagnostics: clean file, syntax error, deprecated quick fixes, and zero stray files', async () => {
  const subBin = findToolBinary('sub', '', [REPO_ROOT]);
  assert.ok(subBin, 'Built ./sub binary should be found for live diagnostics test');

  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'sub-ext-diag-'));
  try {
    const helperPath = path.join(tmpDir, 'helper.sb');
    fs.writeFileSync(helperPath, 'fn double_it(n: int): int {\n    return n * 2\n}\n', 'utf8');
    const mainPath = path.join(tmpDir, 'main.sb');

    // 1. Clean valid file importing local helper + stdlib
    const cleanSrc = 'import "./helper.sb"\nimport "math"\nlet v = double_it(21)\nprintln(v)\n';
    const cleanRes = await runDiagnostics(cleanSrc, mainPath, { subPath: subBin, workspaceRoots: [REPO_ROOT] });
    assert.equal(cleanRes.usedCompiler, true);
    assert.equal(cleanRes.diagnostics.length, 0, `Expected 0 diagnostics, got: ${JSON.stringify(cleanRes.diagnostics)}`);

    // Ensure --check wrote ZERO stray .c or output files into tmpDir
    assert.deepEqual(fs.readdirSync(tmpDir), ['helper.sb']);

    // 2. Syntax error detected accurately
    const badSrc = 'fn broken( {\n    let x = 1\n}\n';
    const badRes = await runDiagnostics(badSrc, mainPath, { subPath: subBin, workspaceRoots: [REPO_ROOT] });
    assert.equal(badRes.usedCompiler, true);
    assert.ok(badRes.diagnostics.some((d) => d.severity === LSP_SEVERITY.Error));

    // 3. Deprecated keywords produce Warning diagnostics + Quick Fixes & Fix All
    const depSrc = 'var a = 1\nfunction f() {\n    return nil\n}\n';
    const depRes = await runDiagnostics(depSrc, mainPath, { subPath: subBin, workspaceRoots: [REPO_ROOT] });
    const warnings = depRes.diagnostics.filter((d) => d.severity === LSP_SEVERITY.Warning);
    assert.ok(warnings.length >= 3, `Expected >= 3 deprecation warnings, got ${warnings.length}`);

    const uri = pathToFileURL(mainPath).toString();
    const fixes = buildQuickFixes(uri, depSrc, warnings);
    assert.ok(fixes.some((a) => a.kind === 'quickfix' && a.title.includes("'var'") && a.title.includes("'let'")));
    assert.ok(fixes.some((a) => a.kind === 'source.fixAll' && a.edit.changes[uri].length === 3));
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test('analyzeStaticDiagnostics catches unterminated strings and unmatched braces without compiler', () => {
  const broken = 'fn f() {\n    let s = "unclosed\n';
  const diags = analyzeStaticDiagnostics(broken, { includeStructureChecks: true });
  assert.ok(diags.some((d) => d.code === 'unterminated-string'));
  assert.ok(diags.some((d) => d.code === 'unclosed-delimiter'));
});

test('applyContentChanges handles incremental LSP edits correctly', () => {
  const initial = 'let a = 1\nlet b = 2\n';
  const updated = applyContentChanges(initial, [
    {
      range: { start: { line: 0, character: 4 }, end: { line: 0, character: 5 } },
      text: 'alpha',
    },
  ]);
  assert.equal(updated, 'let alpha = 1\nlet b = 2\n');
});

// ============================================================================
// 4. End-to-End Real Stdio LSP 3.17 Session Test
// ============================================================================

test('sub-lsp full stdio LSP 3.17 session (init, diagnostics, incremental sync, completion, hover, sigHelp, def, refs, rename, codeAction, format, folding, semanticTokens, inlayHints, shutdown)', async () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'sub-lsp-e2e-'));
  const helperPath = path.join(tmpDir, 'helper.sb');
  const mainPath = path.join(tmpDir, 'app.sb');
  fs.writeFileSync(
    helperPath,
    '# Multiplies x by factor\nfn scale_val(x: int, factor: int): int {\n    return x * factor\n}\n',
    'utf8'
  );

  const mainUri = pathToFileURL(mainPath).toString();
  const helperUri = pathToFileURL(helperPath).toString();
  const subBin = findToolBinary('sub', '', [REPO_ROOT]);

  const client = new LspClientConnection(process.execPath, [SERVER_PATH, '--stdio'], {
    cwd: tmpDir,
  });

  const diagWaiters = [];
  client.onNotification('textDocument/publishDiagnostics', (params) => {
    for (let i = diagWaiters.length - 1; i >= 0; i--) {
      if (diagWaiters[i].predicate(params)) {
        const w = diagWaiters.splice(i, 1)[0];
        clearTimeout(w.timer);
        w.resolve(params);
      }
    }
  });

  const waitForDiagnostics = (predicate, timeoutMs = 8000) =>
    new Promise((resolve, reject) => {
      const entry = {
        predicate,
        resolve,
        timer: setTimeout(() => {
          const idx = diagWaiters.indexOf(entry);
          if (idx >= 0) diagWaiters.splice(idx, 1);
          reject(new Error('Timed out waiting for publishDiagnostics'));
        }, timeoutMs),
      };
      diagWaiters.push(entry);
    });

  let exitCode = null;
  const exitPromise = new Promise((resolve) => {
    client.once('exit', (code) => {
      exitCode = code;
      resolve(code);
    });
  });

  try {
    client.start();

    // 1. Initialize & Initialized
    const initRes = await client.sendRequest('initialize', {
      processId: process.pid,
      rootUri: pathToFileURL(tmpDir).toString(),
      workspaceFolders: [
        { uri: pathToFileURL(tmpDir).toString(), name: 'tmp' },
        { uri: pathToFileURL(REPO_ROOT).toString(), name: 'repo' },
      ],
      initializationOptions: {
        sub: {
          subPath: subBin || '',
          diagnostics: { enable: true, runOnType: true, debounceMs: 20 },
          inlayHints: { enable: true },
        },
      },
      capabilities: {},
    });
    assert.equal(initRes.serverInfo.name, 'sub-lsp');
    assert.equal(initRes.serverInfo.version, SERVER_VERSION);
    assert.equal(initRes.capabilities.textDocumentSync.change, 2);
    assert.equal(initRes.capabilities.hoverProvider, true);
    assert.equal(initRes.capabilities.definitionProvider, true);
    assert.equal(initRes.capabilities.inlayHintProvider, true);
    assert.ok(initRes.capabilities.semanticTokensProvider.legend.tokenTypes.includes('function'));

    client.sendNotification('initialized', {});

    // 2. Open document with deprecated keyword `var`, local import, stdlib import, and canonical SUB class
    const initialText = [
      'import "math"',
      'import "./helper.sb"',
      '',
      '# Adds two numbers',
      'fn compute(left: int, right: int): int {',
      '    var total = scale_val(left, right)',
      '    return total',
      '}',
      '',
      'class Box {',
      '    let width = 0',
      '    let height = 0',
      '}',
      '',
      'let box = Box.new',
      'box.width = 5',
      'let out = compute(3, 4)',
      'let x = ',
    ].join('\n');

    const firstDiagPromise = waitForDiagnostics(
      (p) => p.uri === mainUri && p.version === 1 && p.diagnostics.length > 0
    );
    client.sendNotification('textDocument/didOpen', {
      textDocument: { uri: mainUri, languageId: 'sub', version: 1, text: initialText },
    });

    const firstDiags = await firstDiagPromise;
    assert.ok(
      firstDiags.diagnostics.some((d) => d.code === 'deprecated-var'),
      `Expected deprecated-var diagnostic, got: ${JSON.stringify(firstDiags.diagnostics)}`
    );
    assert.ok(
      firstDiags.diagnostics.some((d) => d.severity === LSP_SEVERITY.Error),
      `Expected syntax error on 'let x = ', got: ${JSON.stringify(firstDiags.diagnostics)}`
    );

    // 3. Incremental didChange fixing `let x = ` -> `let x = 10`
    const fixedDiagPromise = waitForDiagnostics(
      (p) => p.uri === mainUri && p.version === 2 && !p.diagnostics.some((d) => d.severity === LSP_SEVERITY.Error)
    );
    client.sendNotification('textDocument/didChange', {
      textDocument: { uri: mainUri, version: 2 },
      contentChanges: [
        {
          range: { start: { line: 17, character: 8 }, end: { line: 17, character: 8 } },
          text: '10',
        },
      ],
    });
    const secondDiags = await fixedDiagPromise;
    assert.equal(secondDiags.diagnostics.filter((d) => d.severity === LSP_SEVERITY.Error).length, 0);

    // 4. Completion inside import string, after `box.` instance, `Box.` class, and general scope
    const importComp = await client.sendRequest('textDocument/completion', {
      textDocument: { uri: mainUri },
      position: { line: 0, character: 10 },
    });
    const importLabels = new Set(importComp.items.map((i) => i.label));
    assert.ok(importLabels.has('json'));
    assert.ok(importLabels.has('semver'));
    assert.ok(importLabels.has('python:'));
    assert.ok(importLabels.has('./helper.sb'));

    const instanceComp = await client.sendRequest('textDocument/completion', {
      textDocument: { uri: mainUri },
      position: { line: 15, character: 4 }, // right after `box.`
    });
    const instanceLabels = new Set(instanceComp.items.map((i) => i.label));
    assert.ok(instanceLabels.has('width'), `Expected 'width' in box. completion: ${[...instanceLabels].join(',')}`);
    assert.ok(instanceLabels.has('height'));

    const classComp = await client.sendRequest('textDocument/completion', {
      textDocument: { uri: mainUri },
      position: { line: 14, character: 14 }, // right after `Box.`
    });
    const classLabels = new Set(classComp.items.map((i) => i.label));
    assert.ok(classLabels.has('new'));

    const generalComp = await client.sendRequest('textDocument/completion', {
      textDocument: { uri: mainUri },
      position: { line: 16, character: 10 },
    });
    const generalLabels = new Set(generalComp.items.map((i) => i.label));
    assert.ok(generalLabels.has('compute'));
    assert.ok(generalLabels.has('scale_val'));
    assert.ok(generalLabels.has('sha256_file'));
    assert.ok(generalLabels.has('let'));

    // 5. Hover (local doc-comment, imported helper, builtin, import path)
    const hoverLocal = await client.sendRequest('textDocument/hover', {
      textDocument: { uri: mainUri },
      position: { line: 16, character: 12 }, // `compute`
    });
    assert.match(hoverLocal.contents.value, /Adds two numbers/);

    const hoverImported = await client.sendRequest('textDocument/hover', {
      textDocument: { uri: mainUri },
      position: { line: 5, character: 18 }, // `scale_val`
    });
    assert.match(hoverImported.contents.value, /Multiplies x by factor/);
    assert.match(hoverImported.contents.value, /\.\/helper\.sb/);

    const hoverImportPath = await client.sendRequest('textDocument/hover', {
      textDocument: { uri: mainUri },
      position: { line: 0, character: 10 }, // `"math"`
    });
    assert.match(hoverImportPath.contents.value, /Module/);

    // 6. Signature Help (arg 0 and arg 1)
    const sig0 = await client.sendRequest('textDocument/signatureHelp', {
      textDocument: { uri: mainUri },
      position: { line: 16, character: 18 }, // inside compute(3|
    });
    assert.equal(sig0.activeParameter, 0);
    assert.match(sig0.signatures[0].label, /fn compute/);

    const sig1 = await client.sendRequest('textDocument/signatureHelp', {
      textDocument: { uri: mainUri },
      position: { line: 16, character: 21 }, // inside compute(3, 4|
    });
    assert.equal(sig1.activeParameter, 1);

    // 7. Go to Definition (in-file, cross-file imported symbol, and import path)
    const defLocal = await client.sendRequest('textDocument/definition', {
      textDocument: { uri: mainUri },
      position: { line: 16, character: 12 }, // `compute`
    });
    assert.equal(defLocal.uri, mainUri);
    assert.equal(defLocal.range.start.line, 4);

    const defCross = await client.sendRequest('textDocument/definition', {
      textDocument: { uri: mainUri },
      position: { line: 5, character: 18 }, // `scale_val` -> helper.sb
    });
    assert.equal(defCross.uri, helperUri);
    assert.equal(defCross.range.start.line, 1);

    const defImport = await client.sendRequest('textDocument/definition', {
      textDocument: { uri: mainUri },
      position: { line: 1, character: 11 }, // `"./helper.sb"`
    });
    assert.equal(defImport.uri, helperUri);

    // 8. References & Document Highlights & Document/Workspace Symbols
    const refs = await client.sendRequest('textDocument/references', {
      textDocument: { uri: mainUri },
      position: { line: 4, character: 5 },
      context: { includeDeclaration: true },
    });
    assert.equal(refs.length, 2);

    const highlights = await client.sendRequest('textDocument/documentHighlight', {
      textDocument: { uri: mainUri },
      position: { line: 4, character: 5 },
    });
    assert.equal(highlights.length, 2);
    assert.ok(highlights.some((h) => h.kind === 3)); // Write (declaration)
    assert.ok(highlights.some((h) => h.kind === 2)); // Read (call site)

    const docSymbols = await client.sendRequest('textDocument/documentSymbol', {
      textDocument: { uri: mainUri },
    });
    assert.ok(docSymbols.some((s) => s.name === 'compute'));
    const boxSym = docSymbols.find((s) => s.name === 'Box');
    assert.ok(boxSym && boxSym.children.some((c) => c.name === 'width'));

    const wsSymbols = await client.sendRequest('workspace/symbol', { query: 'scale_val' });
    assert.ok(wsSymbols.some((s) => s.name === 'scale_val' && s.location.uri === helperUri));

    // 9. PrepareRename & Rename (rejects keyword, renames user symbol)
    await assert.rejects(
      () => client.sendRequest('textDocument/prepareRename', {
        textDocument: { uri: mainUri },
        position: { line: 16, character: 1 }, // `let`
      }),
      /Cannot rename/
    );

    const prep = await client.sendRequest('textDocument/prepareRename', {
      textDocument: { uri: mainUri },
      position: { line: 16, character: 12 }, // `compute`
    });
    assert.equal(prep.placeholder, 'compute');

    const renameEdit = await client.sendRequest('textDocument/rename', {
      textDocument: { uri: mainUri },
      position: { line: 16, character: 12 },
      newName: 'compute_sum',
    });
    assert.equal(renameEdit.changes[mainUri].length, 2);
    assert.ok(renameEdit.changes[mainUri].every((e) => e.newText === 'compute_sum'));

    // 10. Code Action (Quick Fix `var` -> `let`)
    const varDiag = secondDiags.diagnostics.find((d) => d.code === 'deprecated-var');
    assert.ok(varDiag);
    const actions = await client.sendRequest('textDocument/codeAction', {
      textDocument: { uri: mainUri },
      range: varDiag.range,
      context: { diagnostics: [varDiag] },
    });
    assert.ok(actions.some((a) => a.title.includes("'var'") && a.edit.changes[mainUri][0].newText === 'let'));

    // 11. Formatting, Folding, Semantic Tokens, Inlay Hints, and Custom sub/checkFile
    const fmtEdits = await client.sendRequest('textDocument/formatting', {
      textDocument: { uri: mainUri },
      options: { tabSize: 4, insertSpaces: true },
    });
    assert.ok(Array.isArray(fmtEdits));

    const folds = await client.sendRequest('textDocument/foldingRange', {
      textDocument: { uri: mainUri },
    });
    assert.ok(folds.length >= 2);

    const sem = await client.sendRequest('textDocument/semanticTokens/full', {
      textDocument: { uri: mainUri },
    });
    assert.ok(sem.data.length > 0 && sem.data.length % 5 === 0);

    const hints = await client.sendRequest('textDocument/inlayHint', {
      textDocument: { uri: mainUri },
      range: { start: { line: 0, character: 0 }, end: { line: 19, character: 0 } },
    });
    assert.ok(hints.some((h) => h.label === 'left:'));
    assert.ok(hints.some((h) => h.label === 'right:'));

    const checkRes = await client.sendRequest('sub/checkFile', { uri: mainUri });
    assert.equal(checkRes.count, 1); // Only the `var` warning remains

    // 12. Clean Shutdown + Exit (code 0)
    await client.stop();
    await exitPromise;
    assert.equal(exitCode, 0, `Expected clean LSP exit code 0, got ${exitCode}`);
  } finally {
    await client.stop();
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
