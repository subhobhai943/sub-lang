#!/usr/bin/env python3
"""
Dedicated test suite for the upgraded SUB transpiler backends:
  - x86-64 Assembly (GNU AS Intel syntax, assembled & run via gcc -lm)
  - CSS3 (design tokens, style objects, nesting, classes, UI components, crash safety)
  - TypeScript (typed annotations + full execution via Node strip-types)
  - Web HTML (embedded CSS + full JS runtime executed with mock DOM)
  - Android (Java) & iOS (Swift) platform targets
"""

import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = ".exe" if os.name == "nt" else ""
SUB = os.path.join(ROOT, "sub" + EXE)
SUBI = os.path.join(ROOT, "subi" + EXE)
CASES_DIR = os.path.join(ROOT, "tests", "conformance")

passed = 0
failed = 0
skipped = 0


def ok(name):
    global passed
    passed += 1
    print(f"  [PASS] {name}")


def fail(name, detail):
    global failed
    failed += 1
    print(f"  [FAIL] {name}: {detail}")


def skip(name, reason):
    global skipped
    skipped += 1
    print(f"  [SKIP] {name}: {reason}")


def run(argv, cwd=ROOT, timeout=15):
    return subprocess.run(argv, cwd=cwd, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=timeout)


def check_balanced_braces(text):
    depth = 0
    for ch in text:
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth < 0:
                return False
    return depth == 0


# ============================================================
# 1. ASSEMBLY TRANSPILER TESTS
# ============================================================

def test_assembly():
    print("\n=== Assembly (x86-64 GNU AS Intel Syntax) ===")
    is_x64_linux = (platform.system() == "Linux" and
                    platform.machine().lower() in ("x86_64", "amd64"))
    has_gcc = shutil.which("gcc") is not None

    # Default output filename uses .s and emits clean Intel syntax + GNU stack note
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "hello.sb")
        with open(src, "w") as f:
            f.write('let x = 21 * 2\nprintln(x)\n')
        r = run([SUB, src, "asm"], cwd=td)
        out_s = os.path.join(td, "hello.s")
        if r.returncode != 0 or not os.path.exists(out_s):
            fail("asm default .s emission", f"rc={r.returncode} err={r.stderr}")
        else:
            asm_txt = open(out_s).read()
            if (".intel_syntax noprefix" in asm_txt and
                    ".section .note.GNU-stack" in asm_txt and
                    "main:" in asm_txt):
                ok("asm default .s emission & directives")
            else:
                fail("asm default .s emission", "missing required GAS directives")

    if not (is_x64_linux and has_gcc):
        skip("asm execution tests", "requires x86-64 Linux with gcc")
        return

    # Helper to compile and run a SUB snippet via assembly and diff against subi
    def assert_asm_matches_subi(test_name, code, expect_rc=None):
        with tempfile.TemporaryDirectory() as td:
            sb = os.path.join(td, "prog.sb")
            sfile = os.path.join(td, "prog.s")
            exe = os.path.join(td, "prog")
            with open(sb, "w") as f:
                f.write(code)
            ref = run([SUBI, sb], cwd=td)
            tr = run([SUB, sb, "assembly", sfile], cwd=td)
            if tr.returncode != 0:
                fail(test_name, f"transpile failed: {tr.stderr.strip()}")
                return
            cc = run(["gcc", "-o", exe, sfile, "-lm"], cwd=td)
            if cc.returncode != 0:
                fail(test_name, f"gcc failed: {cc.stderr.strip()[:300]}")
                return
            got = run([exe], cwd=td)
            want_rc = ref.returncode if expect_rc is None else expect_rc
            if got.returncode != want_rc or got.stdout != ref.stdout:
                fail(test_name,
                     f"rc={got.returncode} (want {want_rc})\n"
                     f"    got: {got.stdout!r}\n"
                     f"    ref: {ref.stdout!r}")
            else:
                ok(test_name)

    # 8-parameter function + nested calls + recursion
    assert_asm_matches_subi(
        "asm >6 params, nested calls, recursion",
        """
function sum8(a, b, c, d, e, f, g, h) {
    return a + b + c + d + e + f + g + h
}
function fact(n) {
    if n <= 1 { return 1 }
    return n * fact(n - 1)
}
println(sum8(1, 2, 3, 4, 5, 6, 7, 8))
println(sum8(fact(3), fact(4), 10, 20, 30, 40, 50, fact(5)))
"""
    )

    # Floats, math builtins, negation, abs, min/max, comparisons
    assert_asm_matches_subi(
        "asm floats & math builtins",
        """
let a = 3.5
let b = -2.25
println(a + b)
println(a - b)
println(a * b)
println(abs(b))
println(sqrt(16.0))
println(floor(2.9))
println(ceil(2.1))
println(round(-2.5))
println(min(7, 3))
println(max(7, 3))
println(min(1.5, 2.5))
println(max(1.5, 2.5))
"""
    )

    # Strings & string builtins + char iteration
    assert_asm_matches_subi(
        "asm strings, builtins & for-in-string",
        """
let s = "  Hello, SUB!  "
let t = trim(s)
println(t)
println(upper(t))
println(lower(t))
println(len(t))
println(substring(t, 0, 5))
println(char_at(t, 0))
println(char_at(t, -1))
println(contains(t, "SUB"))
println(contains(t, "NOPE"))
println(replace("a-b-c", "-", "+"))
println("a" + "b" + str(42))
println(t == "Hello, SUB!")
println("apple" < "banana")
let out = ""
for ch in "sub" {
    out = out + upper(ch)
}
println(out)
"""
    )

    # Loops, negative-step range, break, continue, switch, ternary, short-circuit
    assert_asm_matches_subi(
        "asm loops, ranges, switch, ternary, short-circuit",
        """
let total = 0
for i in range(0, 10, 2) {
    if i == 4 { continue }
    if i == 8 { break }
    total = total + i
}
println(total)

let down = 0
for k in range(5, 0, -2) {
    down = down * 10 + k
}
println(down)

let x = 2
switch x {
    case 1, 2:
        println("one-or-two")
    case 3:
        println("three")
    default:
        println("other")
}

let tag = "hi"
switch tag {
    case "bye":
        println("nope")
    case "hi":
        println("matched-str")
}

let flag = false
let res = flag ? 100 : 200
println(res)
let safe = (0 != 0) && (10 / 0 == 1)
println(safe)
let safe2 = (1 == 1) || (10 / 0 == 1)
println(safe2)
"""
    )

    # Division by zero exits 70
    assert_asm_matches_subi(
        "asm division by zero exits 70",
        "let z = 0\nprintln(10 / z)\n",
        expect_rc=70
    )

    # Unsupported constructs (arrays/objects) are cleanly refused
    with tempfile.TemporaryDirectory() as td:
        sb = os.path.join(td, "arr.sb")
        sfile = os.path.join(td, "arr.s")
        with open(sb, "w") as f:
            f.write("let a = [1, 2, 3]\nprintln(a[0])\n")
        tr = run([SUB, sb, "assembly", sfile], cwd=td)
        if tr.returncode != 0 and "not supported by the assembly transpiler" in tr.stderr:
            ok("asm cleanly refuses unsupported arrays")
        else:
            fail("asm cleanly refuses unsupported arrays",
                 f"rc={tr.returncode} err={tr.stderr}")


