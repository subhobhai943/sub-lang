#!/usr/bin/env python3
"""
End-to-end TLS 1.2/1.3 & HTTPS server/client verification suite for SUB.
Tests both interpreter (subi) and compiled C backend (subc / subc --via-c),
including certificate verification, hostname checks, mTLS, CRLF injection
sanitization, HTTP request smuggling rejection, Express-style routing,
security headers, and examples/https_server.sb.
"""

import http.client
import json
import os
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE_EXT = ".exe" if os.name == "nt" else ""
SUBI = os.path.join(ROOT, "subi" + EXE_EXT)
SUBC = os.path.join(ROOT, "subc" + EXE_EXT)


def sb_p(path):
    return path.replace("\\", "/")

failures = []


ANNOTATE = bool(os.environ.get("GITHUB_ACTIONS"))


def ok(name):
    print(f"  OK   {name}")


def fail(name, detail=""):
    print(f"  FAIL {name}: {detail}")
    failures.append(f"{name}: {detail}")
    if ANNOTATE:
        flat = " ".join(str(detail).split())[:800]
        print(f"::error::{name}{': ' + flat if flat else ''}")


def run_openssl(args):
    env = {**os.environ, "MSYS_NO_PATHCONV": "1", "MSYS2_ARG_CONV_EXCL": "*"}
    r = subprocess.run(["openssl"] + args, capture_output=True, text=True,
                       encoding="utf-8", errors="replace", timeout=20, env=env)
    if r.returncode != 0:
        raise RuntimeError(f"openssl {' '.join(args)} failed: {r.stderr}")


