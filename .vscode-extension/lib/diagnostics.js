'use strict';

const fs = require('fs');
const os = require('os');
const path = require('path');
const { spawn } = require('child_process');
const { DEPRECATED_KEYWORDS } = require('./languageData');
const { splitLines, tokenize } = require('./parser');

const LSP_SEVERITY = {
  Error: 1,
  Warning: 2,
  Information: 3,
  Hint: 4,
};

const LSP_DIAGNOSTIC_TAG = {
  Unnecessary: 1,
  Deprecated: 2,
};

/**
 * Locate a SUB toolchain executable (`sub`, `subc`, or `subi`) across
 * custom setting, workspace roots, repo root, PATH, and standard Unix dirs.
 */
function findToolBinary(toolName, configuredPath = '', workspaceRoots = []) {
  const exeName = process.platform === 'win32' && !toolName.endsWith('.exe')
    ? `${toolName}.exe`
    : toolName;

  const isExecutableFile = (p) => {
    if (!p) return false;
    try {
      const st = fs.statSync(p);
      return st.isFile();
    } catch (_) {
      return false;
    }
  };

  // 1. Explicit setting
  if (configuredPath && configuredPath.trim()) {
    const trimmed = configuredPath.trim();
    if (isExecutableFile(trimmed)) return trimmed;
    if (process.platform === 'win32' && isExecutableFile(trimmed + '.exe')) {
      return trimmed + '.exe';
    }
  }

  // 2. Workspace roots
  for (const root of workspaceRoots) {
    if (!root) continue;
    const candidate = path.join(root, exeName);
    if (isExecutableFile(candidate)) return candidate;
  }

  // 3. Repo root relative to extension (`../../sub`)
  const repoCandidate = path.resolve(__dirname, '..', '..', exeName);
  if (isExecutableFile(repoCandidate)) return repoCandidate;

  // 4. PATH directories
  const pathEnv = process.env.PATH || '';
  for (const dir of pathEnv.split(path.delimiter)) {
    if (!dir) continue;
    const candidate = path.join(dir, exeName);
    if (isExecutableFile(candidate)) return candidate;
  }

  // 5. Standard POSIX/BSD install paths
  if (process.platform !== 'win32') {
    for (const dir of ['/usr/local/bin', '/usr/bin']) {
      const candidate = path.join(dir, exeName);
      if (isExecutableFile(candidate)) return candidate;
    }
  }

  return null;
}

/**
 * Clamp a 0-based line/column range safely onto the source document.
 */
function makeSafeRange(lines, lineIdx, startCol, endCol) {
  const safeLine = Math.max(0, Math.min(lineIdx, Math.max(0, lines.length - 1)));
  const lineText = lines[safeLine] || '';
  const safeStart = Math.max(0, Math.min(startCol, lineText.length));
  let safeEnd = Math.max(safeStart, Math.min(endCol, lineText.length));
  if (safeEnd === safeStart && lineText.length > safeStart) {
    safeEnd = Math.min(lineText.length, safeStart + 1);
  }
  return {
    start: { line: safeLine, character: safeStart },
    end: { line: safeLine, character: safeEnd },
  };
}

/**
 * Parse stderr output from `sub` (`--check` or compile) into LSP Diagnostic objects.
 */