# ============================================================
# 2. CSS TRANSPILER TESTS
# ============================================================

def test_css():
    print("\n=== CSS3 Transpiler ===")

    # Rich stylesheet program with tokens, var() refs, style objects, nesting, classes, UI, #embed css
    css_sub = """
const primaryColor = "#4f46e5"
let borderRadius = 8
let theme = {
    surfaceBg: "#f8fafc",
    textMuted: "#64748b"
}
let button = {
    backgroundColor: primaryColor,
    color: "#ffffff",
    borderRadius: borderRadius,
    padding: "10px 18px",
    hover: {
        backgroundColor: "#4338ca"
    },
    "@media (max-width: 640px)": {
        width: "100%"
    }
}
class Card {
    let backgroundColor = "#ffffff"
    let padding = 16
    let borderRadius = 12
}
#embed css
.custom-badge { display: inline-flex; gap: 4px; }
#endembed
"""
    with tempfile.TemporaryDirectory() as td:
        sb = os.path.join(td, "styles.sb")
        cssfile = os.path.join(td, "styles.css")
        with open(sb, "w") as f:
            f.write(css_sub)
        r = run([SUB, sb, "css", cssfile], cwd=td)
        if r.returncode != 0 or not os.path.exists(cssfile):
            fail("css rich stylesheet generation", f"rc={r.returncode} err={r.stderr}")
        else:
            css = open(cssfile).read()
            checks = [
                (":root {" in css, "missing :root"),
                ("--primary-color: #4f46e5;" in css, "missing --primary-color token"),
                ("--border-radius: 8px;" in css, "missing --border-radius px unit"),
                ("--surface-bg: #f8fafc;" in css, "missing theme --surface-bg"),
                ("button {" in css, "missing button tag rule"),
                ("background-color: var(--primary-color);" in css, "missing var(--primary-color)"),
                ("button:hover {" in css, "missing flattened button:hover"),
                ("@media (max-width: 640px) {" in css, "missing @media block"),
                (".card {" in css, "missing .card from class Card"),
                ("padding: 16px;" in css, "missing px unit on class padding"),
                ("border-radius: 12px;" in css, "missing px unit on class border-radius"),
                (".custom-badge { display: inline-flex; gap: 4px; }" in css, "missing #embed css"),
                (check_balanced_braces(css), "unbalanced braces"),
            ]
            bad = [msg for cond, msg in checks if not cond]
            if bad:
                fail("css rich stylesheet generation", "; ".join(bad) + "\n" + css)
            else:
                ok("css tokens, var(), style objects, nesting, classes, #embed")

    # Crash safety: AST_MEMBER_ACCESS where left is AST_ARRAY_ACCESS (left->value == NULL)
    with tempfile.TemporaryDirectory() as td:
        sb = os.path.join(td, "member_crash.sb")
        cssfile = os.path.join(td, "member_crash.css")
        with open(sb, "w") as f:
            f.write('let arr = [{ name: "a" }]\nprintln(arr[0].name)\n')
        r = run([SUB, sb, "css", cssfile], cwd=td)
        if r.returncode == 0 and os.path.exists(cssfile) and check_balanced_braces(open(cssfile).read()):
            ok("css crash safety on arr[0].prop (NULL left->value)")
        else:
            fail("css crash safety on arr[0].prop", f"rc={r.returncode} err={r.stderr}")

    # Crash safety & valid balanced output across all conformance cases
    cases = sorted(os.path.join(CASES_DIR, f) for f in os.listdir(CASES_DIR) if f.endswith(".sb"))
    bad_cases = []
    for c in cases:
        with tempfile.TemporaryDirectory() as td:
            cssfile = os.path.join(td, "out.css")
            r = run([SUB, c, "css", cssfile], cwd=td)
            if r.returncode != 0 or not check_balanced_braces(open(cssfile).read()):
                bad_cases.append(os.path.basename(c))
    if bad_cases:
        fail("css across all conformance cases", f"failed on: {bad_cases}")
    else:
        ok(f"css crash-free & balanced on all {len(cases)} conformance cases")