def generate_test_pki(td):
    """Generate a test CA, server cert (127.0.0.1/localhost), wrong-host cert,
    mismatched key, and client cert (for mTLS) in temporary directory td."""
    ca_key = os.path.join(td, "ca.key")
    ca_cert = os.path.join(td, "ca.crt")
    run_openssl([
        "req", "-x509", "-newkey", "rsa:2048", "-nodes",
        "-keyout", ca_key, "-out", ca_cert, "-days", "2",
        "-subj", "/CN=SUB-Test-CA",
        "-addext", "basicConstraints=critical,CA:TRUE",
        "-addext", "keyUsage=critical,keyCertSign,cRLSign",
        "-addext", "subjectKeyIdentifier=hash",
        "-addext", "authorityKeyIdentifier=keyid:always",
    ])

    def make_leaf(name, subj, san, ext_usage):
        key = os.path.join(td, f"{name}.key")
        csr = os.path.join(td, f"{name}.csr")
        crt = os.path.join(td, f"{name}.crt")
        ext = os.path.join(td, f"{name}.ext")
        run_openssl(["req", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", csr, "-subj", subj])
        with open(ext, "w") as f:
            f.write("basicConstraints=CA:FALSE\n")
            f.write("subjectKeyIdentifier=hash\n")
            f.write("authorityKeyIdentifier=keyid,issuer\n")
            f.write(f"extendedKeyUsage={ext_usage}\n")
            if san:
                f.write(f"subjectAltName={san}\n")
        run_openssl([
            "x509", "-req", "-in", csr, "-CA", ca_cert, "-CAkey", ca_key,
            "-CAcreateserial", "-out", crt, "-days", "2", "-extfile", ext
        ])
        return crt, key

    srv_crt, srv_key = make_leaf("server", "/CN=localhost", "DNS:localhost,IP:127.0.0.1", "serverAuth")
    wrong_crt, wrong_key = make_leaf("wrong", "/CN=example.invalid", "DNS:example.invalid", "serverAuth")
    cli_crt, cli_key = make_leaf("client", "/CN=sub-client", "DNS:sub-client", "clientAuth")

    # Separate untrusted self-signed cert
    untrusted_key = os.path.join(td, "untrusted.key")
    untrusted_crt = os.path.join(td, "untrusted.crt")
    run_openssl([
        "req", "-x509", "-newkey", "rsa:2048", "-nodes",
        "-keyout", untrusted_key, "-out", untrusted_crt, "-days", "2",
        "-subj", "/CN=localhost",
        "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1",
        "-addext", "subjectKeyIdentifier=hash",
        "-addext", "authorityKeyIdentifier=keyid:always",
    ])

    return {
        "ca_cert": ca_cert,
        "srv_crt": srv_crt, "srv_key": srv_key,
        "wrong_crt": wrong_crt, "wrong_key": wrong_key,
        "cli_crt": cli_crt, "cli_key": cli_key,
        "untrusted_crt": untrusted_crt, "untrusted_key": untrusted_key,
    }


def compile_sub(sb_path, out_path, mode):
    cmd = [SUBC, sb_path, "-o", out_path]
    if mode == "via-c":
        cmd.append("--via-c")
    elif mode == "native":
        cmd.append("--native")
    r = subprocess.run(cmd, capture_output=True, text=True,
                       encoding="utf-8", errors="replace", timeout=30)
    return r.returncode, r.stdout + r.stderr


def wait_for_file(path, proc, timeout=10.0):
    deadline = time.time() + timeout
    while not os.path.exists(path) and time.time() < deadline:
        if proc.poll() is not None:
            return False
        time.sleep(0.02)
    return os.path.exists(path)


def run_https_backend_suite(mode, pki):
    print(f"\n=== HTTPS Backend & Security Suite ({mode}) ===")
    with tempfile.TemporaryDirectory() as td:
        port_file = os.path.join(td, "port.txt")
        sb_path = os.path.join(td, "https_srv.sb")
        sb_code = f'''
import "https"

if !tls_is_ready() {{
    println("TLS_UNAVAILABLE:" + tls_last_error())
    exit(1)
}}

# Negative check: mismatched cert and key must fail cleanly
let bad_srv = https_listen("127.0.0.1", 0, "{sb_p(pki['srv_crt'])}", "{sb_p(pki['wrong_key'])}")
if bad_srv >= 0 {{
    println("BAD_KEY_ACCEPTED")
    https_close(bad_srv)
    exit(1)
}}
let mismatch_err = tls_last_error()

let srv = https_listen("127.0.0.1", 0, "{sb_p(pki['srv_crt'])}", "{sb_p(pki['srv_key'])}")
if srv < 0 {{
    println("LISTEN_ERR:" + tls_last_error())
    exit(1)
}}
let port = https_port(srv)
write_file("{sb_p(port_file)}", str(port) + "\\n" + tls_version() + "\\n" + mismatch_err)

let running = true
let count = 0
while running {{
    let conn = https_accept(srv)
    if conn < 0 {{
        continue
    }}
    let req = https_read_request(conn)
    if req == null {{
        https_close(conn)
        continue
    }}
    count = count + 1
    let m = req.method
    let p = req.path
    if m == "GET" && p == "/" {{
        let name = https_query_get(req.query, "name", "world")
        https_html(conn, 200, "<h1>Hi " + https_escape_html(name) + "</h1>")
    }} elif m == "GET" && p == "/info" {{
        https_json(conn, 200, "{{\\"proto\\":\\"" + https_escape_json(req.tls_protocol) + "\\",\\"cipher\\":\\"" + https_escape_json(req.tls_cipher) + "\\",\\"count\\":" + str(count) + "}}")
    }} elif m == "GET" && https_route_matches("/api/items/:id", p) {{
        let id = https_route_param("/api/items/:id", p, "id")
        https_json(conn, 200, "{{\\"id\\":\\"" + https_escape_json(id) + "\\"}}")
    }} elif m == "POST" && p == "/echo" {{
        let hdrs = {{
            "Content-Type": "application/json",
            "X-Test": "safe\\r\\nX-Injected: pwned"
        }}
        https_respond(conn, 200, hdrs, "{{\\"len\\":" + str(len(req.body)) + ",\\"body\\":\\"" + https_escape_json(req.body) + "\\"}}")
    }} elif m == "GET" && p == "/auth" {{
        let a = has_key(req.headers, "authorization") ? req.headers["authorization"] : ""
        let tok = https_bearer_from_header(a)
        if tok == "secret-42" {{
            https_json(conn, 200, "{{\\"ok\\":true}}")
        }} else {{
            https_unauthorized(conn, "Unauthorized")
        }}
    }} elif m == "GET" && p == "/quit" {{
        https_ok(conn, "bye")
        running = false
    }} else {{
        https_not_found(conn, "nope")
    }}
    https_close(conn)
}}
https_close(srv)
println("HTTPS_SRV_DONE:" + str(count))
'''
        with open(sb_path, "w") as f:
            f.write(sb_code)

        if mode == "subi":
            proc = subprocess.Popen([SUBI, sb_path], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    text=True, encoding="utf-8", errors="replace")
        else:
            exe_base = os.path.join(td, "https_srv_bin")
            rc, out = compile_sub(sb_path, exe_base, mode)
            if rc != 0:
                fail(f"https server compile ({mode})", out)
                return
            proc = subprocess.Popen([exe_base + EXE_EXT], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    text=True, encoding="utf-8", errors="replace")

        try:
            if not wait_for_file(port_file, proc):
                proc.kill()
                out, err = proc.communicate()
                fail(f"https server startup ({mode})", out + err)
                return

            lines = open(port_file).read().strip().splitlines()
            port = int(lines[0])
            ossl_ver = lines[1] if len(lines) > 1 else ""
            mismatch_err = lines[2] if len(lines) > 2 else ""
            if ("OpenSSL" in ossl_ver or "LibreSSL" in ossl_ver) and len(mismatch_err) > 0:
                ok(f"tls_version & mismatched key rejection ({mode})")
            else:
                fail(f"tls_version/key check ({mode})", f"ver={ossl_ver!r} err={mismatch_err!r}")

            ctx = ssl.create_default_context(cafile=pki["ca_cert"])

            # 1. GET / with XSS payload in query + security header check
            c = http.client.HTTPSConnection("127.0.0.1", port, context=ctx, timeout=5)
            c.request("GET", "/?name=<script>x</script>")
            r = c.getresponse()
            body = r.read().decode()
            hdrs = {k.lower(): v for k, v in r.getheaders()}
            c.close()
            if (r.status == 200
                    and "&lt;script&gt;x&lt;/script&gt;" in body
                    and hdrs.get("x-content-type-options") == "nosniff"
                    and hdrs.get("x-frame-options") == "DENY"
                    and "max-age=" in hdrs.get("strict-transport-security", "")):
                ok(f"HTTPS GET / HTML escaping + security headers ({mode})")
            else:
                fail(f"HTTPS GET / ({mode})", f"status={r.status} body={body!r} hdrs={hdrs}")

            # 2. GET /info -> TLS 1.2/1.3 negotiated protocol & cipher
            c = http.client.HTTPSConnection("localhost", port, context=ctx, timeout=5)
            c.request("GET", "/info")
            r = c.getresponse()
            info = json.loads(r.read().decode())
            c.close()
            if info.get("proto") in ("TLSv1.2", "TLSv1.3") and len(info.get("cipher", "")) > 4:
                ok(f"HTTPS TLS protocol & cipher ({info['proto']} / {info['cipher']}) ({mode})")
            else:
                fail(f"HTTPS /info ({mode})", repr(info))

            # 3. Express-style route params /api/items/:id
            c = http.client.HTTPSConnection("127.0.0.1", port, context=ctx, timeout=5)
            c.request("GET", "/api/items/item-99")
            r = c.getresponse()
            data = json.loads(r.read().decode())
            c.close()
            if r.status == 200 and data.get("id") == "item-99":
                ok(f"HTTPS Express-style :id routing ({mode})")
            else:
                fail(f"HTTPS :id routing ({mode})", f"{r.status} {data}")

            # 4. POST /echo (16KB encrypted body + CRLF response header injection stripped!)
            big_payload = "SUB_TLS_PAYLOAD_" * 1024
            c = http.client.HTTPSConnection("127.0.0.1", port, context=ctx, timeout=5)
            c.request("POST", "/echo", body=big_payload.encode(), headers={"Content-Type": "text/plain"})
            r = c.getresponse()
            data = json.loads(r.read().decode())
            hdrs = {k.lower(): v for k, v in r.getheaders()}
            c.close()
            if (r.status == 200
                    and data.get("len") == len(big_payload)
                    and data.get("body") == big_payload
                    and "x-injected" not in hdrs
                    and "\r" not in hdrs.get("x-test", "")):
                ok(f"HTTPS POST 16KB body + CRLF injection blocked ({mode})")
            else:
                fail(f"HTTPS POST /echo ({mode})", f"status={r.status} len={data.get('len')} hdrs={hdrs}")

            # 5. Auth route (401 without token, 200 with Bearer token)
            c = http.client.HTTPSConnection("127.0.0.1", port, context=ctx, timeout=5)
            c.request("GET", "/auth")
            r1 = c.getresponse()
            r1.read()
            c.close()

            c = http.client.HTTPSConnection("127.0.0.1", port, context=ctx, timeout=5)
            c.request("GET", "/auth", headers={"Authorization": "Bearer secret-42"})
            r2 = c.getresponse()
            d2 = json.loads(r2.read().decode())
            c.close()
            if r1.status == 401 and r2.status == 200 and d2.get("ok") is True:
                ok(f"HTTPS Bearer auth route 401/200 ({mode})")
            else:
                fail(f"HTTPS Bearer auth ({mode})", f"r1={r1.status} r2={r2.status} d2={d2}")

            # 6. HTTP request smuggling check (duplicate conflicting Content-Length rejected cleanly)
            raw_sock = socket.create_connection(("127.0.0.1", port), timeout=5)
            tls_sock = ctx.wrap_socket(raw_sock, server_hostname="127.0.0.1")
            tls_sock.sendall(
                b"POST /echo HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b"Content-Length: 4\r\nContent-Length: 9\r\n\r\ntest12345"
            )
            smuggle_resp = tls_sock.recv(1024)
            tls_sock.close()
            if smuggle_resp == b"":
                ok(f"HTTPS conflicting Content-Length smuggling rejected ({mode})")
            else:
                fail(f"HTTPS smuggling check ({mode})", f"expected empty close, got {smuggle_resp!r}")

            # 7. SUB's own HTTPS client (https_get_ca / https_post_json_ca / verify=true rejection)
            cli_sb = os.path.join(td, "https_client.sb")
            with open(cli_sb, "w") as f:
                f.write(f'''
import "https"

# Verified HTTPS GET against our CA must succeed
let r1 = https_get_ca("https://127.0.0.1:{port}/api/items/subclient", "{sb_p(pki['ca_cert'])}")
if r1 == null || r1.status != 200 || !r1.ok {{
    println("CLIENT_GET_FAIL:" + tls_last_error())
    exit(1)
}}

# Verified HTTPS POST against our CA must succeed
let r2 = https_post_json_ca("https://localhost:{port}/echo", "hello-from-sub-client", "{sb_p(pki['ca_cert'])}")
if r2 == null || r2.status != 200 || !contains(r2.body, "hello-from-sub-client") {{
    println("CLIENT_POST_FAIL:" + tls_last_error())
    exit(1)
}}

# Untrusted CA (default system store won't trust our temp CA) must FAIL verification!
let r3 = https_get("https://127.0.0.1:{port}/info")
if r3 != null {{
    println("CLIENT_VERIFY_BYPASS")
    exit(1)
}}

# Graceful shutdown via SUB HTTPS client
let r4 = https_get_ca("https://127.0.0.1:{port}/quit", "{sb_p(pki['ca_cert'])}")
if r4 == null || r4.status != 200 || r4.body != "bye" {{
    println("CLIENT_QUIT_FAIL")
    exit(1)
}}

println("SUB_CLIENT_OK:" + r1.protocol + ":" + r1.body)
''')
            if mode == "subi":
                cr = subprocess.run([SUBI, cli_sb], capture_output=True, text=True,
                                    encoding="utf-8", errors="replace", timeout=15)
            else:
                cli_exe_base = os.path.join(td, "https_client_bin")
                rc, out = compile_sub(cli_sb, cli_exe_base, mode)
                if rc != 0:
                    fail(f"SUB HTTPS client compile ({mode})", out)
                    return
                cr = subprocess.run([cli_exe_base + EXE_EXT], capture_output=True, text=True,
                                    encoding="utf-8", errors="replace", timeout=15)
            if cr.returncode == 0 and "SUB_CLIENT_OK:" in cr.stdout and "subclient" in cr.stdout:
                ok(f"SUB HTTPS client verified GET/POST + untrusted cert rejection ({mode})")
            else:
                fail(f"SUB HTTPS client ({mode})", f"rc={cr.returncode} out={cr.stdout} err={cr.stderr}")

            out, err = proc.communicate(timeout=10)
            if proc.returncode == 0 and "HTTPS_SRV_DONE:" in out:
                ok(f"HTTPS server clean exit ({mode})")
            else:
                fail(f"HTTPS server exit ({mode})", f"rc={proc.returncode} out={out} err={err}")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()


def run_hostname_and_mtls_suite(pki):
    print("\n=== TLS Hostname Verification & Mutual TLS (mTLS) Suite ===")
    with tempfile.TemporaryDirectory() as td:
        # 1. Wrong hostname cert must be rejected by tls_connect(..., verify=true, ca)
        port_file = os.path.join(td, "wrong_port.txt")
        srv_sb = os.path.join(td, "wrong_host_srv.sb")
        with open(srv_sb, "w") as f:
            f.write(f'''
import "tls"
let s = tls_server_start("127.0.0.1", 0, "{sb_p(pki['wrong_crt'])}", "{sb_p(pki['wrong_key'])}")
write_file("{sb_p(port_file)}", str(tls_port(s)))
let c = tls_accept(s)
if c >= 0 {{ tls_close(c) }}
tls_close(s)
''')
        proc = subprocess.Popen([SUBI, srv_sb], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                text=True, encoding="utf-8", errors="replace")
        try:
            if not wait_for_file(port_file, proc):
                fail("wrong-host server startup", "")
                return
            port = int(open(port_file).read().strip())
            cli_sb = os.path.join(td, "wrong_host_cli.sb")
            with open(cli_sb, "w") as f:
                f.write(f'''
import "tls"
let h = tls_client_connect_ca("127.0.0.1", {port}, "{sb_p(pki['ca_cert'])}")
println("CONNECT_RESULT:" + str(h))
''')
            cr = subprocess.run([SUBI, cli_sb], capture_output=True, text=True,
                                encoding="utf-8", errors="replace", timeout=10)
            if cr.returncode == 0 and "CONNECT_RESULT:-1" in cr.stdout:
                ok("tls_connect rejects certificate with mismatched hostname/SAN")
            else:
                fail("hostname mismatch check", cr.stdout + cr.stderr)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()

        # 2. Mutual TLS (mTLS): reject client without cert, accept client with CA-signed cert
        mtls_port_file = os.path.join(td, "mtls_port.txt")
        mtls_sb = os.path.join(td, "mtls_srv.sb")
        with open(mtls_sb, "w") as f:
            f.write(f'''
import "https"
let s = https_listen_mtls("127.0.0.1", 0, "{sb_p(pki['srv_crt'])}", "{sb_p(pki['srv_key'])}", "{sb_p(pki['ca_cert'])}")
if s < 0 {{ println("MTLS_ERR:" + tls_last_error()); exit(1) }}
write_file("{sb_p(mtls_port_file)}", str(https_port(s)))
let served = 0
while served < 1 {{
    let c = https_accept(s)
    if c < 0 {{ continue }}
    let req = https_read_request(c)
    if req != null {{
        https_json(c, 200, "{{\\"mtls\\":\\"verified\\"}}")
        served = served + 1
    }}
    https_close(c)
}}
https_close(s)
println("MTLS_OK")
''')
        proc = subprocess.Popen([SUBI, mtls_sb], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                text=True, encoding="utf-8", errors="replace")
        try:
            if not wait_for_file(mtls_port_file, proc):
                out, err = proc.communicate()
                fail("mTLS server startup", out + err)
                return
            port = int(open(mtls_port_file).read().strip())

            # Client WITHOUT client cert -> must fail handshake
            no_cert_ctx = ssl.create_default_context(cafile=pki["ca_cert"])
            rejected = False
            try:
                c = http.client.HTTPSConnection("127.0.0.1", port, context=no_cert_ctx, timeout=5)
                c.request("GET", "/")
                c.getresponse()
                c.close()
            except (ssl.SSLError, ConnectionResetError, BrokenPipeError, OSError):
                rejected = True

            # Client WITH valid CA-signed client cert -> must succeed
            mtls_ctx = ssl.create_default_context(cafile=pki["ca_cert"])
            mtls_ctx.load_cert_chain(certfile=pki["cli_crt"], keyfile=pki["cli_key"])
            c = http.client.HTTPSConnection("127.0.0.1", port, context=mtls_ctx, timeout=5)
            c.request("GET", "/secure")
            r = c.getresponse()
            body = json.loads(r.read().decode())
            c.close()

            out, err = proc.communicate(timeout=10)
            if rejected and r.status == 200 and body.get("mtls") == "verified" and "MTLS_OK" in out:
                ok("Mutual TLS (mTLS) rejects anonymous client and accepts verified client cert")
            else:
                fail("mTLS check", f"rejected={rejected} status={r.status} body={body} out={out} err={err}")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()


def run_example_and_native_decline_check(pki):
    print("\n=== examples/https_server.sb & subc --native check ===")
    # 1. Verify subc --native declines TLS clearly (and auto falls back to C backend)
    with tempfile.TemporaryDirectory() as td:
        ex = os.path.join(ROOT, "examples", "https_server.sb")
        r_x64 = subprocess.run(
            [SUBC, ex, "--target", "x86_64-linux", "-o", os.path.join(td, "nat_x64")],
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30
        )
        out_x64 = r_x64.stdout + r_x64.stderr
        if r_x64.returncode != 0 and "dynamic linking" in out_x64:
            ok("subc --target x86_64-linux clearly reports TLS requires dynamic linking (C backend)")
        else:
            fail("subc --target x86_64-linux decline", f"rc={r_x64.returncode} out={out_x64}")

        r_a64 = subprocess.run(
            [SUBC, ex, "--target", "aarch64-linux", "-o", os.path.join(td, "nat_a64")],
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30
        )
        out_a64 = r_a64.stdout + r_a64.stderr
        if r_a64.returncode != 0 and "dynamic linking" in out_a64:
            ok("subc --target aarch64-linux clearly reports TLS requires dynamic linking (C backend)")
        else:
            fail("subc --target aarch64-linux decline", f"rc={r_a64.returncode} out={out_a64}")

        # 2. Compile examples/https_server.sb with default `subc` (auto fallback to C) and run it!
        exe_base = os.path.join(td, "https_example_bin")
        rc_auto, out_auto = compile_sub(ex, exe_base, "auto")
        if rc_auto != 0:
            fail("subc auto compile examples/https_server.sb", out_auto)
            return
        ok("subc auto-compiled examples/https_server.sb")

        # Find a free port and launch the compiled example server
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            port = s.getsockname()[1]

        env = os.environ.copy()
        env["API_TOKEN"] = "demo-token-xyz"
        proc = subprocess.Popen(
            [exe_base + EXE_EXT, str(port), pki["srv_crt"], pki["srv_key"]],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            encoding="utf-8", errors="replace", env=env
        )
        try:
            ctx = ssl.create_default_context(cafile=pki["ca_cert"])
            # Wait for port to accept connections
            ready = False
            for _ in range(50):
                if proc.poll() is not None:
                    break
                try:
                    c = http.client.HTTPSConnection("127.0.0.1", port, context=ctx, timeout=2)
                    c.request("GET", "/health")
                    r = c.getresponse()
                    health = json.loads(r.read().decode())
                    c.close()
                    if r.status == 200 and health.get("status") == "ok":
                        ready = True
                        break
                except Exception:
                    time.sleep(0.05)
            if not ready:
                proc.kill()
                out, err = proc.communicate()
                fail("examples/https_server.sb /health", out + err)
                return
            ok("examples/https_server.sb compiled binary serves /health over TLS")

            # Verify protected endpoint with API_TOKEN
            c = http.client.HTTPSConnection("127.0.0.1", port, context=ctx, timeout=5)
            c.request("GET", "/api/secret", headers={"Authorization": "Bearer demo-token-xyz"})
            r = c.getresponse()
            sec = json.loads(r.read().decode())
            c.close()
            if r.status == 200 and sec.get("access") == "granted":
                ok("examples/https_server.sb /api/secret Bearer auth works")
            else:
                fail("examples/https_server.sb /api/secret", f"{r.status} {sec}")

            # Stop server cleanly
            c = http.client.HTTPSConnection("127.0.0.1", port, context=ctx, timeout=5)
            c.request("GET", "/quit")
            r = c.getresponse()
            r.read()
            c.close()
            out, err = proc.communicate(timeout=10)
            if proc.returncode == 0 and "HTTPS server stopped" in out:
                ok("examples/https_server.sb clean shutdown")
            else:
                fail("examples/https_server.sb shutdown", f"rc={proc.returncode} out={out} err={err}")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()


def main():
    if not shutil.which("openssl"):
        print("SKIP: openssl CLI not installed")
        sys.exit(0)
    with tempfile.TemporaryDirectory() as pki_dir:
        pki = generate_test_pki(pki_dir)
        run_https_backend_suite("subi", pki)
        run_https_backend_suite("via-c", pki)
        run_hostname_and_mtls_suite(pki)
        run_example_and_native_decline_check(pki)

    print("\n" + "=" * 40)
    if failures:
        print(f"{len(failures)} TLS/HTTPS test(s) FAILED:")
        for f in failures:
            print("  -", f)
        sys.exit(1)
    print("All TLS & HTTPS tests passed.")


if __name__ == "__main__":
    main()