function parseCompilerDiagnostics(stderrText, sourceText) {
  const lines = splitLines(sourceText);
  const diagnostics = [];
  const rawLines = splitLines(stderrText);

  for (const raw of rawLines) {
    const line = raw.trim();
    if (!line) continue;
    if (/^Lexer finished with \d+ error/i.test(line)) continue;
    if (/^(Parsing failed|Semantic analysis failed|Code generation failed)\.?$/i.test(line)) continue;

    // 1. `[line L, col C] Lexer error: msg` / `Parse error near 'tok': msg` / `Semantic error: msg`
    let m = line.match(/^\[line\s+(\d+)(?:,\s*col\s+(\d+))?\]\s+(Lexer|Parse|Semantic)\s+error(?:\s+near\s+'([^']*)')?:\s*(.+)$/i);
    if (m) {
      const l = Math.max(0, parseInt(m[1], 10) - 1);
      const c = m[2] ? Math.max(0, parseInt(m[2], 10) - 1) : 0;
      const phase = m[3];
      const nearTok = m[4] || '';
      const msg = m[5];
      const lineText = lines[l] || '';
      let endCol = nearTok ? c + nearTok.length : c + 1;
      if (!m[2] && lineText.length > 0) {
        const firstNonWs = lineText.search(/\S/);
        endCol = lineText.length;
        diagnostics.push({
          range: makeSafeRange(lines, l, firstNonWs >= 0 ? firstNonWs : 0, endCol),
          severity: LSP_SEVERITY.Error,
          source: 'sub',
          code: `${phase.toLowerCase()}-error`,
          message: `${phase} error: ${msg}`,
        });
      } else {
        diagnostics.push({
          range: makeSafeRange(lines, l, c, endCol),
          severity: LSP_SEVERITY.Error,
          source: 'sub',
          code: `${phase.toLowerCase()}-error`,
          message: nearTok ? `${phase} error near '${nearTok}': ${msg}` : `${phase} error: ${msg}`,
        });
      }
      continue;
    }

    // 2. `warning: line L: 'var' is deprecated (still supported) - use 'let' ...`
    m = line.match(/^warning:\s+line\s+(\d+):\s+'([^']+)'\s+is\s+deprecated(?:\s+\([^)]*\))?\s*-\s*(.+)$/i);
    if (m) {
      const l = Math.max(0, parseInt(m[1], 10) - 1);
      const alias = m[2];
      const detail = m[3];
      const lineText = lines[l] || '';
      const regex = new RegExp(`\\b${alias}\\b`);
      const matchPos = regex.exec(lineText);
      const startCol = matchPos ? matchPos.index : 0;
      const endCol = matchPos ? startCol + alias.length : lineText.length;
      diagnostics.push({
        range: makeSafeRange(lines, l, startCol, endCol),
        severity: LSP_SEVERITY.Warning,
        source: 'sub',
        code: `deprecated-${alias}`,
        tags: [LSP_DIAGNOSTIC_TAG.Deprecated],
        message: `'${alias}' is deprecated - ${detail}`,
        data: DEPRECATED_KEYWORDS[alias]
          ? { alias, replacement: DEPRECATED_KEYWORDS[alias].replacement }
          : undefined,
      });
      continue;
    }

    // 3. Generic `Error: ...` (e.g., missing import file)
    m = line.match(/^Error:\s*(.+)$/);
    if (m) {
      // Try to find an import line if error mentions module/import
      let targetLine = 0;
      const modMatch = m[1].match(/['"]([^'"]+)['"]/);
      if (modMatch) {
        const idx = lines.findIndex((ln) => ln.includes(modMatch[1]));
        if (idx >= 0) targetLine = idx;
      }
      const lineText = lines[targetLine] || '';
      diagnostics.push({
        range: makeSafeRange(lines, targetLine, 0, lineText.length || 1),
        severity: LSP_SEVERITY.Error,
        source: 'sub',
        code: 'compiler-error',
        message: m[1],
      });
    }
  }

  return diagnostics;
}

/**
 * Fast, zero-subprocess static diagnostics:
 * - Flags every occurrence of deprecated keywords (`var`, `function`, `def`, `nil`)
 *   with exact ranges so Quick Fixes work everywhere in the file.
 * - Flags unclosed string literals and mismatched delimiters when compiler isn't present.
 */