# ============================================================
# 3. TYPESCRIPT TRANSPILER TESTS
# ============================================================

def test_typescript():
    print("\n=== TypeScript Transpiler ===")
    has_node = shutil.which("node") is not None
    strips_types = False
    if has_node:
        p = run(["node", "--experimental-strip-types", "-e", "const n: number = 1;"])
        strips_types = (p.returncode == 0)

    ts_sample = """
function greet(name, times) {
    let out = ""
    for i in range(0, times) {
        out = out + name
    }
    return out
}
class Counter {
    let value = 0
}
let c = Counter.new
c.value = 5
let arr = [10, 20, 30]
arr[1] = 99
let grade = 85
if grade >= 90 {
    println("A")
} elif grade >= 80 {
    println("B")
} elif grade >= 70 {
    println("C")
} else {
    println("F")
}
println(greet("ha", 3))
println(c.value)
println(arr[1])
"""
    with tempfile.TemporaryDirectory() as td:
        sb = os.path.join(td, "sample.sb")
        tsfile = os.path.join(td, "sample.ts")
        with open(sb, "w") as f:
            f.write(ts_sample)
        tr = run([SUB, sb, "ts", tsfile], cwd=td)
        if tr.returncode != 0:
            fail("ts generation & type annotations", f"rc={tr.returncode} err={tr.stderr}")
        else:
            ts_txt = open(tsfile).read()
            has_types = (": string" in ts_txt and ": number" in ts_txt and
                         "class Counter" in ts_txt and "_subPut(" in ts_txt)
            if not has_types:
                fail("ts generation & type annotations", "missing expected TS annotations/class/_subPut")
            elif strips_types:
                ref = run([SUBI, sb], cwd=td)
                got = run(["node", "--experimental-strip-types", tsfile], cwd=td)
                if got.returncode == ref.returncode and got.stdout == ref.stdout:
                    ok("ts type annotations, classes, multi-elif, array assign & execution")
                else:
                    fail("ts sample execution", f"got={got.stdout!r} ref={ref.stdout!r} err={got.stderr}")
            else:
                ok("ts type annotations, classes, multi-elif, array assign (generation)")

    if not strips_types:
        skip("ts full conformance execution", "Node --experimental-strip-types not available")
        return

    cases = sorted(os.path.join(CASES_DIR, f) for f in os.listdir(CASES_DIR) if f.endswith(".sb"))
    bad = []
    for c in cases:
        with tempfile.TemporaryDirectory() as td:
            tsfile = os.path.join(td, "out.ts")
            ref = run([SUBI, c], cwd=td)
            tr = run([SUB, c, "typescript", tsfile], cwd=td)
            if tr.returncode != 0:
                bad.append(f"{os.path.basename(c)} (transpile)")
                continue
            got = run(["node", "--experimental-strip-types", tsfile], cwd=td)
            if got.returncode != ref.returncode or got.stdout != ref.stdout:
                bad.append(f"{os.path.basename(c)} (diff rc={got.returncode}/{ref.returncode})")
    if bad:
        fail("ts full conformance suite", ", ".join(bad))
    else:
        ok(f"ts passes all {len(cases)}/{len(cases)} conformance cases via Node strip-types")


