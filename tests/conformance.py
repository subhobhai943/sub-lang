#!/usr/bin/env python3
"""
SUB cross-backend conformance harness.

The interpreter (`subi`) is the reference implementation. For each program in
tests/conformance/, this runs the interpreter, then transpiles the same program
to every target language whose toolchain is installed, builds and runs it, and
diffs the output against the reference.

That is the only way to catch the class of bug where a program silently means
something different depending on which backend you ran it through.

Usage:
    python3 tests/conformance.py            # every target available
    python3 tests/conformance.py python c   # only these targets
"""

import os
import platform
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CASES = os.path.join(ROOT, "tests", "conformance")

# The Makefile builds sub.exe / subi.exe / subc.exe on Windows, and a linker
# asked for `-o foo` there produces foo.exe. Both have to be spelled the way
# the platform actually names them or the harness cannot find what it built.
EXE = ".exe" if os.name == "nt" else ""

SUB = os.path.join(ROOT, "sub" + EXE)
SUBI = os.path.join(ROOT, "subi" + EXE)
SUBC = os.path.join(ROOT, "subc" + EXE)

# Per-step limit. kotlinc starts a JVM and takes well over half a minute on
# a cold run, so a target may raise it; everything else is fast enough that
# 30s means "hung" rather than "busy".
TIMEOUT = 30

# GitHub Actions renders ::error:: lines as annotations, which are readable
# on the run itself; downloading a workflow log needs repository admin.
ANNOTATE = bool(os.environ.get("GITHUB_ACTIONS"))


def have(tool):
    """A target with no `need` has no external dependency at all."""
    return tool is None or shutil.which(tool) is not None


# target -> (generated file extension, how to build, how to run)
# `build` is a list of argv templates run in order; {src} and {exe} are filled in.
# `subc` is not a transpile target - it compiles straight to a native binary -
# but it is a third implementation of the language and deserves the same
# check, so it is handled specially in check() below.
#
# subc has two backends and they are checked separately:
#   native   - subc emits x86-64 machine code and writes the ELF itself.
#              Nothing else is installed or invoked, which is the whole point,
#              so this target declares no toolchain requirement.
#   native-c - subc emits C and hands it to the host compiler. Still the
#              supported path on hosts the machine-code backend does not
#              target, so it stays under test.
NATIVE = "native"
NATIVE_C = "native-c"

def _node_strips_types():
    if not shutil.which("node"):
        return False
    try:
        p = subprocess.run(
            ["node", "--experimental-strip-types", "-e", "const x: number = 1;"],
            capture_output=True, text=True, timeout=5
        )
        return p.returncode == 0
    except Exception:
        return False


def _is_x64_linux():
    return (platform.system() == "Linux" and
            platform.machine().lower() in ("x86_64", "amd64"))


_TS_SPEC = (
    dict(ext="ts", need="tsc",
         build=[["tsc", "--target", "es2022", "--module", "commonjs", "{src}"]],
         run=["node", "{stem}.js"])
    if shutil.which("tsc")
    else dict(ext="ts", need=("node" if _node_strips_types() else "tsc"),
              build=[],
              run=["node", "--experimental-strip-types", "{src}"])
)

_CC = (
    os.environ.get("CC")
    or shutil.which("gcc")
    or shutil.which("cc")
    or shutil.which("clang")
    or "cc"
)
_CXX = (
    os.environ.get("CXX")
    or shutil.which("g++")
    or shutil.which("c++")
    or shutil.which("clang++")
    or "c++"
)

