#!/usr/bin/env python3
"""End-to-end test suite verifying standalone binary compilation readiness for subpkg.

Tests in BOTH subi (interpreter) AND standalone binaries compiled by subc:
  1. exec() and safe exec_argv() (zero shell injection, stdout/stderr capture, exit codes)
  2. import "json" (nested objects, arrays, stringify round-trip, typed accessors, syntax errors)
  3. import "semver" (parse, compare, satisfies ranges)
  4. import "fs" + "path" + "cli" (ensure_dir, read_lines, write_lines, copy_file, walk, remove_tree, cli_parse)
  5. HTTPS 301/302 redirect following + cross-origin Authorization/Cookie stripping
  6. Binary https_download() over HTTPS redirect + SHA-256 verification + exec_argv tar extraction
  7. End-to-end pure-SUB mini-subpkg CLI compiled to a standalone native binary with subc
"""

import hashlib
import http.server
import io
import json
import os
import shutil
import socket
import ssl
import subprocess
import sys
import tarfile
import tempfile
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SUBI = os.path.join(ROOT, "subi")
SUBC = os.path.join(ROOT, "subc")

PASSED = 0
FAILED = 0


def check(cond, name, detail=""):
    global PASSED, FAILED
    if cond:
        PASSED += 1
        print(f"  PASS: {name}")
    else:
        FAILED += 1
        print(f"  FAIL: {name}" + (f" -- {detail}" if detail else ""))


def run_subi(code, workdir, extra_args=None, run_cwd=None):
    src = os.path.join(workdir, "test_prog.sb")
    with open(src, "w", encoding="utf-8") as f:
        f.write(code)
    cmd = [SUBI, src] + (extra_args or [])
    return subprocess.run(cmd, cwd=run_cwd or ROOT, capture_output=True, text=True, timeout=30)


def compile_and_run_subc(code, workdir, bin_name="test_bin", extra_args=None, run_cwd=None):
    src = os.path.join(workdir, f"{bin_name}.sb")
    out_bin = os.path.join(workdir, bin_name)
    with open(src, "w", encoding="utf-8") as f:
        f.write(code)
    comp = subprocess.run([SUBC, src, "-o", out_bin], cwd=ROOT, capture_output=True, text=True, timeout=60)
    if comp.returncode != 0:
        return comp, None
    run = subprocess.run([out_bin] + (extra_args or []), cwd=run_cwd or ROOT, capture_output=True, text=True, timeout=30)
    return comp, run


def make_test_certs(cert_dir):
    """Generate a self-signed CA and a server cert with SAN IP:127.0.0.1."""
    ca_key = os.path.join(cert_dir, "ca.key")
    ca_crt = os.path.join(cert_dir, "ca.crt")
    srv_key = os.path.join(cert_dir, "srv.key")
    srv_csr = os.path.join(cert_dir, "srv.csr")
    srv_crt = os.path.join(cert_dir, "srv.crt")
    ext_cfg = os.path.join(cert_dir, "ext.cnf")

    with open(ext_cfg, "w") as f:
        f.write(
            "basicConstraints=CA:FALSE\n"
            "keyUsage=digitalSignature,keyEncipherment\n"
            "extendedKeyUsage=serverAuth\n"
            "subjectAltName=IP:127.0.0.1,DNS:localhost\n"
        )

    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
         "-keyout", ca_key, "-out", ca_crt, "-days", "2",
         "-subj", "/CN=SubPkgTestCA"],
        check=True, capture_output=True
    )
    subprocess.run(
        ["openssl", "req", "-newkey", "rsa:2048", "-nodes",
         "-keyout", srv_key, "-out", srv_csr,
         "-subj", "/CN=127.0.0.1"],
        check=True, capture_output=True
    )
    subprocess.run(
        ["openssl", "x509", "-req", "-in", srv_csr, "-CA", ca_crt, "-CAkey", ca_key,
         "-CAcreateserial", "-out", srv_crt, "-days", "2", "-extfile", ext_cfg],
        check=True, capture_output=True
    )
    return ca_crt, srv_crt, srv_key