function analyzeStaticDiagnostics(sourceText, options = {}) {
  const includeStructureChecks = Boolean(options.includeStructureChecks);
  const lines = splitLines(sourceText);
  const tokens = tokenize(sourceText);
  const diagnostics = [];

  for (const tok of tokens) {
    if (tok.type === 'keyword' && DEPRECATED_KEYWORDS[tok.value]) {
      const info = DEPRECATED_KEYWORDS[tok.value];
      diagnostics.push({
        range: makeSafeRange(lines, tok.line, tok.startCol, tok.endCol),
        severity: LSP_SEVERITY.Warning,
        source: 'sub',
        code: `deprecated-${tok.value}`,
        tags: [LSP_DIAGNOSTIC_TAG.Deprecated],
        message: info.message,
        data: { alias: tok.value, replacement: info.replacement },
      });
    }

    if (includeStructureChecks && tok.type === 'string') {
      const q = tok.value[0];
      if (tok.value.length < 2 || tok.value[tok.value.length - 1] !== q) {
        diagnostics.push({
          range: makeSafeRange(lines, tok.line, tok.startCol, tok.endCol),
          severity: LSP_SEVERITY.Error,
          source: 'sub-static',
          code: 'unterminated-string',
          message: 'Unterminated string literal',
        });
      }
    }
  }

  if (includeStructureChecks) {
    const stack = [];
    const matching = { '(': ')', '[': ']', '{': '}' };
    const closing = { ')': '(', ']': '[', '}': '{' };
    for (const tok of tokens) {
      if (tok.type !== 'punct') continue;
      if (matching[tok.value]) {
        stack.push(tok);
      } else if (closing[tok.value]) {
        if (stack.length === 0 || stack[stack.length - 1].value !== closing[tok.value]) {
          diagnostics.push({
            range: makeSafeRange(lines, tok.line, tok.startCol, tok.endCol),
            severity: LSP_SEVERITY.Error,
            source: 'sub-static',
            code: 'unmatched-delimiter',
            message: `Unexpected '${tok.value}' without matching '${closing[tok.value]}'`,
          });
        } else {
          stack.pop();
        }
      }
    }
    for (const open of stack) {
      diagnostics.push({
        range: makeSafeRange(lines, open.line, open.startCol, open.endCol),
        severity: LSP_SEVERITY.Error,
        source: 'sub-static',
        code: 'unclosed-delimiter',
        message: `Unclosed '${open.value}' (expected '${matching[open.value]}')`,
      });
    }
  }

  return diagnostics;
}

/**
 * Spawn `sub --check --stdin --filename <filePath>` and capture stdout/stderr.
 */
function execSubCheck(subBinary, sourceText, filePath, timeoutMs = 6000) {
  return new Promise((resolve) => {
    const args = ['--check', '--stdin'];
    if (filePath) {
      args.push('--filename', filePath);
    }
    const cwd = filePath ? path.dirname(filePath) : process.cwd();
    const child = spawn(subBinary, args, {
      cwd: fs.existsSync(cwd) ? cwd : undefined,
      stdio: ['pipe', 'pipe', 'pipe'],
      windowsHide: true,
    });

    let stdout = '';
    let stderr = '';
    let finished = false;

    const timer = setTimeout(() => {
      if (!finished) {
        finished = true;
        try { child.kill(); } catch (_) { /* ignore */ }
        resolve({ code: -1, stdout, stderr, timedOut: true });
      }
    }, timeoutMs);

    child.stdout.on('data', (d) => { stdout += d.toString('utf8'); });
    child.stderr.on('data', (d) => { stderr += d.toString('utf8'); });
    child.on('error', (err) => {
      if (!finished) {
        finished = true;
        clearTimeout(timer);
        resolve({ code: -1, stdout, stderr, spawnError: err });
      }
    });
    child.on('close', (code) => {
      if (!finished) {
        finished = true;
        clearTimeout(timer);
        resolve({ code: code == null ? 1 : code, stdout, stderr });
      }
    });

    try {
      child.stdin.end(sourceText, 'utf8');
    } catch (_) {
      // ignore EPIPE if process exited early
    }
  });
}

/**
 * Fallback for older `sub` binaries that predate `--check`: runs in an isolated
 * temp directory so no stray `.c` file is ever left in the user's project.
 */
function execSubLegacyTempCheck(subBinary, sourceText, timeoutMs = 6000) {
  return new Promise((resolve) => {
    let tmpDir = '';
    try {
      tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'sub-lsp-check-'));
      const tmpFile = path.join(tmpDir, 'check.sb');
      fs.writeFileSync(tmpFile, sourceText, 'utf8');
      const child = spawn(subBinary, [tmpFile, 'linux'], {
        cwd: tmpDir,
        stdio: ['ignore', 'pipe', 'pipe'],
        windowsHide: true,
      });

      let stdout = '';
      let stderr = '';
      let finished = false;
      const cleanup = () => {
        try { fs.rmSync(tmpDir, { recursive: true, force: true }); } catch (_) { /* ignore */ }
      };
      const timer = setTimeout(() => {
        if (!finished) {
          finished = true;
          try { child.kill(); } catch (_) { /* ignore */ }
          cleanup();
          resolve({ code: -1, stdout, stderr, timedOut: true });
        }
      }, timeoutMs);

      child.stdout.on('data', (d) => { stdout += d.toString('utf8'); });
      child.stderr.on('data', (d) => { stderr += d.toString('utf8'); });
      child.on('error', (err) => {
        if (!finished) {
          finished = true;
          clearTimeout(timer);
          cleanup();
          resolve({ code: -1, stdout, stderr, spawnError: err });
        }
      });
      child.on('close', (code) => {
        if (!finished) {
          finished = true;
          clearTimeout(timer);
          cleanup();
          resolve({ code: code == null ? 1 : code, stdout, stderr });
        }
      });
    } catch (err) {
      if (tmpDir) {
        try { fs.rmSync(tmpDir, { recursive: true, force: true }); } catch (_) { /* ignore */ }
      }
      resolve({ code: -1, stdout: '', stderr: '', spawnError: err });
    }
  });
}

