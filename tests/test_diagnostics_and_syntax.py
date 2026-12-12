#!/usr/bin/env python3
"""Tests for SUB's string interpolation, numeric digit separators,
and Rust/Clang-style caret diagnostics + typo suggestions."""

import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SUB = os.path.join(ROOT, "sub" + (".exe" if os.name == "nt" else ""))
SUBC = os.path.join(ROOT, "subc" + (".exe" if os.name == "nt" else ""))
SUBI = os.path.join(ROOT, "subi" + (".exe" if os.name == "nt" else ""))

passed = 0
failed = 0


def check(name, cond, detail=""):
    global passed, failed
    if cond:
        print(f"  PASS: {name}")
        passed += 1
    else:
        print(f"  FAIL: {name}" + (f" -- {detail}" if detail else ""))
        failed += 1


def run_check(src, filename="sample.sb"):
    return subprocess.run(
        [SUB, "--check", "--stdin", "--filename", filename],
        input=src,
        text=True,
        capture_output=True,
        timeout=15,
    )


def main():
    print("[1] Typo suggestions & caret diagnostics (semantic errors)")
    r = run_check('let counter = 10\nprintln(coutner)\n', "typo_var.sb")
    check("undefined var returns non-zero", r.returncode != 0, r.stderr)
    check("undefined var suggests 'counter'", "did you mean 'counter'?" in r.stderr, r.stderr)
    check("undefined var includes col number", "[line 2, col 9]" in r.stderr, r.stderr)
    check("undefined var renders file:line:col pointer", "--> typo_var.sb:2:9" in r.stderr, r.stderr)
    check("undefined var renders caret underline", "^~~~~~~" in r.stderr, r.stderr)
    check("undefined var renders help line", "= help: did you mean 'counter'?" in r.stderr, r.stderr)

    r = run_check('pritnln("hello")\n', "typo_fn.sb")
    check("undefined fn suggests 'println'", "did you mean 'println'?" in r.stderr, r.stderr)
    check("undefined fn renders caret", "pritnln" in r.stderr and "^~~~~~~" in r.stderr, r.stderr)

    r = run_check('const LIMIT = 100\nLIMIT = 200\n', "const_err.sb")
    check("const reassignment fails", r.returncode != 0, r.stderr)
    check("const reassignment suggests 'let'", "declare 'LIMIT' with 'let' instead of 'const'" in r.stderr, r.stderr)
    check("const reassignment renders caret", "LIMIT = 200" in r.stderr and "^~~~~" in r.stderr, r.stderr)

    print("[2] Caret diagnostics for parse & lexer errors")
    r = run_check('fn foo(x {\n    return x\n}\n', "parse_err.sb")
    check("parse error fails", r.returncode != 0, r.stderr)
    check("parse error prints source snippet", "--> parse_err.sb:1:" in r.stderr and "fn foo(x {" in r.stderr, r.stderr)

    r = run_check('let n = 1__000\n', "num_sep.sb")
    check("double underscore rejected", r.returncode != 0, r.stderr)
    check("double underscore error message", "Consecutive underscores" in r.stderr, r.stderr)
    check("double underscore caret snippet", "let n = 1__000" in r.stderr and "^" in r.stderr, r.stderr)

    r = run_check('let n = 100_\n', "num_trail.sb")
    check("trailing underscore rejected", r.returncode != 0, r.stderr)
    check("trailing underscore error message", "Trailing underscore" in r.stderr, r.stderr)

    r = run_check('let s = "hello ${}"\n', "empty_interp.sb")
    check("empty interpolation rejected", r.returncode != 0, r.stderr)
    check("empty interpolation error message", "Empty interpolation expression" in r.stderr, r.stderr)

    r = run_check('let s = "hello ${name"\n', "unterm_interp.sb")
    check("unterminated interpolation rejected", r.returncode != 0, r.stderr)
    check("unterminated interpolation message", "Unterminated interpolation" in r.stderr, r.stderr)

    r = run_check('let greeting = "hi"\nlet msg = "say ${greetnig}"\n', "interp_typo.sb")
    check("error inside ${...} reports exact column", "[line 2, col 18]" in r.stderr, r.stderr)
    check("error inside ${...} suggests 'greeting'", "did you mean 'greeting'?" in r.stderr, r.stderr)

    print("[3] End-to-end string interpolation & digit separators in subi & subc")
    sb_prog = os.path.join(ROOT, "tests", "conformance", "28_interpolation_and_separators.sb")
    ri = subprocess.run([SUBI, sb_prog], text=True, capture_output=True, timeout=15)
    check("subi runs 28_interpolation_and_separators.sb", ri.returncode == 0, ri.stderr)
    expected = "\n".join([
        "Hello, SUB v2!",
        "sum=1250000",
        "twice=42",
        "SUB",
        "nested=inner=7",
        "escaped=${not_interpolated}",
        "single=${literal}",
        "57005",
        "165",
        "493",
        "750000",
        "true",
        "true",
        "ratio=1.5",
    ]) + "\n"
    check("subi output matches expected", ri.stdout == expected, f"got:\n{ri.stdout!r}")

    with tempfile.TemporaryDirectory() as td:
        bin_native = os.path.join(td, "interp_native" + (".exe" if os.name == "nt" else ""))
        rc = subprocess.run([SUBC, sb_prog, "-o", bin_native], text=True, capture_output=True, timeout=30)
        check("subc compiles 28_interpolation_and_separators.sb", rc.returncode == 0, rc.stderr)
        if rc.returncode == 0:
            rn = subprocess.run([bin_native], text=True, capture_output=True, timeout=15)
            check("subc native output matches subi", rn.returncode == 0 and rn.stdout == expected,
                  f"rc={rn.returncode}, out={rn.stdout!r}")

    print("[4] VS Code LSP diagnostics compatibility")
    lsp_diag = os.path.join(ROOT, ".vscode-extension", "lib", "diagnostics.js")
    if os.path.exists(lsp_diag):
        r_typo = run_check('let counter = 10\nprintln(coutner)\n', "typo_var.sb")
        node_script = (
            "const d = require('./.vscode-extension/lib/diagnostics.js');\n"
            "const src = 'let counter = 10\\nprintln(coutner)\\n';\n"
            "const stderr = process.env.SUB_STDERR || '';\n"
            "const diags = d.parseCompilerDiagnostics(stderr, src);\n"
            "if (diags.length !== 1) { console.error('Expected 1 diag, got', diags); process.exit(1); }\n"
            "if (diags[0].range.start.line !== 1 || diags[0].range.start.character !== 8) {\n"
            "  console.error('Bad range', diags[0].range); process.exit(1);\n"
            "}\n"
            "if (!diags[0].message.includes(\"did you mean 'counter'\")) {\n"
            "  console.error('Missing suggestion', diags[0].message); process.exit(1);\n"
            "}\n"
            "console.log('LSP_OK');\n"
        )
        env = dict(os.environ, SUB_STDERR=r_typo.stderr)
        rn = subprocess.run(["node", "-e", node_script], cwd=ROOT, env=env, text=True, capture_output=True, timeout=15)
        check("LSP parser handles caret diagnostics cleanly", rn.returncode == 0 and "LSP_OK" in rn.stdout,
              rn.stderr + rn.stdout)

    print(f"\nResults: {passed} passed, {failed} failed")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
