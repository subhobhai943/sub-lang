#!/usr/bin/env python3
"""
Assertion-based regression tests for the SUB toolchain.

Runs a small set of canonical .sb programs through all three tools
(sub, subc, subi) and checks that their *actual program output* matches
an expected value, not just that the tool exited 0. Each tool mixes its
own banner/log lines into stdout ahead of the program's own output, so
program output is checked as a suffix of what the tool printed.
"""
import os
import subprocess
import sys
import time

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
ROOT_DIR = os.path.dirname(SCRIPT_DIR)
EXAMPLES_DIR = os.path.join(ROOT_DIR, "examples")

EXE = ".exe" if sys.platform == "win32" else ""
SUB = os.path.join(ROOT_DIR, "sub" + EXE)
SUBC = os.path.join(ROOT_DIR, "subc" + EXE)
SUBI = os.path.join(ROOT_DIR, "subi" + EXE)


def fizzbuzz_output():
    lines = []
    for i in range(1, 31):
        if i % 15 == 0:
            lines.append("FizzBuzz")
        elif i % 3 == 0:
            lines.append("Fizz")
        elif i % 5 == 0:
            lines.append("Buzz")
        else:
            lines.append(str(i))
    return "\n".join(lines)


def fibonacci_output():
    def fib(n):
        return n if n <= 1 else fib(n - 1) + fib(n - 2)
    return "\n".join(str(fib(i)) for i in range(10))


FIXTURES = [
    ("hello_native.sb", "Hello, World\nSUB Language - Simple Universal Builder\n30"),
    ("fizzbuzz.sb", fizzbuzz_output()),
    ("fibonacci.sb", fibonacci_output()),
    # A class program that used to die with "undefined variable 'Point'"
    # through subi and segfault through subc's C backend. The c++ target
    # honestly refuses it (see the SKIP in the cpp step).
    ("../tests/test_class.sb", "10\n20"),
]


failures = []

# GitHub Actions renders ::error:: lines as annotations, which are visible
# on the run without downloading the log - downloading a log needs
# repository admin, so on this repo a failure otherwise reports nothing but
# "exit code 1".
ANNOTATE = bool(os.environ.get("GITHUB_ACTIONS"))


def fail(label, detail=""):
    """Record a failure, print it, and annotate it when running in CI."""
    print(f"  FAIL {label}")
    if detail:
        for line in str(detail).strip().splitlines():
            print(f"       {line}")
    failures.append(label)
    if ANNOTATE:
        flat = " ".join(str(detail).split())[:800]
        print(f"::error::{label}{': ' + flat if flat else ''}")


def check_suffix(actual, expected, label):
    if actual.rstrip("\n").endswith(expected.rstrip("\n")):
        print(f"  OK   {label}")
        return True
    fail(label, f"expected (suffix): {expected!r} | actual: {actual!r}")
    return False


def run(cmd, cwd=None):
    try:
        result = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT, text=True,
                                 encoding="utf-8", errors="replace", timeout=30)
        # On Windows the C runtime writes "\n" as "\r\n", so every expected
        # value in this file - written with "\n" - failed to match even when
        # the program was correct. The line ending is not part of what the
        # program means, so it is normalised away rather than duplicated
        # into every fixture.
        return result.returncode, result.stdout.replace("\r\n", "\n")
    except (subprocess.TimeoutExpired, OSError) as e:
        return 1, str(e)


def tool_available(name):
    """which() alone isn't reliable on Windows: python3/python often resolve
    to a Microsoft Store "App Execution Alias" stub that's on PATH but exits
    non-zero without actually running anything. Confirm the tool actually
    executes before relying on it."""
    from shutil import which
    if which(name) is None:
        return False
    try:
        rc, _ = run([name, "--version"])
        return rc == 0
    except OSError:
        return False


def first_available_tool(env_var, candidates):
    env_val = os.environ.get(env_var)
    if env_val and tool_available(env_val):
        return env_val
    for c in candidates:
        if tool_available(c):
            return c
    return None


CC_BIN = first_available_tool("CC", ("gcc", "cc", "clang"))
CXX_BIN = first_available_tool("CXX", ("g++", "c++", "clang++"))


def test_interpreter(sb_file, expected):
    rc, out = run([SUBI, sb_file])
    label = f"subi: {os.path.basename(sb_file)}"
    if rc != 0:
        fail(label, f"exit {rc}: {out}")
        return
    check_suffix(out, expected, label)