def make_pkg_tarball(pkg_name, version):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tf:
        manifest = json.dumps({
            "name": pkg_name,
            "version": version,
            "entry": "src/mod.sb",
            "dependencies": {}
        }).encode("utf-8")
        info = tarfile.TarInfo(name="sub.json")
        info.size = len(manifest)
        tf.addfile(info, io.BytesIO(manifest))

        mod_src = f'# {pkg_name} {version}\nfn greet(): string {{ return "hello from {pkg_name}@{version}" }}\n'.encode("utf-8")
        info2 = tarfile.TarInfo(name="src/mod.sb")
        info2.size = len(mod_src)
        tf.addfile(info2, io.BytesIO(mod_src))

        # Include binary file with embedded NUL bytes to guarantee binary-safe transfer
        bin_blob = b"\x00\x01\x02SUBPKG\x00\xff\xfe\x00END"
        info3 = tarfile.TarInfo(name="data.bin")
        info3.size = len(bin_blob)
        tf.addfile(info3, io.BytesIO(bin_blob))
    return buf.getvalue()


def test_exec_and_exec_argv(workdir):
    print("\n[1] exec & safe exec_argv (subi + subc)")
    code = r'''
let r1 = exec("echo hello-from-exec")
println("exec_code=" + str(r1["code"]))
println("exec_out=" + trim(r1["out"]))

let r2 = exec_argv(["/bin/echo", "safe; echo PWNED $(id)"])
println("argv_ok=" + str(r2["ok"]))
println("argv_code=" + str(r2["code"]))
println("argv_out=" + trim(r2["out"]))

let r3 = exec_argv(["/bin/sh", "-c", "echo stdout-line; echo stderr-line >&2; exit 7"])
println("sh_ok=" + str(r3["ok"]))
println("sh_code=" + str(r3["code"]))
println("sh_out=" + trim(r3["out"]))
println("sh_err=" + trim(r3["err"]))

let r4 = exec_argv(["/nonexistent/subpkg-missing-bin-xyz"])
println("miss_ok=" + str(r4["ok"]))
println("miss_code=" + str(r4["code"]))
println("miss_has_err=" + str(len(r4["err"]) > 0))
'''
    expected = "\n".join([
        "exec_code=0",
        "exec_out=hello-from-exec",
        "argv_ok=true",
        "argv_code=0",
        "argv_out=safe; echo PWNED $(id)",
        "sh_ok=false",
        "sh_code=7",
        "sh_out=stdout-line",
        "sh_err=stderr-line",
        "miss_ok=false",
        "miss_code=127",
        "miss_has_err=true",
    ])

    ri = run_subi(code, workdir)
    check(ri.returncode == 0 and ri.stdout.strip() == expected,
          "exec & exec_argv in subi",
          f"rc={ri.returncode} out={ri.stdout!r} err={ri.stderr!r}")

    comp, rc = compile_and_run_subc(code, workdir, "test_exec")
    check(comp.returncode == 0 and rc is not None and rc.returncode == 0 and rc.stdout.strip() == expected,
          "exec & exec_argv in subc standalone binary",
          f"comp={comp.returncode} cerr={comp.stderr!r} rc={rc.returncode if rc else None} out={rc.stdout if rc else None!r}")