/**
 * Run authoritative SUB compiler diagnostics + static deprecated-keyword scan.
 */
async function runDiagnostics(sourceText, filePath = '', options = {}) {
  const workspaceRoots = options.workspaceRoots || [];
  const subBinary = findToolBinary('sub', options.subPath || '', workspaceRoots);

  if (!subBinary) {
    return {
      usedCompiler: false,
      diagnostics: analyzeStaticDiagnostics(sourceText, { includeStructureChecks: true }),
    };
  }

  let res = await execSubCheck(subBinary, sourceText, filePath, options.timeoutMs || 6000);
  // If an older `sub` binary didn't recognize `--check`, fall back cleanly
  if (res.code !== 0 && /Cannot open file --check|Unknown target/i.test(res.stderr)) {
    res = await execSubLegacyTempCheck(subBinary, sourceText, options.timeoutMs || 6000);
  }

  if (res.spawnError) {
    return {
      usedCompiler: false,
      diagnostics: analyzeStaticDiagnostics(sourceText, { includeStructureChecks: true }),
    };
  }

  const compilerDiags = parseCompilerDiagnostics(res.stderr, sourceText);
  const staticDeprecated = analyzeStaticDiagnostics(sourceText, { includeStructureChecks: false });

  // Merge without duplicates (keep all static deprecated positions + all compiler errors)
  const merged = [...compilerDiags];
  const seen = new Set(
    compilerDiags.map((d) => `${d.range.start.line}:${d.range.start.character}:${d.code || ''}`)
  );
  for (const sd of staticDeprecated) {
    const key = `${sd.range.start.line}:${sd.range.start.character}:${sd.code || ''}`;
    if (!seen.has(key)) {
      seen.add(key);
      merged.push(sd);
    }
  }

  return { usedCompiler: true, subBinary, diagnostics: merged };
}

/**
 * Build LSP CodeActions (Quick Fixes) for diagnostics in `range`.
 */
function buildQuickFixes(uri, sourceText, diagnostics) {
  const actions = [];
  const deprecatedEdits = [];

  for (const diag of diagnostics || []) {
    const code = String(diag.code || '');
    const m = code.match(/^deprecated-(var|function|def|nil)$/);
    if (!m) continue;
    const alias = m[1];
    const info = DEPRECATED_KEYWORDS[alias];
    if (!info) continue;

    const edit = {
      range: diag.range,
      newText: info.replacement,
    };
    deprecatedEdits.push(edit);
    actions.push({
      title: `Replace '${alias}' with '${info.replacement}'`,
      kind: 'quickfix',
      diagnostics: [diag],
      isPreferred: true,
      edit: {
        changes: {
          [uri]: [edit],
        },
      },
    });
  }

  // Also offer a document-wide "Fix all deprecated keywords" action when multiple exist
  const allStatic = analyzeStaticDiagnostics(sourceText, { includeStructureChecks: false });
  if (allStatic.length >= 2 && deprecatedEdits.length > 0) {
    const allEdits = allStatic
      .filter((d) => d.data && d.data.replacement)
      .map((d) => ({ range: d.range, newText: d.data.replacement }));
    actions.push({
      title: `Replace all ${allEdits.length} deprecated SUB keywords in file`,
      kind: 'source.fixAll',
      edit: {
        changes: {
          [uri]: allEdits,
        },
      },
    });
  }

  return actions;
}

module.exports = {
  LSP_SEVERITY,
  LSP_DIAGNOSTIC_TAG,
  findToolBinary,
  parseCompilerDiagnostics,
  analyzeStaticDiagnostics,
  runDiagnostics,
  buildQuickFixes,
};