def test_native_compile(sb_file, expected):
    label = f"subc: {os.path.basename(sb_file)}"
    if not CC_BIN:
        print(f"  SKIP {label} (C compiler not found)")
        return
    out_name = os.path.join(ROOT_DIR, "_regtest_bin")
    rc, out = run([SUBC, sb_file, "-o", out_name])
    if rc != 0:
        fail(label, f"compile exit {rc}: {out}")
        return
    bin_path = out_name + EXE
    if not os.path.exists(bin_path):
        fail(label, f"binary not produced: {bin_path}")
        return
    rc, run_out = run([bin_path])
    os.remove(bin_path)
    c_file = out_name + ".c"
    if os.path.exists(c_file):
        os.remove(c_file)
    if rc != 0:
        fail(label, f"run exit {rc}: {run_out}")
        return
    check_suffix(run_out, expected, label)


def test_transpile_and_run(sb_file, expected, lang, ext, runner):
    label = f"sub {lang}: {os.path.basename(sb_file)}"
    stem = os.path.splitext(os.path.basename(sb_file))[0]
    out_file = os.path.join(ROOT_DIR, stem + ext)
    rc, out = run([SUB, sb_file, lang])
    if rc != 0 or not os.path.exists(out_file):
        fail(label, f"transpile failed, exit {rc}: {out}")
        return
    if runner is None or not tool_available(runner[0]):
        print(f"  SKIP {label} (transpiled OK; runtime '{runner[0] if runner else '?'}' not available)")
        os.remove(out_file)
        return
    rc, run_out = run(runner + [out_file])
    os.remove(out_file)
    if rc != 0:
        fail(label, f"run exit {rc}: {run_out}")
        return
    check_suffix(run_out, expected, label)