def test_json_stdlib(workdir):
    print("\n[2] import \"json\" (subi + subc)")
    code = r'''
import "json"

let raw = "{\"name\":\"http-kit\",\"version\":\"1.4.2\",\"port\":8080,\"private\":true,\"keywords\":[\"http\",\"tls\"],\"dependencies\":{\"url\":\"^1.0.0\",\"json\":\"~2.1.0\"}}"
let m = json_parse(raw)
println("name=" + json_get_str(m, "name", ""))
println("version=" + json_get_str(m, "version", ""))
println("port=" + str(json_get_int(m, "port", 0)))
println("private=" + str(json_get_bool(m, "private", false)))
println("missing=" + json_get_str(m, "missing", "fallback"))

let deps = json_get_obj(m, "dependencies")
println("dep_url=" + json_get_str(deps, "url", ""))
println("dep_json=" + json_get_str(deps, "json", ""))
println("dep_count=" + str(len(object_keys(deps))))

let kw = json_get_arr(m, "keywords")
println("kw_len=" + str(len(kw)))

let nums = json_parse_array("[10, 20, 30]")
println("nums_len=" + str(len(nums)))
println("nums_sum=" + str(int(nums[0]) + int(nums[1]) + int(nums[2])))

let built = {"pkg": "demo", "ok": true, "n": 42, "msg": "hi\n\"sub\""}
let encoded = json_stringify(built)
let reparsed = json_parse(encoded)
println("rt_pkg=" + json_get_str(reparsed, "pkg", ""))
println("rt_ok=" + str(json_get_bool(reparsed, "ok", false)))
println("rt_n=" + str(json_get_int(reparsed, "n", 0)))
println("rt_msg_has_quote=" + str(contains(json_get_str(reparsed, "msg", ""), "\"sub\"")))
'''
    expected = "\n".join([
        "name=http-kit",
        "version=1.4.2",
        "port=8080",
        "private=true",
        "missing=fallback",
        "dep_url=^1.0.0",
        "dep_json=~2.1.0",
        "dep_count=2",
        "kw_len=2",
        "nums_len=3",
        "nums_sum=60",
        "rt_pkg=demo",
        "rt_ok=true",
        "rt_n=42",
        "rt_msg_has_quote=true",
    ])

    ri = run_subi(code, workdir)
    check(ri.returncode == 0 and ri.stdout.strip() == expected,
          "json parse/stringify/accessors in subi",
          f"rc={ri.returncode} out={ri.stdout!r} err={ri.stderr!r}")

    comp, rc = compile_and_run_subc(code, workdir, "test_json")
    check(comp.returncode == 0 and rc is not None and rc.returncode == 0 and rc.stdout.strip() == expected,
          "json parse/stringify/accessors in subc standalone binary",
          f"comp={comp.returncode} cerr={comp.stderr!r} rc={rc.returncode if rc else None} out={rc.stdout if rc else None!r}")

    native_src = os.path.join(workdir, "test_json_native.sb")
    native_bin = os.path.join(workdir, "test_json_native")
    with open(native_src, "w", encoding="utf-8") as f:
        f.write('import "json"\nlet items = json_parse_array("[1]")\nprintln(len(items))\n')
    native = subprocess.run(
        [SUBC, native_src, "--target", "aarch64-linux", "-o", native_bin],
        cwd=ROOT, capture_output=True, text=True, timeout=60)
    native_output = native.stdout + native.stderr
    check(native.returncode != 0 and "JSON stdlib requires dynamic typing" in native_output,
          "AArch64 native backend declines dynamically typed JSON stdlib",
          f"rc={native.returncode} out={native_output!r}")

    bad_code = 'import "json"\nlet x = json_parse("{bad json")\nprintln(x)\n'
    bi = run_subi(bad_code, workdir)
    check(bi.returncode == 70 and "json" in (bi.stdout + bi.stderr).lower(),
          "json_parse rejects malformed JSON in subi", f"rc={bi.returncode} out={bi.stdout!r} err={bi.stderr!r}")
    bc, br = compile_and_run_subc(bad_code, workdir, "test_json_bad")
    check(bc.returncode == 0 and br is not None and br.returncode == 70 and "json" in (br.stdout + br.stderr).lower(),
          "json_parse rejects malformed JSON in subc",
          f"comp={bc.returncode} rc={br.returncode if br else None} err={br.stderr if br else None!r}")

    json_src = os.path.join(workdir, "test_json.sb")
    a64 = subprocess.run(
        [SUBC, json_src, "--target", "aarch64-linux", "-o", os.path.join(workdir, "test_json_a64")],
        cwd=ROOT, capture_output=True, text=True, timeout=30
    )
    check(a64.returncode != 0 and "C backend" in (a64.stdout + a64.stderr),
          "subc --target aarch64-linux declines json stdlib so auto mode falls back to C backend",
          f"rc={a64.returncode} out={a64.stdout!r} err={a64.stderr!r}")


