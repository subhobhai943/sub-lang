#!/usr/bin/env python3
"""
End-to-end tests for SUB's global & local package system across:
  - Native SUB (.sb) single-file & directory packages (subi, subc --native, subc --via-c)
  - Local overrides Global precedence
  - Global Python packages ($SUB_HOME/python_site)
  - Global Node.js/JS packages ($SUB_HOME/js/node_modules, both CommonJS & ESM)
  - Global Native C shared libraries (`sub install -g c:...`)
  - Global Rust cdylib packages ($SUB_HOME/rust/<crate>)
  - `sub packages` / `sub install list` and `sub uninstall -g`
  - Path traversal & shell injection rejection
"""

import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SUB = os.path.join(ROOT, "sub")
SUBC = os.path.join(ROOT, "subc")
SUBI = os.path.join(ROOT, "subi")


def run(cmd, cwd, env, check=True):
    return subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, check=check)


def main():
    print("Running global & local package system test suite...")
    with tempfile.TemporaryDirectory() as td:
        sub_home = os.path.join(td, "global_sub_home")
        src_dir = os.path.join(td, "pkg_sources")
        work_a = os.path.join(td, "project_a")
        work_b = os.path.join(td, "project_b")
        for d in (src_dir, work_a, work_b):
            os.makedirs(d)

        env = os.environ.copy()
        env["SUB_HOME"] = sub_home

        # ------------------------------------------------------------------
        # 1. Global .sb single-file module (subi, subc --native, subc --via-c)
        # ------------------------------------------------------------------
        mod_file = os.path.join(src_dir, "gmath.sb")
        with open(mod_file, "w") as f:
            f.write("fn g_triple(x) { return x * 3 }\n")

        run([SUB, "install", "-g", f"sb:{mod_file}"], cwd=work_a, env=env)

        app_sb = os.path.join(work_b, "use_gmath.sb")
        with open(app_sb, "w") as f:
            f.write('import "gmath"\nprintln(g_triple(14))\n')

        assert run([SUBI, app_sb], cwd=work_b, env=env).stdout.strip() == "42"

        nat_bin = os.path.join(work_b, "use_gmath_nat")
        run([SUBC, app_sb, "--native", "-o", nat_bin], cwd=work_b, env=env)
        assert run([nat_bin], cwd=work_b, env=env).stdout.strip() == "42"

        c_bin = os.path.join(work_b, "use_gmath_c")
        run([SUBC, app_sb, "--via-c", "-o", c_bin], cwd=work_b, env=env)
        assert run([c_bin], cwd=work_b, env=env).stdout.strip() == "42"
        print("  [PASS] Global .sb single-file module works in subi, subc --native, and subc --via-c")

        # ------------------------------------------------------------------
        # 2. Global .sb directory package (mod.sb) + local override precedence
        # ------------------------------------------------------------------
        pkg_dir = os.path.join(src_dir, "greeter")
        os.makedirs(pkg_dir)
        with open(os.path.join(pkg_dir, "mod.sb"), "w") as f:
            f.write('fn greet_where() { return "from-global" }\n')

        run([SUB, "install", "--global", pkg_dir], cwd=work_a, env=env)

        use_dir_sb = os.path.join(work_b, "use_greeter.sb")
        with open(use_dir_sb, "w") as f:
            f.write('import "greeter"\nprintln(greet_where())\n')

        assert run([SUBI, use_dir_sb], cwd=work_b, env=env).stdout.strip() == "from-global"

        local_override_src = os.path.join(src_dir, "greeter_local.sb")
        with open(local_override_src, "w") as f:
            f.write('fn greet_where() { return "from-local" }\n')

        run([SUB, "install", f"sb:greeter={local_override_src}"], cwd=work_b, env=env)
        assert run([SUBI, use_dir_sb], cwd=work_b, env=env).stdout.strip() == "from-local"

        run([SUB, "uninstall", "sb:greeter"], cwd=work_b, env=env)
        assert run([SUBI, use_dir_sb], cwd=work_b, env=env).stdout.strip() == "from-global"
        print("  [PASS] Global .sb directory package & local-overrides-global precedence")

        # ------------------------------------------------------------------
        # 3. Global Python package lookup ($SUB_HOME/python_site) + local override
        # ------------------------------------------------------------------
        g_py_site = os.path.join(sub_home, "python_site")
        os.makedirs(g_py_site, exist_ok=True)
        with open(os.path.join(g_py_site, "sub_gpy_demo.py"), "w") as f:
            f.write("def who():\n    return 'py-global'\n")

        py_sb = os.path.join(work_b, "use_gpy.sb")
        with open(py_sb, "w") as f:
            f.write('import "python:sub_gpy_demo" as gpy\nprintln(gpy.who())\n')
        assert run([SUBI, py_sb], cwd=work_b, env=env).stdout.strip() == "py-global"

        l_py_site = os.path.join(work_b, ".sub_pkgs", "python_site")
        os.makedirs(l_py_site, exist_ok=True)
        with open(os.path.join(l_py_site, "sub_gpy_demo.py"), "w") as f:
            f.write("def who():\n    return 'py-local'\n")
        assert run([SUBI, py_sb], cwd=work_b, env=env).stdout.strip() == "py-local"
        shutil.rmtree(l_py_site)
        print("  [PASS] Global Python package resolution & local override")

        # ------------------------------------------------------------------
        # 4. Global Node.js/JS packages ($SUB_HOME/js/node_modules, CJS & ESM)
        # ------------------------------------------------------------------
        if shutil.which("node"):
            cjs_dir = os.path.join(sub_home, "js", "node_modules", "sub_gjs_cjs")
            os.makedirs(cjs_dir, exist_ok=True)
            with open(os.path.join(cjs_dir, "package.json"), "w") as f:
                f.write('{"name":"sub_gjs_cjs","main":"index.js"}\n')
            with open(os.path.join(cjs_dir, "index.js"), "w") as f:
                f.write("module.exports = { add10: (n) => n + 10 };\n")

            esm_dir = os.path.join(sub_home, "js", "node_modules", "sub_gjs_esm")
            os.makedirs(esm_dir, exist_ok=True)
            with open(os.path.join(esm_dir, "package.json"), "w") as f:
                f.write('{"name":"sub_gjs_esm","type":"module","exports":{"." : "./mod.mjs"}}\n')
            with open(os.path.join(esm_dir, "mod.mjs"), "w") as f:
                f.write("export function mul7(n) { return n * 7; }\n")

            js_sb = os.path.join(work_b, "use_gjs.sb")
            with open(js_sb, "w") as f:
                f.write(
                    'import "js:sub_gjs_cjs" as cjs\n'
                    'import "js:sub_gjs_esm" as esm\n'
                    'println(cjs.add10(5), esm.mul7(6))\n'
                )
            assert run([SUBI, js_sb], cwd=work_b, env=env).stdout.strip() == "15 42"
            print("  [PASS] Global Node.js/JS CJS & ESM package resolution")
        else:
            print("  [SKIP] Global Node.js/JS check (node not installed)")

        # ------------------------------------------------------------------
        # 5. Global C shared library (`sub install -g c:...`) & Global Rust cdylib
        # ------------------------------------------------------------------
        c_lib_src = os.path.join(src_dir, "sub_gclib.c")
        c_lib_so = os.path.join(src_dir, "libsub_gclib.so")
        with open(c_lib_src, "w") as f:
            f.write(
                "#include <stdint.h>\n"
                "#include <stdlib.h>\n"
                "#include <string.h>\n"
                "int64_t g_add(int64_t a, int64_t b) { return a + b; }\n"
                "char *sub_bridge_call(const char *req) {\n"
                "    (void)req;\n"
                "    char *p = (char*)malloc(64);\n"
                "    strcpy(p, \"{\\\"ok\\\":true,\\\"val\\\":\\\"rust-global-ok\\\"}\");\n"
                "    return p;\n"
                "}\n"
                "void sub_bridge_free(char *p) { free(p); }\n"
            )
        cc = os.environ.get("CC") or "gcc"
        run([cc, "-shared", "-fPIC", "-O2", c_lib_src, "-o", c_lib_so], cwd=src_dir, env=env)
        run([SUB, "install", "-g", f"c:{c_lib_so}"], cwd=work_a, env=env)

        # Also place compiled cdylib in global rust cache to verify global rust: resolution
        g_rs_dir = os.path.join(sub_home, "rust", "global_rs_demo", "target", "release")
        os.makedirs(g_rs_dir, exist_ok=True)
        shutil.copy2(c_lib_so, os.path.join(g_rs_dir, "libglobal_rs_demo.so"))

        native_sb = os.path.join(work_b, "use_gnative.sb")
        with open(native_sb, "w") as f:
            f.write(
                'import "c:sub_gclib" as clib\n'
                'foreign_bind(clib, "g_add", "i64", ["i64", "i64"])\n'
                'import "rust:global-rs-demo" as rlib\n'
                'println(clib.g_add(19, 23), rlib.ping())\n'
            )
        assert run([SUBI, native_sb], cwd=work_b, env=env).stdout.strip() == "42 rust-global-ok"
        print("  [PASS] Global C library (`sub install -g c:...`) & global Rust cdylib resolution")

        # ------------------------------------------------------------------
        # 6. `sub packages` lists global packages, `sub uninstall -g` removes them
        # ------------------------------------------------------------------
        pkg_list = run([SUB, "packages"], cwd=work_b, env=env).stdout
        for expected in ("Global SUB Packages", "gmath.sb", "greeter", "sub_gpy_demo.py", "libsub_gclib.so", "global_rs_demo"):
            assert expected in pkg_list, f"Missing {expected!r} in `sub packages` output:\n{pkg_list}"

        run([SUB, "uninstall", "-g", "sb:gmath"], cwd=work_b, env=env)
        run([SUB, "uninstall", "-g", "c:libsub_gclib.so"], cwd=work_b, env=env)
        run([SUB, "uninstall", "-g", "rust:global-rs-demo"], cwd=work_b, env=env)

        bad_import = run([SUBI, app_sb], cwd=work_b, env=env, check=False)
        assert bad_import.returncode != 0, "Expected uninstalled global module import to fail"
        print("  [PASS] `sub packages` listing & `sub uninstall -g` removal")

        # ------------------------------------------------------------------
        # 7. Security checks: reject path traversal & shell injection
        # ------------------------------------------------------------------
        r1 = run([SUB, "uninstall", "-g", "sb:../../etc"], cwd=work_b, env=env, check=False)
        r2 = run([SUB, "install", "-g", "python:foo;echo_pwned"], cwd=work_b, env=env, check=False)
        assert r1.returncode != 0 and r2.returncode != 0
        print("  [PASS] Security validation rejects traversal & command injection")

    print("ALL GLOBAL & LOCAL PACKAGE SYSTEM TESTS PASSED!")


if __name__ == "__main__":
    main()