def free_port():
    """A port the kernel guarantees is free right now."""
    import socket
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def run_net_checks():
    """Run tests/test_net.sb.in against freshly started local servers.

    Returns a list of (label, ok, detail). The generated program and the
    servers live in one temp directory; net_download writes there, so the
    final net_fetch reads the downloaded file back through the server -
    which only works if the download really happened.
    """
    import subprocess, tempfile, threading, http.server, functools, shutil

    results = []

    # The hosted macOS runners drop incoming loopback connections (their
    # pf/stealth firewall sits on 127.0.0.1 too), so a listener started in
    # the test never answers a connect() from the built binary - exit 70
    # there is the runner, not the language. Linux CI covers every net
    # path end to end; on macOS the check reports SKIP instead of a lie.
    if sys.platform == "darwin":
        return [("test_net.sb (all backends)", None,
                 "loopback blocked by hosted macOS runners; covered on Linux")]

    # net_fetch/net_post are POSIX-socket builtins: the Windows builds
    # compile them to a stub that raises the documented runtime error, so
    # a failing connect() on Windows means the stub worked. The stub text
    # is asserted instead of the whole loopback flow.
    if sys.platform == "win32":
        results = []
        workdir = tempfile.mkdtemp(prefix="sub_net_stub_")
        with open(os.path.join(SCRIPT_DIR, "test_net.sb.in")) as f:
            prog = f.read().replace("__PORT_FILE__", "1").replace("__PORT_ECHO__", "2")
        sb_path = os.path.join(workdir, "test_net.sb")
        with open(sb_path, "w") as f:
            f.write(prog)
        rc, out = run([SUBI, sb_path], cwd=workdir)
        ok = rc != 0 and "not supported" in out
        results.append(("subi: net stub on Windows", ok,
                        f"exit {rc}: {out[:200]}"))
        return results

    workdir = tempfile.mkdtemp(prefix="sub_net_test_")
    port_file, port_echo = free_port(), free_port()
    shutil.copy(os.path.join(SCRIPT_DIR, "net_echo_server.py"), workdir)
    with open(os.path.join(workdir, "data.txt"), "w") as f:
        f.write("hello from sub-lang net test")

    # Generate the program with the real ports.
    with open(os.path.join(SCRIPT_DIR, "test_net.sb.in")) as f:
        prog = f.read()
    prog = prog.replace("__PORT_FILE__", str(port_file)).replace("__PORT_ECHO__", str(port_echo))
    sb_path = os.path.join(workdir, "test_net.sb")
    with open(sb_path, "w") as f:
        f.write(prog)

    expected = ("hello from sub-lang net test\n"
                "ECHO:ping-123\n"
                "28\n"
                "hello from sub-lang net test")

    # File server: serves the workdir, so out.txt becomes fetchable.
    handler = functools.partial(http.server.SimpleHTTPRequestHandler,
                                directory=workdir)
    httpd_files = http.server.ThreadingHTTPServer(("127.0.0.1", port_file), handler)
    threading.Thread(target=httpd_files.serve_forever, daemon=True).start()

    # Echo server: same process, different thread.
    sys.path.insert(0, workdir)
    import importlib
    netmod_dir = os.path.join(workdir, "net_echo_server.py")
    # run the echo server in-process via its handler class instead
    import http.server as _hs
    class EchoHandler(_hs.BaseHTTPRequestHandler):
        def _reply(self):
            n = int(self.headers.get('Content-Length', 0) or 0)
            data = self.rfile.read(n) if n else b''
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b'ECHO:' + data)
        do_GET = do_POST = do_PUT = _reply
        def log_message(self, *args): pass
    httpd_echo = _hs.ThreadingHTTPServer(("127.0.0.1", port_echo), EchoHandler)
    threading.Thread(target=httpd_echo.serve_forever, daemon=True).start()

    try:
        # interpreter
        rc, out = run([SUBI, sb_path], cwd=workdir)
        results.append(("subi: test_net.sb", rc == 0 and out.rstrip("\n").endswith(expected), f"exit {rc}: {out[:400]}"))
        # subc (default: machine code, auto-falls back to C for net builtins)
        if CC_BIN:
            exe = os.path.join(workdir, "net_compiled")
            rc, out = run([SUBC, sb_path, "-o", exe], cwd=workdir)
            if rc != 0:
                results.append(("subc: test_net.sb", False, f"compile exit {rc}: {out[:400]}"))
            else:
                rc, out = run([exe + EXE], cwd=workdir)
                results.append(("subc: test_net.sb", rc == 0 and out.rstrip("\n").endswith(expected), f"exit {rc}: {out[:400]}"))
        # transpilers: python and javascript
        for lang, ext, runner in (("python", ".py", ["python3"]), ("js", ".js", ["node"])):
            if not tool_available(runner[0]):
                results.append((f"sub {lang}: test_net.sb", None, "runtime not available"))
                continue
            out_file = os.path.join(workdir, "test_net" + ext)
            rc, out = run([SUB, sb_path, lang], cwd=workdir)
            if rc != 0 or not os.path.exists(out_file):
                results.append((f"sub {lang}: test_net.sb", False, f"transpile exit {rc}: {out[:400]}"))
                continue
            rc, out = run(runner + [out_file], cwd=workdir)
            results.append((f"sub {lang}: test_net.sb", rc == 0 and out.rstrip("\n").endswith(expected), f"exit {rc}: {out[:400]}"))
    finally:
        httpd_files.shutdown()
        httpd_echo.shutdown()
        shutil.rmtree(workdir, ignore_errors=True)
    return results