def test_semver_fs_cli(workdir):
    print("\n[3] import \"semver\" + \"fs\" + \"path\" + \"cli\" (subi + subc)")
    def make_code(sandbox_rel):
        return f'''
import "semver"
import "fs"
import "path"
import "cli"

let v = semver_parse("2.4.1-beta.1")
println("sv=" + str(v["major"]) + "." + str(v["minor"]) + "." + str(v["patch"]) + "-" + str(v["pre"]))
println("cmp1=" + str(semver_compare("1.0.0-alpha", "1.0.0")))
println("cmp2=" + str(semver_compare("1.2.3", "1.2.3")))
println("cmp3=" + str(semver_compare("2.0.0", "1.9.9")))
println("sat_caret_ok=" + str(semver_satisfies("1.5.0", "^1.2.3")))
println("sat_caret_no=" + str(semver_satisfies("2.0.0", "^1.2.3")))
println("sat_tilde_ok=" + str(semver_satisfies("1.2.9", "~1.2.3")))
println("sat_tilde_no=" + str(semver_satisfies("1.3.0", "~1.2.3")))
println("sat_range=" + str(semver_satisfies("1.8.0", ">=1.2.0, <2.0.0")))

let root = "{sandbox_rel}"
if file_exists(root) {{ remove_tree(root) }}
ensure_dir(path_join([root, "a", "b"]))
let f1 = path_join([root, "a", "b", "lines.txt"])
write_lines(f1, ["alpha", "beta", "gamma"])
let got_lines = read_lines(f1)
println("lines=" + str(len(got_lines)) + ":" + got_lines[1])

let f2 = path_join([root, "a", "copy.txt"])
copy_file(f1, f2)
println("copied=" + str(file_exists(f2)))

let walked = walk(root)
println("walk_count=" + str(len(walked)))
remove_tree(root)
println("removed=" + str(!file_exists(root)))

let argv_demo = ["install", "http", "--dev", "--registry=https://example.test"]
let pos = cli_positionals(argv_demo)
println("cli_pos0=" + cli_command(argv_demo))
println("cli_pos1=" + pos[1])
println("cli_dev=" + str(cli_has_flag(argv_demo, "--dev", "-d")))
println("cli_reg=" + cli_get_option(argv_demo, "--registry", ""))
'''
    expected = "\n".join([
        "sv=2.4.1-beta.1",
        "cmp1=-1",
        "cmp2=0",
        "cmp3=1",
        "sat_caret_ok=true",
        "sat_caret_no=false",
        "sat_tilde_ok=true",
        "sat_tilde_no=false",
        "sat_range=true",
        "lines=3:beta",
        "copied=true",
        "walk_count=2",
        "removed=true",
        "cli_pos0=install",
        "cli_pos1=http",
        "cli_dev=true",
        "cli_reg=https://example.test",
    ])

    ri = run_subi(make_code("fs_sandbox_subi"), workdir, run_cwd=workdir)
    check(ri.returncode == 0 and ri.stdout.strip() == expected,
          "semver + fs + path + cli in subi",
          f"rc={ri.returncode} out={ri.stdout!r} err={ri.stderr!r}")

    comp, rc = compile_and_run_subc(make_code("fs_sandbox_subc"), workdir, "test_semver_fs_cli", run_cwd=workdir)
    check(comp.returncode == 0 and rc is not None and rc.returncode == 0 and rc.stdout.strip() == expected,
          "semver + fs + path + cli in subc standalone binary",
          f"comp={comp.returncode} cerr={comp.stderr!r} rc={rc.returncode if rc else None} out={rc.stdout if rc else None!r}")