TARGETS = {
    NATIVE:       dict(ext=None,    need=None,      build=[], run=[]),
    NATIVE_C:     dict(ext=None,    need=_CC,       build=[], run=[]),
    "python":     dict(ext="py",    need="python3", build=[], run=["python3", "{src}"]),
    "javascript": dict(ext="js",    need="node",    build=[], run=["node", "{src}"]),
    "typescript": _TS_SPEC,
    "ruby":       dict(ext="rb",    need="ruby",    build=[], run=["ruby", "{src}"]),
    "c":          dict(ext="c",     need=_CC,
                       build=[[_CC, "-o", "{exe}", "{src}", "-lm"]],
                       run=["{exe}"]),
    "cpp":        dict(ext="cpp",   need=_CXX,
                       build=[[_CXX, "-std=c++17", "-o", "{exe}", "{src}"]],
                       run=["{exe}"]),
    "assembly":   dict(ext="s",     need=(_CC if _is_x64_linux() else "__x64_linux_only__"),
                       build=[[_CC, "-o", "{exe}", "{src}", "-lm"]],
                       run=["{exe}"]),
    "rust":       dict(ext="rs",    need="rustc",
                       build=[["rustc", "-A", "warnings", "-o", "{exe}", "{src}"]],
                       run=["{exe}"]),
    "go":         dict(ext="go",    need="go",
                       build=[["go", "build", "-o", "{exe}", "{src}"]],
                       run=["{exe}"]),
    "java":       dict(ext="java",  need="java",
                       build=[], run=["java", "{src}"]),
    "swift":      dict(ext="swift", need="swiftc", timeout=120,
                       build=[["swiftc", "-o", "{exe}", "{src}"]],
                       run=["{exe}"]),
    "kotlin":     dict(ext="kt",    need="kotlinc", timeout=300,
                       build=[["kotlinc", "{src}", "-include-runtime", "-d", "{exe}.jar"]],
                       run=["java", "-jar", "{exe}.jar"]),
}


def first_errors(text, limit=600):
    """The lines that say `error`, falling back to the head of the output.

    A compiler often emits warnings before the error that actually stopped it,
    and truncating the raw text put the warnings in the report and left the
    error out - which is exactly backwards for the reader.
    """
    text = (text or "").strip()
    if not text:
        return "(no output)"
    errs = [ln for ln in text.splitlines() if "error" in ln.lower()]
    return ("\n".join(errs) if errs else text)[:limit]


def run(argv, cwd, timeout=TIMEOUT):
    try:
        # encoding is explicit: on Windows text=True decodes with the
        # locale codec, and a compiler that emits a byte cp1252 has no
        # mapping for killed the run with a UnicodeDecodeError rather than
        # reporting a failing case.
        p = subprocess.run(argv, cwd=cwd, capture_output=True, text=True,
                           encoding="utf-8", errors="replace",
                           timeout=timeout)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -1, "", "timed out after %ds" % timeout
    except OSError as e:
        return -1, "", str(e)


def normalize(text):
    """Compare on meaningful content only: trailing whitespace and a trailing
    newline are not semantic differences between language runtimes."""
    return [ln.rstrip() for ln in text.strip().splitlines()]


def compare(got, rc, want, want_rc, err):
    """Both what the program printed and how it exited have to match."""
    if normalize(got) != normalize(want):
        return "fail", "output differs\n    expected: %r\n    actual:   %r" % (
            normalize(want)[:6], normalize(got)[:6])
    if rc != want_rc:
        return "fail", "exit status %s, interpreter exits %s%s" % (
            rc, want_rc, (": " + err.strip()[:160]) if err.strip() else "")
    return "pass", ""


