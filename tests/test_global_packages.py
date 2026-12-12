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

import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE_EXT = ".exe" if os.name == "nt" else ""
SUB = os.path.join(ROOT, "sub" + EXE_EXT)
SUBC = os.path.join(ROOT, "subc" + EXE_EXT)
SUBI = os.path.join(ROOT, "subi" + EXE_EXT)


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

        if sys.platform.startswith("linux"):
            nat_bin = os.path.join(work_b, "use_gmath_nat")
            run([SUBC, app_sb, "--native", "-o", nat_bin], cwd=work_b, env=env)
            assert run([nat_bin], cwd=work_b, env=env).stdout.strip() == "42"

        c_bin = os.path.join(work_b, "use_gmath_c")
        run([SUBC, app_sb, "--via-c", "-o", c_bin], cwd=work_b, env=env)
        assert run([c_bin + EXE_EXT], cwd=work_b, env=env).stdout.strip() == "42"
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
        cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc") or shutil.which("clang") or "cc"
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

        # ------------------------------------------------------------------
        # 8. `uv`-first Python package install, update, uninstall & JSON listing
        # ------------------------------------------------------------------
        mock_uv_dir = os.path.join(td, "mock_uv_bin")
        os.makedirs(mock_uv_dir, exist_ok=True)
        uv_log = os.path.join(td, "uv_calls.jsonl")
        real_python = sys.executable

        uv_script = os.path.join(mock_uv_dir, "uv")
        with open(uv_script, "w") as f:
            f.write(
                f"#!{real_python}\n"
                "import json, os, re, shutil, stat, sys\n"
                f"REAL_PY = {real_python!r}\n"
                f"LOG_PATH = {uv_log!r}\n"
                "args = sys.argv[1:]\n"
                "with open(LOG_PATH, 'a') as lf:\n"
                "    lf.write(json.dumps(args) + '\\n')\n"
                "\n"
                "def make_venv(vdir):\n"
                "    bdir = os.path.join(vdir, 'bin')\n"
                "    sp = os.path.join(vdir, 'lib', 'python3.11', 'site-packages')\n"
                "    os.makedirs(bdir, exist_ok=True)\n"
                "    os.makedirs(sp, exist_ok=True)\n"
                "    py = os.path.join(bdir, 'python3')\n"
                "    with open(py, 'w') as pf:\n"
                "        pf.write('#!/bin/sh\\nexec ' + REAL_PY + ' \"$@\"\\n')\n"
                "    os.chmod(py, 0o755)\n"
                "    py2 = os.path.join(bdir, 'python')\n"
                "    if not os.path.exists(py2):\n"
                "        os.symlink('python3', py2)\n"
                "\n"
                "def site_from_py(py_path):\n"
                "    vdir = os.path.dirname(os.path.dirname(py_path))\n"
                "    sp = os.path.join(vdir, 'lib', 'python3.11', 'site-packages')\n"
                "    os.makedirs(sp, exist_ok=True)\n"
                "    return sp\n"
                "\n"
                "if args and args[0] == 'venv':\n"
                "    make_venv(args[1])\n"
                "    sys.exit(0)\n"
                "if len(args) >= 2 and args[0] == 'pip' and args[1] == 'install':\n"
                "    upgrade = '--upgrade' in args\n"
                "    py_idx = args.index('--python')\n"
                "    sp = site_from_py(args[py_idx + 1])\n"
                "    spec = args[-1]\n"
                "    mod = re.split(r'[<>=!~\\[]', spec)[0].replace('-', '_')\n"
                "    ver = '2.0.0' if upgrade else '1.0.0'\n"
                "    for e in os.listdir(sp):\n"
                "        if e.startswith(mod + '-') and e.endswith('.dist-info'):\n"
                "            shutil.rmtree(os.path.join(sp, e))\n"
                "    pc = os.path.join(sp, '__pycache__')\n"
                "    if os.path.isdir(pc): shutil.rmtree(pc)\n"
                "    with open(os.path.join(sp, mod + '.py'), 'w') as mf:\n"
                "        mf.write(f'def ver():\\n    return \"uv-{ver}\"\\n')\n"
                "    di = os.path.join(sp, f'{mod}-{ver}.dist-info')\n"
                "    os.makedirs(di, exist_ok=True)\n"
                "    with open(os.path.join(di, 'METADATA'), 'w') as df:\n"
                "        df.write(f'Name: {mod}\\nVersion: {ver}\\n')\n"
                "    sys.exit(0)\n"
                "if len(args) >= 2 and args[0] == 'pip' and args[1] == 'uninstall':\n"
                "    py_idx = args.index('--python')\n"
                "    sp = site_from_py(args[py_idx + 1])\n"
                "    spec = args[-1]\n"
                "    mod = re.split(r'[<>=!~\\[]', spec)[0].replace('-', '_')\n"
                "    pc = os.path.join(sp, '__pycache__')\n"
                "    if os.path.isdir(pc): shutil.rmtree(pc)\n"
                "    mf = os.path.join(sp, mod + '.py')\n"
                "    if os.path.exists(mf): os.remove(mf)\n"
                "    for e in list(os.listdir(sp)):\n"
                "        if e.startswith(mod + '-') and e.endswith('.dist-info'):\n"
                "            shutil.rmtree(os.path.join(sp, e))\n"
                "    sys.exit(0)\n"
                "sys.exit(1)\n"
            )
        os.chmod(uv_script, os.stat(uv_script).st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

        uv_env = env.copy()
        uv_env["PATH"] = mock_uv_dir + os.pathsep + env.get("PATH", "")
        uv_env.pop("SUB_PYTHON_INSTALLER", None)
        uv_env.pop("SUB_UV", None)

        run([SUB, "install", "-g", "python:sub-uv-demo"], cwd=work_a, env=uv_env)
        uv_sb = os.path.join(work_b, "use_uv_demo.sb")
        with open(uv_sb, "w") as f:
            f.write('import "python:sub_uv_demo" as d\nprintln(d.ver())\n')
        assert run([SUBI, uv_sb], cwd=work_b, env=uv_env).stdout.strip() == "uv-1.0.0"

        # Verify JSON output reports uv installer & exact package version, with zero banner
        json_out = run([SUB, "packages", "--global", "--json"], cwd=work_b, env=uv_env).stdout
        pkg_data = json.loads(json_out)
        assert pkg_data["python_installer"] == "uv", f"Expected uv installer, got {pkg_data}"
        assert "global" in pkg_data and "local" not in pkg_data
        assert "sub_uv_demo==1.0.0" in pkg_data["global"]["python_venv"], pkg_data

        # Verify `sub update -g python:...` invokes `uv pip install --upgrade`
        run([SUB, "update", "-g", "python:sub-uv-demo"], cwd=work_a, env=uv_env)
        assert run([SUBI, uv_sb], cwd=work_b, env=uv_env).stdout.strip() == "uv-2.0.0"
        pkg_data2 = json.loads(run([SUB, "packages", "--global", "--json"], cwd=work_b, env=uv_env).stdout)
        assert "sub_uv_demo==2.0.0" in pkg_data2["global"]["python_venv"], pkg_data2

        # Verify `sub uninstall -g python:...` invokes `uv pip uninstall`
        run([SUB, "uninstall", "-g", "python:sub-uv-demo"], cwd=work_a, env=uv_env)
        assert run([SUBI, uv_sb], cwd=work_b, env=uv_env, check=False).returncode != 0

        with open(uv_log) as lf:
            uv_calls = [json.loads(line) for line in lf if line.strip()]
        assert any(c[0] == "venv" for c in uv_calls), f"Expected `uv venv` call, got {uv_calls}"
        assert any(c[:2] == ["pip", "install"] and "--upgrade" not in c for c in uv_calls), uv_calls
        assert any(c[:2] == ["pip", "install"] and "--upgrade" in c for c in uv_calls), uv_calls
        assert any(c[:2] == ["pip", "uninstall"] for c in uv_calls), uv_calls
        print("  [PASS] `uv`-first Python install, update, uninstall, and JSON inspection")

        # ------------------------------------------------------------------
        # 9. Automatic / explicit `pip` fallback (SUB_PYTHON_INSTALLER=pip)
        # ------------------------------------------------------------------
        pip_sub_home = os.path.join(td, "pip_sub_home")
        mock_pip_dir = os.path.join(td, "mock_pip_bin")
        os.makedirs(mock_pip_dir, exist_ok=True)
        pip_log = os.path.join(td, "pip_calls.jsonl")

        # Mock python3 handles `-m venv` by creating a venv with a mock `bin/pip`
        mock_py3 = os.path.join(mock_pip_dir, "python3")
        with open(mock_py3, "w") as f:
            f.write(
                f"#!{real_python}\n"
                "import json, os, re, shutil, sys\n"
                f"REAL_PY = {real_python!r}\n"
                f"LOG_PATH = {pip_log!r}\n"
                "args = sys.argv[1:]\n"
                "if len(args) >= 3 and args[0] == '-m' and args[1] == 'venv':\n"
                "    vdir = args[2]\n"
                "    with open(LOG_PATH, 'a') as lf:\n"
                "        lf.write(json.dumps(['python3'] + args) + '\\n')\n"
                "    bdir = os.path.join(vdir, 'bin')\n"
                "    sp = os.path.join(vdir, 'lib', 'python3.11', 'site-packages')\n"
                "    os.makedirs(bdir, exist_ok=True)\n"
                "    os.makedirs(sp, exist_ok=True)\n"
                "    py = os.path.join(bdir, 'python3')\n"
                "    with open(py, 'w') as pf:\n"
                "        pf.write('#!/bin/sh\\nexec ' + REAL_PY + ' \"$@\"\\n')\n"
                "    os.chmod(py, 0o755)\n"
                "    pip_bin = os.path.join(bdir, 'pip')\n"
                "    with open(pip_bin, 'w') as pp:\n"
                "        pp.write(\n"
                "            f'#!{REAL_PY}\\n'\n"
                "            'import json, os, re, shutil, sys\\n'\n"
                "            f'LOG_PATH = {LOG_PATH!r}\\n'\n"
                "            f'SP = {sp!r}\\n'\n"
                "            'a = sys.argv[1:]\\n'\n"
                "            'with open(LOG_PATH, \"a\") as lf: lf.write(json.dumps([\"pip\"] + a) + \"\\\\n\")\\n'\n"
                "            'if a and a[0] == \"install\":\\n'\n"
                "            '    up = \"--upgrade\" in a\\n'\n"
                "            '    mod = re.split(r\"[<>=!~\\\\[]\", a[-1])[0].replace(\"-\", \"_\")\\n'\n"
                "            '    ver = \"2.0.0\" if up else \"1.0.0\"\\n'\n"
                "            '    for e in os.listdir(SP):\\n'\n"
                "            '        if e.startswith(mod + \"-\") and e.endswith(\".dist-info\"): shutil.rmtree(os.path.join(SP, e))\\n'\n"
                "            '    pc = os.path.join(SP, \"__pycache__\")\\n'\n"
                "            '    if os.path.isdir(pc): shutil.rmtree(pc)\\n'\n"
                "            '    with open(os.path.join(SP, mod + \".py\"), \"w\") as mf: mf.write(f\"def src():\\\\n    return \\'pip-{ver}\\'\\\\n\")\\n'\n"
                "            '    os.makedirs(os.path.join(SP, f\"{mod}-{ver}.dist-info\"), exist_ok=True)\\n'\n"
                "            '    sys.exit(0)\\n'\n"
                "            'if a and a[0] == \"uninstall\":\\n'\n"
                "            '    mod = re.split(r\"[<>=!~\\\\[]\", a[-1])[0].replace(\"-\", \"_\")\\n'\n"
                "            '    pc = os.path.join(SP, \"__pycache__\")\\n'\n"
                "            '    if os.path.isdir(pc): shutil.rmtree(pc)\\n'\n"
                "            '    mf = os.path.join(SP, mod + \".py\")\\n'\n"
                "            '    if os.path.exists(mf): os.remove(mf)\\n'\n"
                "            '    for e in list(os.listdir(SP)):\\n'\n"
                "            '        if e.startswith(mod + \"-\") and e.endswith(\".dist-info\"): shutil.rmtree(os.path.join(SP, e))\\n'\n"
                "            '    sys.exit(0)\\n'\n"
                "            'sys.exit(1)\\n'\n"
                "        )\n"
                "    os.chmod(pip_bin, 0o755)\n"
                "    sys.exit(0)\n"
                "os.execv(REAL_PY, [REAL_PY] + args)\n"
            )
        os.chmod(mock_py3, os.stat(mock_py3).st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

        uv_calls_before_pip = len(uv_calls)
        pip_env = uv_env.copy()
        pip_env["SUB_HOME"] = pip_sub_home
        pip_env["SUB_PYTHON_INSTALLER"] = "pip"
        pip_env["PATH"] = mock_pip_dir + os.pathsep + uv_env["PATH"]

        pip_meta = json.loads(run([SUB, "packages", "--json"], cwd=work_b, env=pip_env).stdout)
        assert pip_meta["python_installer"] == "pip", pip_meta

        run([SUB, "install", "-g", "python:sub_pip_demo"], cwd=work_a, env=pip_env)
        pip_sb = os.path.join(work_b, "use_pip_demo.sb")
        with open(pip_sb, "w") as f:
            f.write('import "python:sub_pip_demo" as p\nprintln(p.src())\n')
        assert run([SUBI, pip_sb], cwd=work_b, env=pip_env).stdout.strip() == "pip-1.0.0"

        run([SUB, "update", "-g", "python:sub_pip_demo"], cwd=work_a, env=pip_env)
        assert run([SUBI, pip_sb], cwd=work_b, env=pip_env).stdout.strip() == "pip-2.0.0"

        run([SUB, "uninstall", "-g", "python:sub_pip_demo"], cwd=work_a, env=pip_env)
        assert run([SUBI, pip_sb], cwd=work_b, env=pip_env, check=False).returncode != 0

        # Ensure uv was NOT called while SUB_PYTHON_INSTALLER=pip was active
        with open(uv_log) as lf:
            uv_calls_after_pip = [json.loads(line) for line in lf if line.strip()]
        assert len(uv_calls_after_pip) == uv_calls_before_pip, "uv must not be called when SUB_PYTHON_INSTALLER=pip"
        with open(pip_log) as lf:
            pip_calls = [json.loads(line) for line in lf if line.strip()]
        assert any(c[:3] == ["python3", "-m", "venv"] for c in pip_calls), pip_calls
        assert any(c[:2] == ["pip", "install"] and "--upgrade" not in c for c in pip_calls), pip_calls
        assert any(c[:2] == ["pip", "install"] and "--upgrade" in c for c in pip_calls), pip_calls
        assert any(c[:2] == ["pip", "uninstall"] for c in pip_calls), pip_calls
        print("  [PASS] `pip` fallback when SUB_PYTHON_INSTALLER=pip (install, update, uninstall)")

        # ------------------------------------------------------------------
        # 10. `sub.json` manifest ("name" & "entry") + `sub install -g .`
        # ------------------------------------------------------------------
        custom_pkg = os.path.join(src_dir, "custom_layout_dir")
        os.makedirs(os.path.join(custom_pkg, "src"), exist_ok=True)
        with open(os.path.join(custom_pkg, "sub.json"), "w") as f:
            f.write('{"name": "subjson_pkg", "entry": "src/entry.sb"}\n')
        with open(os.path.join(custom_pkg, "src", "entry.sb"), "w") as f:
            f.write("fn sj_magic() { return 777 }\n")

        run([SUB, "install", "-g", "."], cwd=custom_pkg, env=env)

        sj_sb = os.path.join(work_b, "use_sj.sb")
        with open(sj_sb, "w") as f:
            f.write('import "subjson_pkg"\nprintln(sj_magic())\n')
        assert run([SUBI, sj_sb], cwd=work_b, env=env).stdout.strip() == "777"
        if sys.platform.startswith("linux"):
            sj_nat = os.path.join(work_b, "use_sj_nat")
            run([SUBC, sj_sb, "--native", "-o", sj_nat], cwd=work_b, env=env)
            assert run([sj_nat], cwd=work_b, env=env).stdout.strip() == "777"
        sj_c = os.path.join(work_b, "use_sj_c")
        run([SUBC, sj_sb, "--via-c", "-o", sj_c], cwd=work_b, env=env)
        assert run([sj_c + EXE_EXT], cwd=work_b, env=env).stdout.strip() == "777"
        print("  [PASS] `sub.json` custom name/entry & `sub install -g .` (subi, native, via-c)")

        # ------------------------------------------------------------------
        # 11. Multi-package install/uninstall & `--path` / `--local --json`
        # ------------------------------------------------------------------
        assert run([SUB, "packages", "--path"], cwd=work_b, env=env).stdout.strip() == sub_home
        local_json = json.loads(run([SUB, "packages", "--local", "--json"], cwd=work_b, env=env).stdout)
        assert "local" in local_json and "global" not in local_json

        m1 = os.path.join(src_dir, "multi_a.sb")
        m2 = os.path.join(src_dir, "multi_b.sb")
        with open(m1, "w") as f:
            f.write("fn ma() { return 11 }\n")
        with open(m2, "w") as f:
            f.write("fn mb() { return 31 }\n")

        run([SUB, "install", "-g", f"sb:{m1}", f"sb:{m2}"], cwd=work_a, env=env)
        multi_sb = os.path.join(work_b, "use_multi.sb")
        with open(multi_sb, "w") as f:
            f.write('import "multi_a"\nimport "multi_b"\nprintln(ma() + mb())\n')
        assert run([SUBI, multi_sb], cwd=work_b, env=env).stdout.strip() == "42"

        run([SUB, "uninstall", "-g", "sb:multi_a", "sb:multi_b"], cwd=work_a, env=env)
        assert run([SUBI, multi_sb], cwd=work_b, env=env, check=False).returncode != 0
        print("  [PASS] Multi-package install/uninstall, `--path`, and scoped `--json`")

        # ------------------------------------------------------------------
        # 12. Git-backed global .sb package `sub update -g`
        # ------------------------------------------------------------------
        if shutil.which("git"):
            git_env = env.copy()
            git_env["GIT_AUTHOR_NAME"] = "SUB Test"
            git_env["GIT_AUTHOR_EMAIL"] = "test@sub.local"
            git_env["GIT_COMMITTER_NAME"] = "SUB Test"
            git_env["GIT_COMMITTER_EMAIL"] = "test@sub.local"

            bare_repo = os.path.join(td, "git_demo.git")
            seed_repo = os.path.join(td, "git_demo_seed")
            run(["git", "init", "--bare", bare_repo], cwd=td, env=git_env)
            run(["git", "clone", bare_repo, seed_repo], cwd=td, env=git_env)
            run(["git", "config", "user.name", "SUB Test"], cwd=seed_repo, env=git_env)
            run(["git", "config", "user.email", "test@sub.local"], cwd=seed_repo, env=git_env)
            run(["git", "config", "commit.gpgsign", "false"], cwd=seed_repo, env=git_env)
            with open(os.path.join(seed_repo, "mod.sb"), "w") as f:
                f.write('fn git_ver() { return "git-v1" }\n')
            run(["git", "add", "mod.sb"], cwd=seed_repo, env=git_env)
            run(["git", "commit", "--no-gpg-sign", "-m", "v1"], cwd=seed_repo, env=git_env)
            run(["git", "push", "origin", "HEAD"], cwd=seed_repo, env=git_env)

            global_git_pkg = os.path.join(sub_home, "sb", "git_demo")
            run(["git", "clone", bare_repo, global_git_pkg], cwd=td, env=git_env)

            git_sb = os.path.join(work_b, "use_git_demo.sb")
            with open(git_sb, "w") as f:
                f.write('import "git_demo"\nprintln(git_ver())\n')
            assert run([SUBI, git_sb], cwd=work_b, env=git_env).stdout.strip() == "git-v1"

            # Push v2 upstream and update via `sub update -g sb:git_demo`
            with open(os.path.join(seed_repo, "mod.sb"), "w") as f:
                f.write('fn git_ver() { return "git-v2" }\n')
            run(["git", "add", "mod.sb"], cwd=seed_repo, env=git_env)
            run(["git", "commit", "--no-gpg-sign", "-m", "v2"], cwd=seed_repo, env=git_env)
            run(["git", "push", "origin", "HEAD"], cwd=seed_repo, env=git_env)

            run([SUB, "update", "-g", "sb:git_demo"], cwd=work_b, env=git_env)
            assert run([SUBI, git_sb], cwd=work_b, env=git_env).stdout.strip() == "git-v2"
            print("  [PASS] Git-backed global .sb package `sub update -g`")
        else:
            print("  [SKIP] Git-backed global .sb update check (git not installed)")

    print("ALL GLOBAL & LOCAL PACKAGE SYSTEM TESTS PASSED!")


if __name__ == "__main__":
    main()