def test_https_redirects_and_mini_subpkg(workdir):
    print("\n[4] HTTPS redirects, cross-origin credential stripping, binary https_download, & standalone mini-subpkg")
    cert_dir = os.path.join(workdir, "certs")
    os.makedirs(cert_dir, exist_ok=True)
    ca_crt, srv_crt, srv_key = make_test_certs(cert_dir)

    tarball = make_pkg_tarball("http-kit", "1.4.2")
    tarball_sha = hashlib.sha256(tarball).hexdigest()

    # Two separate HTTPS servers on two ports -> distinct origins to verify Authorization/Cookie stripping!
    cdn_state = {"seen_auth": None, "seen_cookie": None}

    class CdnHandler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            if self.path == "/echo-auth":
                cdn_state["seen_auth"] = self.headers.get("Authorization")
                cdn_state["seen_cookie"] = self.headers.get("Cookie")
                body = json.dumps({
                    "has_auth": cdn_state["seen_auth"] is not None,
                    "has_cookie": cdn_state["seen_cookie"] is not None,
                    "origin": "cdn"
                }).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif self.path == "/tarballs/http-kit-1.4.2.tar.gz":
                self.send_response(200)
                self.send_header("Content-Type", "application/gzip")
                self.send_header("Content-Length", str(len(tarball)))
                self.end_headers()
                self.wfile.write(tarball)
            else:
                self.send_response(404)
                self.end_headers()

    cdn_srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), CdnHandler)
    cdn_port = cdn_srv.server_address[1]
    ssl_ctx_cdn = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ssl_ctx_cdn.load_cert_chain(certfile=srv_crt, keyfile=srv_key)
    cdn_srv.socket = ssl_ctx_cdn.wrap_socket(cdn_srv.socket, server_side=True)

    class RegistryHandler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            if self.path == "/redirect-auth":
                self.send_response(302)
                self.send_header("Location", f"https://127.0.0.1:{cdn_port}/echo-auth")
                self.send_header("Content-Length", "0")
                self.end_headers()
            elif self.path == "/packages/http-kit":
                # Relative redirect on same origin
                self.send_response(301)
                self.send_header("Location", "/api/v1/packages/http-kit.json")
                self.send_header("Content-Length", "0")
                self.end_headers()
            elif self.path == "/api/v1/packages/http-kit.json":
                meta = json.dumps({
                    "name": "http-kit",
                    "versions": ["1.0.0", "1.4.2", "2.0.0"],
                    "tarballs": {
                        "1.4.2": f"https://127.0.0.1:{reg_port}/download/http-kit-1.4.2.tar.gz"
                    },
                    "checksums": {
                        "1.4.2": tarball_sha
                    }
                }).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(meta)))
                self.end_headers()
                self.wfile.write(meta)
            elif self.path == "/download/http-kit-1.4.2.tar.gz":
                # Cross-origin 302 redirect to CDN tarball
                self.send_response(302)
                self.send_header("Location", f"https://127.0.0.1:{cdn_port}/tarballs/http-kit-1.4.2.tar.gz")
                self.send_header("Content-Length", "0")
                self.end_headers()
            else:
                self.send_response(404)
                self.end_headers()

    reg_srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), RegistryHandler)
    reg_port = reg_srv.server_address[1]
    ssl_ctx_reg = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ssl_ctx_reg.load_cert_chain(certfile=srv_crt, keyfile=srv_key)
    reg_srv.socket = ssl_ctx_reg.wrap_socket(reg_srv.socket, server_side=True)

    t_cdn = threading.Thread(target=cdn_srv.serve_forever, daemon=True)
    t_reg = threading.Thread(target=reg_srv.serve_forever, daemon=True)
    t_cdn.start()
    t_reg.start()

    try:
        # 4a: Test cross-origin redirect credential stripping + https_download in BOTH subi and subc
        dl_subi = os.path.join(workdir, "dl_subi.tar.gz")
        dl_subc = os.path.join(workdir, "dl_subc.tar.gz")

        def make_redirect_test_code(dl_path):
            return f'''
import "json"
import "https"

let hdrs = {{ "Authorization": "Bearer top-secret-token", "Cookie": "sid=secret123" }}
let resp = https_request("GET", "https://127.0.0.1:{reg_port}/redirect-auth", hdrs, "", true, "{ca_crt}")
let parsed = json_parse(resp["body"])
println("redir_status=" + str(resp["status"]))
println("has_auth=" + str(json_get_bool(parsed, "has_auth", true)))
println("has_cookie=" + str(json_get_bool(parsed, "has_cookie", true)))
println("origin=" + json_get_str(parsed, "origin", ""))

let dl = https_download("https://127.0.0.1:{reg_port}/download/http-kit-1.4.2.tar.gz", "{dl_path}", hdrs, true, "{ca_crt}")
println("dl_ok=" + str(dl["ok"]))
println("dl_status=" + str(dl["status"]))
println("dl_bytes=" + str(dl["bytes"]))
println("dl_sha_match=" + str(dl["sha256"] == "{tarball_sha}"))
'''

        expected_redir = "\n".join([
            "redir_status=200",
            "has_auth=false",
            "has_cookie=false",
            "origin=cdn",
            "dl_ok=true",
            "dl_status=200",
            f"dl_bytes={len(tarball)}",
            "dl_sha_match=true",
        ])

        ri = run_subi(make_redirect_test_code(dl_subi), workdir)
        check(ri.returncode == 0 and ri.stdout.strip() == expected_redir and
              os.path.exists(dl_subi) and open(dl_subi, "rb").read() == tarball,
              "HTTPS 302 redirect + credential stripping + binary download in subi",
              f"rc={ri.returncode} out={ri.stdout!r} err={ri.stderr!r}")

        comp, rc = compile_and_run_subc(make_redirect_test_code(dl_subc), workdir, "test_https_dl")
        check(comp.returncode == 0 and rc is not None and rc.returncode == 0 and
              rc.stdout.strip() == expected_redir and
              os.path.exists(dl_subc) and open(dl_subc, "rb").read() == tarball,
              "HTTPS 302 redirect + credential stripping + binary download in subc standalone binary",
              f"comp={comp.returncode} cerr={comp.stderr!r} rc={rc.returncode if rc else None} out={rc.stdout if rc else None!r}")

        # 4b: Full end-to-end mini-subpkg written in pure SUB, compiled to a standalone native binary!
        mini_subpkg_code = r'''
import "cli"
import "json"
import "semver"
import "fs"
import "path"
import "https"

let argv = args()
let pos = cli_positionals(argv)
let cmd = len(pos) > 0 ? pos[0] : ""
let pkg = len(pos) > 1 ? pos[1] : ""
let range_req = len(pos) > 2 ? pos[2] : "^1.0.0"
let registry = cli_get_option(argv, "--registry", "")
let ca_path = cli_get_option(argv, "--ca", "")
let out_dir = cli_get_option(argv, "--dir", "")

if cmd != "install" || len(pkg) == 0 || len(registry) == 0 || len(out_dir) == 0 {
    eprintln("usage: subpkg install <pkg> <range> --registry <url> --ca <ca> --dir <dir>")
    exit(2)
}

# 1. Fetch package metadata (follows 301 redirect)
let meta_url = registry + "/packages/" + pkg
let resp = https_get_ca(meta_url, ca_path)
if !resp["ok"] {
    eprintln("registry error: " + str(resp["status"]))
    exit(1)
}
let meta = json_parse(resp["body"])
let versions = json_get_arr(meta, "versions")

# 2. Pick highest semver matching requested range
let best = ""
let i = 0
while i < len(versions) {
    let cand = str(versions[i])
    if semver_satisfies(cand, range_req) {
        if len(best) == 0 || semver_compare(cand, best) > 0 {
            best = cand
        }
    }
    i = i + 1
}
if len(best) == 0 {
    eprintln("no version satisfies " + range_req)
    exit(1)
}

let tarballs = json_get_obj(meta, "tarballs")
let checksums = json_get_obj(meta, "checksums")
let dl_url = json_get_str(tarballs, best, "")
let want_sha = json_get_str(checksums, best, "")

# 3. Download binary tarball (follows cross-origin 302 redirect) & verify SHA-256
ensure_dir(out_dir)
let tgz_path = path_join([out_dir, pkg + "-" + best + ".tar.gz"])
let dl = https_download_ca(dl_url, tgz_path, ca_path)
if !dl["ok"] {
    eprintln("download failed: " + str(dl["error"]))
    exit(1)
}
if dl["sha256"] != want_sha {
    eprintln("sha256 mismatch!")
    exit(1)
}

# 4. Extract safely via exec_argv (zero shell invocation!)
let pkg_dir = path_join([out_dir, "packages", pkg])
ensure_dir(pkg_dir)
let ex = exec_argv(["tar", "-xzf", tgz_path, "-C", pkg_dir])
if !ex["ok"] {
    eprintln("tar failed: " + ex["err"])
    exit(1)
}

# 5. Read extracted manifest and write sub-lock.json
let pkg_manifest = json_parse(read_file(path_join([pkg_dir, "sub.json"])))
let lock = {
    "package": json_get_str(pkg_manifest, "name", ""),
    "version": json_get_str(pkg_manifest, "version", ""),
    "sha256": want_sha,
    "bytes": dl["bytes"]
}
write_file(path_join([out_dir, "sub-lock.json"]), json_stringify(lock))
println("INSTALLED " + pkg + "@" + best + " (" + str(dl["bytes"]) + " bytes)")
'''
        install_dir = os.path.join(workdir, "mini_subpkg_install")
        comp, rc = compile_and_run_subc(
            mini_subpkg_code,
            workdir,
            "mini_subpkg",
            extra_args=[
                "install", "http-kit", "^1.0.0",
                f"--registry=https://127.0.0.1:{reg_port}",
                f"--ca={ca_crt}",
                f"--dir={install_dir}",
            ],
        )
        lock_path = os.path.join(install_dir, "sub-lock.json")
        mod_path = os.path.join(install_dir, "packages", "http-kit", "src", "mod.sb")
        bin_path = os.path.join(install_dir, "packages", "http-kit", "data.bin")
        lock_ok = False
        if os.path.exists(lock_path):
            lock_data = json.load(open(lock_path, "r", encoding="utf-8"))
            lock_ok = (
                lock_data.get("package") == "http-kit"
                and lock_data.get("version") == "1.4.2"
                and lock_data.get("sha256") == tarball_sha
                and lock_data.get("bytes") == len(tarball)
            )
        bin_ok = (
            os.path.exists(bin_path)
            and open(bin_path, "rb").read() == b"\x00\x01\x02SUBPKG\x00\xff\xfe\x00END"
        )
        check(
            comp.returncode == 0
            and rc is not None
            and rc.returncode == 0
            and f"INSTALLED http-kit@1.4.2 ({len(tarball)} bytes)" in rc.stdout
            and os.path.exists(mod_path)
            and lock_ok
            and bin_ok,
            "standalone compiled pure-SUB mini-subpkg binary installs & verifies package end-to-end",
            f"comp={comp.returncode} cerr={comp.stderr!r} rc={rc.returncode if rc else None} "
            f"out={rc.stdout if rc else None!r} err={rc.stderr if rc else None!r} lock_ok={lock_ok} bin_ok={bin_ok}",
        )
    finally:
        reg_srv.shutdown()
        cdn_srv.shutdown()
        reg_srv.server_close()
        cdn_srv.server_close()


def main():
    workdir = tempfile.mkdtemp(prefix="subpkg_ready_")
    try:
        test_exec_and_exec_argv(workdir)
        test_json_stdlib(workdir)
        test_semver_fs_cli(workdir)
        test_https_redirects_and_mini_subpkg(workdir)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    print(f"\nResults: {PASSED} passed, {FAILED} failed")
    return 0 if FAILED == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