def check(case, target, spec, workdir):
    """Returns (status, detail). status is 'pass', 'fail', or 'skip'."""
    name = os.path.splitext(os.path.basename(case))[0]

    # The interpreter defines both what a program prints and how it ends, so
    # a program that stops with a runtime error is a legitimate case: every
    # backend has to agree on the error too, not just on the output before
    # it. Only a failure to start at all is a reason to skip.
    want_rc, want, err = run([SUBI, case], ROOT)
    if want_rc < 0:
        return "skip", "interpreter did not run: %s" % (err.strip() or want_rc)

    if target in (NATIVE, NATIVE_C):
        # The full-featured x86-64 machine-code backend targets Linux ELF64
        # and Windows PE32+ (.exe) directly with zero external compiler/linker.
        is_x64 = platform.machine().lower() in ("x86_64", "amd64")
        if target == NATIVE and not (
            platform.system() in ("Linux", "Windows") and is_x64
        ):
            return "skip", "machine-code backend does not target this host"
        flag = "--native" if target == NATIVE else "--via-c"
        exe = os.path.join(workdir, name + "_" + target.replace("-", "_"))
        rc, out, err = run([SUBC, case, flag, "-o", exe], workdir)
        if rc != 0:
            blob = (err or "") + (out or "")
            # The machine-code backend targets x86-64 Linux; elsewhere there
            # is nothing to test rather than something to fail.
            if target == NATIVE and "not available for this host" in blob:
                return "skip", "machine-code backend does not target this host"
            return "fail", "subc failed: %s" % first_errors(err or out)
        rc, got, err = run([exe + EXE], workdir)
        return compare(got, rc, want, want_rc, err)

    rc, _, err = run([SUB, case, target], workdir)
    if rc != 0:
        # Some constructs are a language-level fit for only some targets:
        # objects and classes transpile to python, javascript and ruby, but
        # are refused (clearly, at transpile time) by the statically typed
        # targets. A target that says so up front has nothing to test.
        if "not supported by the" in (err or "") and "transpiler" in (err or ""):
            return "skip", "target does not support this construct"
        return "fail", "transpile failed: %s" % first_errors(err)

    # The transpiler names output after the input file, except Java, which must
    # match its public class name.
    src = "SubProgram.java" if target == "java" else "%s.%s" % (name, spec["ext"])
    if not os.path.exists(os.path.join(workdir, src)):
        return "fail", "expected generated file %s, none produced" % src

    stem = os.path.splitext(src)[0]
    exe = os.path.join(workdir, "%s_%s_bin" % (name, target))
    limit = spec.get("timeout", TIMEOUT)
    for step in spec["build"]:
        argv = [a.format(src=src, stem=stem, exe=exe) for a in step]
        rc, out, err = run(argv, workdir, limit)
        if rc != 0:
            return "fail", "build failed: %s" % first_errors(err or out)

    argv = [a.format(src=src, stem=stem, exe=exe + EXE if a == "{exe}" else exe)
            for a in spec["run"]]
    rc, got, err = run(argv, workdir, limit)
    return compare(got, rc, want, want_rc, err)


def main():
    wanted = sys.argv[1:] or list(TARGETS)
    unknown = [t for t in wanted if t not in TARGETS]
    if unknown:
        print("unknown target(s): %s" % ", ".join(unknown))
        return 2

    for binary in (SUB, SUBI, SUBC):
        if not os.path.exists(binary):
            print("missing %s - run `make` first" % binary)
            return 2

    if not os.path.isdir(CASES):
        print("no conformance cases at %s" % CASES)
        return 2

    cases = sorted(os.path.join(CASES, f)
                   for f in os.listdir(CASES) if f.endswith(".sb"))
    if not cases:
        print("no .sb cases in %s" % CASES)
        return 2

    active, missing = [], []
    for t in wanted:
        (active if have(TARGETS[t]["need"]) else missing).append(t)

    if missing:
        print("skipping (toolchain not installed): %s\n" % ", ".join(missing))

    failures, skipped, passed = [], [], 0
    for case in cases:
        name = os.path.basename(case)
        print(name)
        for target in active:
            with tempfile.TemporaryDirectory() as workdir:
                shutil.copy(case, workdir)
                local = os.path.join(workdir, os.path.basename(case))
                status, detail = check(local, target, TARGETS[target], workdir)
            mark = {"pass": "  ok  ", "fail": " FAIL ", "skip": " skip "}[status]
            print("  [%s] %-11s %s" % (mark, target, detail))
            if status == "fail":
                failures.append((name, target, detail))
                if ANNOTATE:
                    flat = " ".join(detail.split())[:1200]
                    print("::error::%s [%s] %s" % (name, target, flat))
            elif status == "skip":
                skipped.append((name, target, detail))
            else:
                passed += 1
        print()

    total = len(cases) * len(active)
    print("=" * 62)
    print("%d passed, %d failed, %d skipped (of %d)"
          % (passed, len(failures), len(skipped), total))
    if failures:
        return 1
    # A run where nothing actually executed is not a green run.
    if passed == 0:
        print("nothing ran - treating as failure")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