def main():
    missing = [p for p in (SUB, SUBC, SUBI) if not os.path.exists(p)]
    if missing:
        # Name the ones that are missing. "sub/subc/subi not found" does not
        # say whether the build failed, whether the .exe suffix was expected,
        # or which of the three is absent.
        msg = ("not found: %s (looked next to %s; run `make all` first)"
               % (", ".join(os.path.basename(m) for m in missing), ROOT_DIR))
        print("Error: " + msg)
        if ANNOTATE:
            print(f"::error::{msg}")
        sys.exit(1)

    for fname, expected in FIXTURES:
        sb_file = os.path.join(EXAMPLES_DIR, fname)
        print(f"\n=== {fname} ===")
        test_interpreter(sb_file, expected)
        test_native_compile(sb_file, expected)
        test_transpile_and_run(sb_file, expected, "python", ".py", ["python3"])
        test_transpile_and_run(sb_file, expected, "js", ".js", ["node"])
        # C++ needs a compile step first, so it's handled separately below
        # rather than through test_transpile_and_run's single-runner shape.
        stem = os.path.splitext(fname)[0]
        if CXX_BIN:
            label = f"sub cpp(compiled): {fname}"
            rc, out = run([SUB, sb_file, "cpp"])
            cpp_file = os.path.join(ROOT_DIR, stem + ".cpp")
            if "not supported by the" in out and "transpiler" in out:
                # Honest refusal: the c++ target cannot express this
                # construct and says so. Nothing to test there.
                print(f"  SKIP {label} ({' '.join(l for l in out.splitlines() if 'not supported' in l)[:60]})")
            elif rc == 0 and os.path.exists(cpp_file):
                bin_path = os.path.join(ROOT_DIR, stem + "_cpp" + EXE)
                rc, out = run([CXX_BIN, cpp_file, "-o", bin_path])
                if rc == 0 and os.path.exists(bin_path):
                    rc, run_out = run([bin_path])
                    check_suffix(run_out, expected, label)
                    os.remove(bin_path)
                else:
                    fail(label, f"{CXX_BIN} compile failed: {out}")
            else:
                fail(label, f"transpile failed: {out}")
            if os.path.exists(cpp_file):
                os.remove(cpp_file)
        else:
            print(f"  SKIP sub cpp(compiled): {fname} (C++ compiler not found)")

    # --- Special-purpose checks ---

    print("\n=== value provenance (why) ===")
    why_file = os.path.join(SCRIPT_DIR, "test_why.sb")
    rc, out = run([SUBI, why_file])
    if rc != 0:
        fail("subi: test_why.sb", f"exit {rc}: {out}")
    elif ("c = 25" in out and "double(a)" in out and
          "x * 2" in out and out.rstrip().splitlines()[-1].isdigit()):
        print("  OK   subi: test_why.sb")
    else:
        fail("subi: test_why.sb", f"unexpected output: {out}")

    rc, out = run([SUBC, why_file, "--via-c",
                   "-o", os.path.join(ROOT_DIR, "_why_rejected")])
    if rc != 0 and "C backend cannot preserve runtime value history" in out:
        print("  OK   subc rejects unsupported why")
    else:
        fail("subc rejects unsupported why", f"exit {rc}: {out}")

    edges_file = os.path.join(SCRIPT_DIR, "test_why_edges.sb")
    rc, out = run([SUBI, edges_file])
    if (rc == 0 and "fact(i)" in out and "n * fact(n - 1)" in out and
            "(no history)" in out):
        print("  OK   subi: why loops, branches, recursion, and no history")
    else:
        fail("subi: why edge cases", f"exit {rc}: {out}")

    input_file = os.path.join(SCRIPT_DIR, "test_why_input.sb")
    try:
        proc = subprocess.run([SUBI, input_file], input="5\n",
                              stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True,
                              timeout=30)
        out = proc.stdout
        if proc.returncode == 0 and "input() = 5" in out and "runtime" in out:
            print("  OK   subi: why runtime input")
        else:
            fail("subi: why runtime input",
                 f"exit {proc.returncode}: {out}")
    except (subprocess.TimeoutExpired, OSError) as e:
        fail("subi: why runtime input", str(e))

    # 64-bit integer precision. int+int used to go through a double, so
    # 2**53 + 1 rounded to 2**53 through subi while the native backend kept
    # the exact value. Only the interpreter and subc are int64-native here;
    # the JS target genuinely cannot represent this value, which is why it
    # is not a plain FIXTURE.
    print("\n=== int64 precision ===")
    sb_file = os.path.join(SCRIPT_DIR, "test_int64.sb")
    expected = "9007199254740993\n4611686018427387905"
    test_interpreter(sb_file, expected)
    if CC_BIN:
        out_name = os.path.join(ROOT_DIR, "_regtest_i64")
        label = "subc (via C): test_int64.sb"
        rc, out = run([SUBC, sb_file, "--via-c", "-o", out_name])
        if rc == 0 and os.path.exists(out_name + EXE):
            rc, run_out = run([out_name + EXE])
            os.remove(out_name + EXE)
            if rc != 0:
                fail(label, f"run exit {rc}: {run_out}")
            else:
                check_suffix(run_out, expected, label)
        else:
            fail(label, f"compile exit {rc}: {out}")
    # and the machine-code backend with no compiler involved at all
    label = "subc (machine code): test_int64.sb"
    out_name = os.path.join(ROOT_DIR, "_regtest_i64n")
    rc, out = run([SUBC, sb_file, "--native", "-o", out_name])
    if rc == 0 and os.path.exists(out_name + EXE):
        rc, run_out = run([out_name + EXE])
        os.remove(out_name + EXE)
        if rc != 0:
            fail(label, f"run exit {rc}: {run_out}")
        else:
            check_suffix(run_out, expected, label)
    elif "not available for this host" not in out:
        fail(label, f"compile exit {rc}: {out}")

    # --- Networking: net_fetch / net_post / net_download ---
    # Starts its own servers on loopback (an http.server for files and a
    # tiny echo handler for POST), so the check is offline-safe: nothing
    # leaves the machine, and both servers die with the test.
    print("\n=== networking (local servers on 127.0.0.1) ===")
    net_results = run_net_checks()
    for label, ok, detail in net_results:
        if ok is None:
            print(f"  SKIP {label} ({detail})")
        elif ok:
            print(f"  OK   {label}")
        else:
            fail(label, detail)

    print("\n=== system builtins (interpreter reference) ===")
    system_file = os.path.join(SCRIPT_DIR, "test_system_builtins.sb")
    rc, out = run([SUBI, system_file], cwd=ROOT_DIR)
    expected = "onetwo\ntrue\ntrue\na.txt\ntrue\n0\nsystem-exec"
    if rc == 0 and out.rstrip() == expected:
        print("  OK   subi: test_system_builtins.sb")
    else:
        fail("subi: test_system_builtins.sb",
             f"exit {rc}: {out}")

    package_file = os.path.join(SCRIPT_DIR, "test_package_stdlib.sb")
    rc, out = run([SUBI, package_file], cwd=ROOT_DIR)
    expected_hashes = (
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\n"
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
    )
    if rc == 0 and expected_hashes in out and '{"name":"sub","items":[1,true,null]}' in out:
        print("  OK   subi: package stdlib modules")
    else:
        fail("subi: package stdlib modules", f"exit {rc}: {out}")

    extended_stdlib_file = os.path.join(SCRIPT_DIR, "test_stdlib_extended.sb")
    rc, out = run([SUBI, extended_stdlib_file], cwd=ROOT_DIR)
    if rc == 0 and "0 failed" in out:
        print("  OK   subi: extended stdlib modules")
    else:
        fail("subi: extended stdlib modules", f"exit {rc}: {out}")

    gc_file = os.path.join(SCRIPT_DIR, "test_gc.sb")
    rc, out = run([SUBI, gc_file], cwd=ROOT_DIR)
    if rc == 0 and "GC_TESTS_OK" in out:
        print("  OK   subi: cycle-collecting GC")
    else:
        fail("subi: cycle-collecting GC", f"exit {rc}: {out}")

    fast_file = os.path.join(SCRIPT_DIR, "test_fast_kernels.sb")
    rc, out = run([SUBI, fast_file], cwd=ROOT_DIR)
    if rc == 0 and "FAST_KERNELS_OK:" in out:
        print("  OK   subi: fast runtime kernels")
    else:
        fail("subi: fast runtime kernels", f"exit {rc}: {out}")

    unique_file = os.path.join(SCRIPT_DIR, "test_unique_features.sb")
    rc, out = run([SUBI, unique_file], cwd=ROOT_DIR)
    if rc == 0 and "UNIQUE_FEATURES_OK" in out:
        print("  OK   subi: unique reversible state features (tx/guard/diff/timeline/freeze/fingerprint)")
    else:
        fail("subi: unique reversible state features", f"exit {rc}: {out}")

    polyglot_file = os.path.join(SCRIPT_DIR, "test_polyglot_bridge.sb")
    if tool_available("python3") and tool_available("node") and CC_BIN and os.name != "nt":
        rc, out = run([SUBI, polyglot_file], cwd=ROOT_DIR)
        if rc == 0 and "POLYGLOT_BRIDGE_OK:" in out:
            print("  OK   subi: universal polyglot bridge (Python + Node.js + Native C/Rust FFI)")
        else:
            fail("subi: universal polyglot bridge", f"exit {rc}: {out}")
    else:
        print("  SKIP subi: universal polyglot bridge (requires python3, node, C compiler on POSIX)")

    # Independent SHA-256 vector. Generate the input here rather than
    # committing a megabyte fixture or building it with quadratic SUB
    # concatenation.
    import hashlib
    million_hash = hashlib.sha256(b"a" * 1000000).hexdigest()
    million_sb = os.path.join(SCRIPT_DIR, "_sha256_million.sb")
    with open(million_sb, "w") as f:
        f.write('println(sha256("' + ("a" * 1000000) + '"))\n')
    try:
        rc, out = run([SUBI, million_sb], cwd=ROOT_DIR)
        if rc == 0 and out.rstrip().endswith(million_hash):
            print("  OK   subi: SHA-256 one-million-'a' vector")
        else:
            fail("subi: SHA-256 one-million-'a' vector",
                 f"exit {rc}: {out[-200:]}")
        if CC_BIN:
            out_name = os.path.join(ROOT_DIR, "_sha256_million")
            rc, out = run([SUBC, million_sb, "--via-c", "-o", out_name])
            binary = out_name + EXE
            if rc == 0 and os.path.exists(binary):
                run_rc, run_out = run([binary])
                if run_rc == 0 and run_out.rstrip().endswith(million_hash):
                    print("  OK   subc: SHA-256 one-million-'a' vector")
                else:
                    fail("subc: SHA-256 one-million-'a' vector",
                         f"exit {run_rc}: {run_out[-200:]}")
                os.remove(binary)
            else:
                fail("subc: SHA-256 one-million-'a' vector",
                     f"compile exit {rc}: {out[-400:]}")
            c_file = out_name + ".c"
            if os.path.exists(c_file):
                os.remove(c_file)
    finally:
        if os.path.exists(million_sb):
            os.remove(million_sb)

    bad_json = os.path.join(SCRIPT_DIR, "_bad_json.sb")
    bad_semver = os.path.join(SCRIPT_DIR, "_bad_semver.sb")
    try:
        with open(bad_json, "w") as f:
            f.write('import "json"\njson_parse("{")\n')
        with open(bad_semver, "w") as f:
            f.write('import "semver"\nsemver_parse("1.x.0")\n')
        rc, out = run([SUBI, bad_json], cwd=ROOT_DIR)
        if rc == 70 and "json syntax error" in out:
            print("  OK   subi: bad JSON reports position")
        else:
            fail("subi: bad JSON", f"exit {rc}: {out}")
        rc, out = run([SUBI, bad_semver], cwd=ROOT_DIR)
        if rc == 70 and "semver: invalid version" in out:
            print("  OK   subi: bad semver reports input")
        else:
            fail("subi: bad semver", f"exit {rc}: {out}")
    finally:
        for path in (bad_json, bad_semver):
            if os.path.exists(path):
                os.remove(path)

    # --- Compile-time regression: a generated 1000-function program must
    # compile in a few seconds. The old inference passes were cubic in the
    # number of functions; this test guards that against regressions.
    print("\n=== compile-time regression (1000 functions) ===")
    lines = [
        "fn f%d(a, b) { let x = a*%d+b; if x > 100 { return x - 1 } return x + 1 }"
        % (k, k)
        for k in range(1000)
    ]
    lines.append("println(f999(1, 2))")
    perf_file = os.path.join(SCRIPT_DIR, "_perf_regression.sb")
    with open(perf_file, "w") as f:
        f.write("\n".join(lines) + "\n")
    out_name = os.path.join(ROOT_DIR, "_perf_regression")
    bin_path = out_name + EXE
    try:
        start = time.time()
        rc, out = run([SUBC, perf_file, "-o", out_name])
        elapsed = time.time() - start
        if rc != 0:
            fail("subc: 1000-function program", f"compile exit {rc}: {out}")
        elif elapsed > 3.0:
            fail("subc: 1000-function program",
                 f"compiled in {elapsed:.2f}s (limit 3s)")
        else:
            print(f"  OK   subc: 1000-function program compiled in {elapsed:.2f}s")
        if os.path.exists(bin_path):
            rc, run_out = run([bin_path])
            os.remove(bin_path)
            if rc != 0:
                fail("subc: 1000-function program run", f"exit {rc}: {run_out}")
            elif run_out.rstrip("\n") != "1000":
                fail("subc: 1000-function program run",
                     f"expected 1000, got {run_out!r}")
            else:
                print("  OK   subc: 1000-function program prints 1000")
        c_file = out_name + ".c"
        if os.path.exists(c_file):
            os.remove(c_file)
    finally:
        if os.path.exists(perf_file):
            os.remove(perf_file)

    print(f"\n{'='*40}")
    if failures:
        print(f"{len(failures)} check(s) failed:")
        for f in failures:
            print(f"  - {f}")
        sys.exit(1)
    print("All checks passed.")
    sys.exit(0)


if __name__ == "__main__":
    main()