# ============================================================
# 4. WEB / ANDROID / IOS PLATFORM TARGETS
# ============================================================

def test_platform_targets():
    print("\n=== Web, Android, and iOS Platform Targets ===")
    prog = """
function square(n) {
    return n * n
}
let total = 0
for i in range(1, 5) {
    total = total + square(i)
}
println("total=" + str(total))
let arr = [10, 20, 30]
println(arr[1])
"""
    with tempfile.TemporaryDirectory() as td:
        sb = os.path.join(td, "app.sb")
        with open(sb, "w") as f:
            f.write(prog)
        ref = run([SUBI, sb], cwd=td)

        # Web HTML target
        html_path = os.path.join(td, "app.html")
        r = run([SUB, sb, "web", html_path], cwd=td)
        if r.returncode != 0 or not os.path.exists(html_path):
            fail("web target generation", f"rc={r.returncode} err={r.stderr}")
        else:
            html = open(html_path).read()
            m = re.search(r"<script>(.*)</script>", html, re.S)
            if not m or "<style>" not in html:
                fail("web target structure", "missing <style> or <script>")
            elif shutil.which("node"):
                harness = (
                    "const _el = { textContent: '' };\n"
                    "globalThis.document = { getElementById: () => _el };\n"
                    + m.group(1)
                )
                js_path = os.path.join(td, "web_run.js")
                with open(js_path, "w") as f:
                    f.write(harness)
                got = run(["node", js_path], cwd=td)
                if got.returncode == 0 and got.stdout == ref.stdout:
                    ok("web target HTML/CSS/JS executes and matches subi")
                else:
                    fail("web target JS execution",
                         f"rc={got.returncode} got={got.stdout!r} ref={ref.stdout!r} err={got.stderr}")
            else:
                ok("web target HTML/CSS/JS generated")

        # Android target writes SubProgram.java with real logic (not stub)
        r = run([SUB, sb, "android"], cwd=td)
        java_path = os.path.join(td, "SubProgram.java")
        if r.returncode != 0 or not os.path.exists(java_path):
            fail("android target writes SubProgram.java", f"rc={r.returncode} err={r.stderr}")
        else:
            jtxt = open(java_path).read()
            if "class SubProgram" in jtxt and "square(" in jtxt and "MainActivity" not in jtxt:
                ok("android target emits real SubProgram.java")
            else:
                fail("android target emits real SubProgram.java", "looks like stub or missing square()")

        # iOS target writes app.swift with real logic (not stub)
        r = run([SUB, sb, "ios"], cwd=td)
        swift_path = os.path.join(td, "app.swift")
        if r.returncode != 0 or not os.path.exists(swift_path):
            fail("ios target writes app.swift", f"rc={r.returncode} err={r.stderr}")
        else:
            stxt = open(swift_path).read()
            if "func square(" in stxt and "UIViewController" not in stxt:
                ok("ios target emits real Swift code")
            else:
                fail("ios target emits real Swift code", "looks like stub or missing func square()")


def main():
    if not os.path.exists(SUB) or not os.path.exists(SUBI):
        print("Error: ./sub and ./subi must be built first (`make all`).")
        return 2
    test_assembly()
    test_css()
    test_typescript()
    test_platform_targets()
    print(f"\nSummary: {passed} passed, {failed} failed, {skipped} skipped")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
