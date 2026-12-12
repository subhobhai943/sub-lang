#!/usr/bin/env python3
"""
End-to-end tests for TCP socket listener/client, HTTP server, time builtins,
and FFI (procedural + declarative) across subi, subc --native, and subc --via-c.
"""

import http.client
import json
import os
import platform
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE_EXT = ".exe" if os.name == "nt" else ""
SUBI = os.path.join(ROOT, "subi" + EXE_EXT)
SUBC = os.path.join(ROOT, "subc" + EXE_EXT)


def sb_p(path):
    return path.replace("\\", "/")

failures = []


def fail(name, detail=""):
    print(f"  FAIL {name}: {detail}")
    failures.append(f"{name}: {detail}")


def ok(name):
    print(f"  OK   {name}")


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def compile_sub(sb_path, out_path, mode):
    cmd = [SUBC, sb_path, "-o", out_path]
    env = os.environ.copy()
    if mode == "native":
        cmd.append("--native")
        env["PATH"] = "/nonexistent"
    elif mode == "via-c":
        cmd.append("--via-c")
    r = subprocess.run(cmd, env=env, capture_output=True, text=True,
                       encoding="utf-8", errors="replace", timeout=30)
    return r.returncode, r.stdout + r.stderr


def run_tcp_suite(mode):
    print(f"\n=== TCP socket suite ({mode}) ===")
    with tempfile.TemporaryDirectory() as td:
        port_file = os.path.join(td, "port.txt")

        # Start a Python TCP echo server for tcp_connect test
        py_port = free_port()
        py_stop = threading.Event()

        def py_echo():
            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", py_port))
            srv.listen(4)
            srv.settimeout(0.1)
            while not py_stop.is_set():
                try:
                    c, _ = srv.accept()
                except socket.timeout:
                    continue
                data = c.recv(1024)
                c.sendall(b"PY:" + data)
                c.close()
            srv.close()

        t = threading.Thread(target=py_echo, daemon=True)
        t.start()

        sb_path = os.path.join(td, "tcp_test.sb")
        dead_port = free_port()
        sb_code = f'''
let srv = tcp_listen("127.0.0.1", 0)
if srv < 0 {{
    println("LISTEN_ERR")
    exit(1)
}}
let port = tcp_port(srv)
let dup = tcp_listen("127.0.0.1", port)
if dup >= 0 {{
    println("EXPECTED_BIND_FAIL")
    tcp_close(dup)
    exit(1)
}}

# Test tcp_connect to Python echo server + failed connect
let bad_c = tcp_connect("127.0.0.1", {dead_port})
let pc = tcp_connect("127.0.0.1", {py_port})
tcp_write(pc, "sub-client")
let py_resp = tcp_read(pc, 1024)
tcp_close(pc)

write_file("{sb_p(port_file)}", str(port) + "\\n" + str(bad_c) + "\\n" + py_resp)

# Accept 2 connections: 1) normal echo, 2) immediate disconnect (SIGPIPE safety)
let cli1 = tcp_accept(srv)
let peer1 = tcp_peer(cli1)
let msg1 = tcp_read(cli1, 1024)
tcp_write(cli1, "ACK:" + msg1 + "|PEER:" + peer1)
tcp_close(cli1)

let cli2 = tcp_accept(srv)
sleep_ms(30)
let w2 = tcp_write(cli2, "after-close-1")
let w3 = tcp_write(cli2, "after-close-2")
tcp_close(cli2)
tcp_close(srv)
println("TCP_DONE:" + str(w2) + ":" + str(w3))
'''
        open(sb_path, "w").write(sb_code)

        if mode == "subi":
            proc = subprocess.Popen([SUBI, sb_path], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    text=True, encoding="utf-8", errors="replace")
        else:
            exe = os.path.join(td, "tcp_bin")
            rc, out = compile_sub(sb_path, exe, mode)
            if rc != 0:
                py_stop.set()
                fail(f"tcp compile ({mode})", out)
                return
            proc = subprocess.Popen([exe + EXE_EXT], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    text=True, encoding="utf-8", errors="replace")

        try:
            deadline = time.time() + 10
            while not os.path.exists(port_file) and time.time() < deadline:
                if proc.poll() is not None:
                    break
                time.sleep(0.02)
            if not os.path.exists(port_file):
                proc.kill()
                out, err = proc.communicate()
                fail(f"tcp startup ({mode})", out + err)
                return

            lines = open(port_file).read().strip().splitlines()
            srv_port = int(lines[0])
            bad_c = int(lines[1])
            py_resp = lines[2]

            if bad_c == -1:
                ok(f"tcp_connect refused port returns -1 ({mode})")
            else:
                fail(f"tcp_connect refused port ({mode})", f"got {bad_c}")

            if py_resp == "PY:sub-client":
                ok(f"tcp_connect + tcp_write + tcp_read ({mode})")
            else:
                fail(f"tcp_connect echo ({mode})", repr(py_resp))

            # Client 1: normal echo + peer
            c1 = socket.create_connection(("127.0.0.1", srv_port), timeout=5)
            c1.sendall(b"ping-tcp")
            resp1 = c1.recv(4096).decode()
            c1.close()
            if resp1.startswith("ACK:ping-tcp|PEER:127.0.0.1:"):
                ok(f"tcp_listen/accept/read/write/peer ({mode})")
            else:
                fail(f"tcp echo ({mode})", repr(resp1))

            # Client 2: immediate close (ensure server survives without SIGPIPE)
            c2 = socket.create_connection(("127.0.0.1", srv_port), timeout=5)
            c2.close()

            out, err = proc.communicate(timeout=10)
            if proc.returncode == 0 and "TCP_DONE:" in out:
                ok(f"tcp server clean exit & SIGPIPE safety ({mode})")
            else:
                fail(f"tcp server exit ({mode})", f"rc={proc.returncode} out={out} err={err}")
        finally:
            py_stop.set()
            if proc.poll() is None:
                proc.kill()


def run_http_suite(mode):
    print(f"\n=== HTTP server suite ({mode}) ===")
    with tempfile.TemporaryDirectory() as td:
        port_file = os.path.join(td, "http_port.txt")
        sb_path = os.path.join(td, "http_test.sb")
        sb_code = f'''
import "http"

let srv = tcp_listen("127.0.0.1", 0)
if srv < 0 {{
    println("HTTP_LISTEN_FAIL")
    exit(1)
}}
let port = tcp_port(srv)
let t0 = time_ms()
write_file("{sb_p(port_file)}", str(port))

let running = true
while running {{
    let cli = tcp_accept(srv)
    if cli < 0 {{
        continue
    }}
    let req = http_read_request(cli)
    if req == null {{
        tcp_close(cli)
        continue
    }}
    let m = req.method
    let p = req.path
    if m == "GET" && p == "/" {{
        http_ok(cli, "Hello from SUB")
    }} elif m == "GET" && p == "/api/greet" {{
        let name = http_query_get(req.query, "name", "anon")
        http_json_response(cli, 200, "{{\\"greeting\\":\\"Hello, " + name + "\\"}}")
    }} elif m == "POST" && p == "/api/echo" {{
        let hdrs = req.headers
        let xh = ""
        if has_key(hdrs, "x-custom") {{
            xh = hdrs["x-custom"]
        }}
        http_json_response(cli, 200, "{{\\"header\\":\\"" + xh + "\\",\\"body\\":" + req.body + "}}")
    }} elif m == "GET" && p == "/custom" {{
        let rh = {{"Content-Type": "text/plain", "X-Powered-By": "SUB-Lang"}}
        http_respond(cli, 201, rh, "created")
    }} elif m == "GET" && p == "/quit" {{
        http_ok(cli, "bye")
        running = false
    }} else {{
        http_not_found(cli, "missing:" + p)
    }}
    tcp_close(cli)
}}
let dt = time_ms() - t0
tcp_close(srv)
println("HTTP_EXIT:" + str(dt >= 0))
'''
        open(sb_path, "w").write(sb_code)

        if mode == "subi":
            proc = subprocess.Popen([SUBI, sb_path], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    text=True, encoding="utf-8", errors="replace")
        else:
            exe = os.path.join(td, "http_bin")
            rc, out = compile_sub(sb_path, exe, mode)
            if rc != 0:
                fail(f"http compile ({mode})", out)
                return
            proc = subprocess.Popen([exe + EXE_EXT], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    text=True, encoding="utf-8", errors="replace")

        try:
            deadline = time.time() + 10
            while not os.path.exists(port_file) and time.time() < deadline:
                if proc.poll() is not None:
                    break
                time.sleep(0.02)
            if not os.path.exists(port_file):
                proc.kill()
                out, err = proc.communicate()
                fail(f"http startup ({mode})", out + err)
                return

            port = int(open(port_file).read().strip())

            # 1. Empty close (tests req == null handling)
            s0 = socket.create_connection(("127.0.0.1", port), timeout=5)
            s0.close()

            # 2. GET /
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            conn.request("GET", "/")
            r = conn.getresponse()
            body = r.read().decode()
            conn.close()
            if r.status == 200 and body == "Hello from SUB":
                ok(f"http GET / ({mode})")
            else:
                fail(f"http GET / ({mode})", f"status={r.status} body={body!r}")

            # 3. GET /api/greet?name=World%2042
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            conn.request("GET", "/api/greet?name=World%2042")
            r = conn.getresponse()
            data = json.loads(r.read().decode())
            conn.close()
            if r.status == 200 and data == {"greeting": "Hello, World 42"}:
                ok(f"http query string + json ({mode})")
            else:
                fail(f"http query ({mode})", repr(data))

            # 4. Split-packet POST /api/echo (tests Content-Length loop!)
            raw_hdr = (
                "POST /api/echo HTTP/1.1\r\n"
                f"Host: 127.0.0.1:{port}\r\n"
                "Content-Type: application/json\r\n"
                "X-Custom: sub-test\r\n"
                "Content-Length: 14\r\n"
                "Connection: close\r\n\r\n"
            ).encode()
            raw_body = b'{"msg":"ping"}'
            s = socket.create_connection(("127.0.0.1", port), timeout=5)
            s.sendall(raw_hdr)
            time.sleep(0.02)
            s.sendall(raw_body[:5])
            time.sleep(0.02)
            s.sendall(raw_body[5:])
            resp_raw = b""
            while True:
                chunk = s.recv(4096)
                if not chunk:
                    break
                resp_raw += chunk
            s.close()
            _, _, resp_body = resp_raw.partition(b"\r\n\r\n")
            parsed = json.loads(resp_body.decode())
            if parsed == {"header": "sub-test", "body": {"msg": "ping"}}:
                ok(f"http split-packet POST + headers ({mode})")
            else:
                fail(f"http POST ({mode})", repr(parsed))

            # 5. Custom headers via http_respond
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            conn.request("GET", "/custom")
            r = conn.getresponse()
            b = r.read().decode()
            xp = r.getheader("X-Powered-By")
            conn.close()
            if r.status == 201 and b == "created" and xp == "SUB-Lang":
                ok(f"http_respond custom headers ({mode})")
            else:
                fail(f"http_respond ({mode})", f"status={r.status} b={b!r} xp={xp!r}")

            # 6. 404
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            conn.request("GET", "/missing")
            r = conn.getresponse()
            b = r.read().decode()
            conn.close()
            if r.status == 404 and b == "missing:/missing":
                ok(f"http 404 ({mode})")
            else:
                fail(f"http 404 ({mode})", f"status={r.status} b={b!r}")

            # 7. Quit
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            conn.request("GET", "/quit")
            r = conn.getresponse()
            r.read()
            conn.close()

            out, err = proc.communicate(timeout=10)
            if proc.returncode == 0 and "HTTP_EXIT:true" in out:
                ok(f"http server clean exit ({mode})")
            else:
                fail(f"http exit ({mode})", f"rc={proc.returncode} out={out} err={err}")
        finally:
            if proc.poll() is None:
                proc.kill()


def run_ffi_suite():
    print("\n=== FFI suite (subi, subc default, subc --via-c) ===")
    with tempfile.TemporaryDirectory() as td:
        c_src = os.path.join(td, "testffi.c")
        is_darwin = (sys.platform == "darwin")
        is_win = (os.name == "nt")
        if is_darwin:
            so_path = os.path.join(td, "libtestffi.dylib")
        elif is_win:
            so_path = os.path.join(td, "testffi.dll")
        else:
            so_path = os.path.join(td, "libtestffi.so")
        open(c_src, "w").write(r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#define FFI_EXPORT __declspec(dllexport)
#else
#define FFI_EXPORT
#endif

FFI_EXPORT int64_t add64(int64_t a, int64_t b) { return a + b; }
FFI_EXPORT double mix_calc(int64_t a, double b, int64_t c, double d) {
    return (double)a * b + (double)c * d;
}
FFI_EXPORT const char* greet_c(const char* name) {
    static char buf[256];
    snprintf(buf, sizeof(buf), "hi,%s", name ? name : "");
    return buf;
}
FFI_EXPORT void fill_buf(char* buf, int64_t val) {
    if (buf) snprintf(buf, 64, "v=%lld", (long long)val);
}
FFI_EXPORT int64_t sum8(int64_t a, int64_t b, int64_t c, int64_t d,
             int64_t e, int64_t f, int64_t g, int64_t h) {
    return a + b + c + d + e + f + g + h;
}
FFI_EXPORT int64_t magic42(void) { return 42; }
FFI_EXPORT int64_t is_pos(int64_t a) { return a > 0 ? 5 : 0; }
FFI_EXPORT double add_d(double a, double b) { return a + b; }
''')
        cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc") or shutil.which("clang") or "gcc"
        if is_darwin:
            cc_flags = ["-dynamiclib", "-fPIC"]
        elif is_win:
            cc_flags = ["-shared"]
        else:
            cc_flags = ["-shared", "-fPIC"]
        r = subprocess.run([cc, *cc_flags, c_src, "-o", so_path],
                           capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        if r.returncode != 0:
            fail("compile testffi shared lib", r.stderr)
            return

        so_sb = sb_p(so_path)

        # 1. Procedural FFI test
        proc_sb = os.path.join(td, "ffi_proc.sb")
        open(proc_sb, "w").write(f'''
let bad = ffi_open("/definitely/missing/lib.so")
let err = ffi_error()
let lib = ffi_open("{so_sb}")
let s_add = ffi_sym(lib, "add64")
let s_mix = ffi_sym(lib, "mix_calc")
let s_grt = ffi_sym(lib, "greet_c")
let s_fil = ffi_sym(lib, "fill_buf")
let s_sum = ffi_sym(lib, "sum8")
let s_nope = ffi_sym(lib, "no_such_sym")

let r1 = ffi_call_int(s_add, [10000000000, 23456789012])
let r2 = ffi_call_float(s_mix, [2, 3.5, 4, 1.25])
let r3 = ffi_call_str(s_grt, ["sub"])
let buf = ffi_alloc(64)
ffi_call_void(s_fil, [buf, 99])
let r4 = ffi_read_str(buf)
ffi_write_bytes(buf, "custom")
let r5 = ffi_read_str(buf)
ffi_free(buf)
let r6 = ffi_call_int(s_sum, [1, 2, 3, 4, 5, 6, 7, 8])
let closed = ffi_close(lib)

println(str(bad) + "|" + str(len(err) > 0) + "|" + str(s_nope))
println(str(r1) + "|" + str(r2) + "|" + r3 + "|" + r4 + "|" + r5 + "|" + str(r6) + "|" + str(closed))
''')

        # 2. Declarative FFI block test (both { } and end forms + libm)
        decl_sb = os.path.join(td, "ffi_decl.sb")
        open(decl_sb, "w").write(f'''
ffi "{so_sb}" {{
    fn add64(a: int, b: int): int
    fn mix_calc(a: int, b: float, c: int, d: float): float
    fn greet_c(name: string): string
    fn fill_buf(buf: ptr, val: int): void
}}

ffi
    library: "{so_sb}"
    function sum8(a: int, b: int, c: int, d: int, e: int, f: int, g: int, h: int): int
end

let buf = ffi_alloc(64)
fill_buf(buf, 42)
let s = ffi_read_str(buf)
ffi_free(buf)

println(str(add64(15, 27)) + "|" + str(mix_calc(3, 2.5, 2, 1.5)) + "|" + greet_c("ffi") + "|" + s + "|" + str(sum8(1, 2, 3, 4, 5, 6, 7, 8)))
''')

        expected_proc = "-1|true|-1\n33456789012|12|hi,sub|v=99|custom|36|true"
        expected_decl = "42|10.5|hi,ffi|v=42|36"

        for label, sb, exp in [("ffi_proc", proc_sb, expected_proc), ("ffi_decl", decl_sb, expected_decl)]:
            # subi
            ri = subprocess.run([SUBI, sb], capture_output=True, text=True,
                                encoding="utf-8", errors="replace", timeout=15)
            if ri.returncode == 0 and ri.stdout.strip().endswith(exp):
                ok(f"subi: {label}")
            else:
                fail(f"subi: {label}", f"rc={ri.returncode} out={ri.stdout!r} err={ri.stderr!r}")

            # subc default (auto-fallback to C with -ldl)
            exe1 = os.path.join(td, f"{label}_auto")
            rc1, out1 = compile_sub(sb, exe1, "auto")
            if rc1 != 0:
                fail(f"subc auto compile: {label}", out1)
            else:
                rr1 = subprocess.run([exe1 + EXE_EXT], capture_output=True, text=True,
                                     encoding="utf-8", errors="replace", timeout=15)
                if rr1.returncode == 0 and rr1.stdout.strip().endswith(exp):
                    ok(f"subc auto: {label}")
                else:
                    fail(f"subc auto run: {label}", f"rc={rr1.returncode} out={rr1.stdout!r} err={rr1.stderr!r}")

            # subc --via-c
            exe2 = os.path.join(td, f"{label}_c")
            rc2, out2 = compile_sub(sb, exe2, "via-c")
            if rc2 != 0:
                fail(f"subc via-c compile: {label}", out2)
            else:
                rr2 = subprocess.run([exe2 + EXE_EXT], capture_output=True, text=True,
                                     encoding="utf-8", errors="replace", timeout=15)
                if rr2.returncode == 0 and rr2.stdout.strip().endswith(exp):
                    ok(f"subc via-c: {label}")
                else:
                    fail(f"subc via-c run: {label}", f"rc={rr2.returncode} out={rr2.stdout!r} err={rr2.stderr!r}")

        # Verify native backend rejects FFI clearly (works on all host OSes via --target)
        exe_n = os.path.join(td, "ffi_native_rej")
        env_bare = os.environ.copy()
        env_bare["PATH"] = "/nonexistent"
        rn = subprocess.run([SUBC, decl_sb, "--target", "x86_64-linux", "-o", exe_n],
                            env=env_bare, capture_output=True, text=True,
                            encoding="utf-8", errors="replace", timeout=30)
        rcn, outn = rn.returncode, rn.stdout + rn.stderr
        if rcn != 0 and "dynamic linking" in outn:
            ok("subc --native rejects FFI clearly")
        else:
            fail("subc --native FFI error", f"rc={rcn} out={outn!r}")

        # 3. FFI edge cases (0-arg, bool return, generic ffi_call, int->float coercion, libc collision, byte array, double close)
        if is_darwin:
            libc_name = "/usr/lib/libSystem.B.dylib"
        elif is_win:
            libc_name = "msvcrt.dll"
        elif sys.platform.startswith("freebsd"):
            libc_name = "libc.so.7"
        elif sys.platform.startswith(("openbsd", "netbsd", "dragonfly")):
            libc_name = "libc.so"
        else:
            libc_name = "libc.so.6"
        edge_sb = os.path.join(td, "ffi_edge.sb")
        open(edge_sb, "w").write(f'''
ffi {{
    library: "{so_sb}"
    fn add64(a: int, b: int): int
    fn magic42(): int
    fn add_d(a: float, b: float): float
}}
ffi "{libc_name}" {{
    fn strlen(s: string): int
}}

let h_self = ffi_open("")
let h_null = ffi_open(null)
let h_lib = ffi_open("{so_sb}")
let s_add = ffi_sym(h_lib, "add64")
let s_pos = ffi_sym(h_lib, "is_pos")
let s_grt = ffi_sym(h_lib, "greet_c")
let s_fil = ffi_sym(h_lib, "fill_buf")
let s_mag = ffi_sym(h_lib, "magic42")
let zero_ptr = ffi_alloc(0)
let empty_s = ffi_read_str(0)
let g_i = ffi_call(s_add, "int", [10, 32])
let g_b = ffi_call(s_add, "bool", [0, 0])
let g_b2 = ffi_call(s_pos, "bool", [7])
let g_s = ffi_call(s_grt, "string", ["gen"])
let g_0 = ffi_call_int(s_mag, [])
let b2 = ffi_alloc(32)
ffi_call(s_fil, "void", [b2, 7])
let r_v = ffi_read_str(b2)
let bw = ffi_write_bytes(b2, [65, 66, 67, 0])
let r_arr = ffi_read_str(b2)
ffi_free(b2)
ffi_free(zero_ptr)
let c1 = ffi_close(h_lib)
let c2 = ffi_close(h_lib)
let cs = true
if h_self >= 0 {{ cs = ffi_close(h_self) }}
let cn = true
if h_null >= 0 {{ cn = ffi_close(h_null) }}

println(str(add64(3, 4)) + "|" + str(magic42()) + "|" + str(add_d(2, 3)) + "|" + str(strlen("hello")) + "|" + empty_s + "|" + str(g_i) + "|" + str(g_b) + "|" + str(g_b2 == true) + "|" + g_s + "|" + str(g_0) + "|" + r_v + "|" + str(bw) + "|" + r_arr + "|" + str(c1) + "|" + str(c2) + "|" + str(h_self >= 0) + "|" + str(h_null >= 0) + "|" + str(cs) + "|" + str(cn))
''')
        exp_edge = "7|42|5|5||42|false|true|hi,gen|42|v=7|4|ABC|true|false|true|true|true|true"
        for mode in ("subi", "auto", "via-c"):
            if mode == "subi":
                r = subprocess.run([SUBI, edge_sb], capture_output=True, text=True,
                                   encoding="utf-8", errors="replace", timeout=15)
                rc, out = r.returncode, r.stdout + r.stderr
                stdout = r.stdout
            else:
                exe = os.path.join(td, f"ffi_edge_{mode}")
                rc, out = compile_sub(edge_sb, exe, mode)
                if rc == 0:
                    r = subprocess.run([exe + EXE_EXT], capture_output=True, text=True,
                                       encoding="utf-8", errors="replace", timeout=15)
                    rc, out, stdout = r.returncode, r.stdout + r.stderr, r.stdout
                else:
                    stdout = ""
            if rc == 0 and stdout.strip().endswith(exp_edge):
                ok(f"{mode}: ffi_edge")
            else:
                fail(f"{mode}: ffi_edge", f"rc={rc} out={out!r}")


def run_edge_suite(mode):
    print(f"\n=== Server & Time Edge Cases ({mode}) ===")
    with tempfile.TemporaryDirectory() as td:
        port_file = os.path.join(td, "edge_port.txt")
        sb_path = os.path.join(td, "edge_srv.sb")
        sb_code = f'''
import "http"

# Invalid fd & port checks
let e1 = tcp_accept(-1)
let e2 = tcp_write(-1, "x")
let e3 = tcp_close(-1)
let e4 = tcp_port(-1)
let e5 = tcp_peer(-1)
let e6 = http_read_request(-1)
let e7 = tcp_listen("127.0.0.1", -1)
let e8 = tcp_listen("127.0.0.1", 70000)
let e9 = tcp_connect("127.0.0.1", 0)
if e1 != -1 || e2 != -1 || e3 != false || e4 != -1 || e5 != "" || e6 != null || e7 != -1 || e8 != -1 || e9 != -1 {{
    println("BAD_FD_CHECK:" + str(e1) + ":" + str(e2) + ":" + str(e3) + ":" + str(e4) + ":" + e5)
    exit(1)
}}

# Time monotonicity and sleep_ms
let t1 = time_ms()
sleep_ms(45)
let t2 = time_ms()
if t2 < t1 + 25 {{
    println("SLEEP_TOO_SHORT:" + str(t2 - t1))
    exit(1)
}}

# tcp_listen 0.0.0.0:0
let srv = tcp_listen("0.0.0.0", 0)
let port = tcp_port(srv)
if srv < 0 || port <= 0 {{
    println("LISTEN0_FAIL")
    exit(1)
}}

# http helpers edge checks
let rm1 = http_route_match("/users/1", "/users/")
let rm2 = http_route_match("/other/1", "/users/")
let st418 = http_status_text(418)
let st299 = http_status_text(299)
if !rm1 || rm2 || st418 != "Error" || st299 != "OK" {{
    println("HELPER_FAIL:" + str(rm1) + ":" + str(rm2) + ":" + st418 + ":" + st299)
    exit(1)
}}

write_file("{sb_p(port_file)}", str(port))

# Conn 1: raw tcp_read 1-arg form
let c1 = tcp_accept(srv)
let d1 = tcp_read(c1)
tcp_write(c1, "RAW:" + d1)
tcp_close(c1)

# Conn 2: LF-only HTTP request + large payload (> 20 KB) + unknown status 418
let c2 = tcp_accept(srv)
let req2 = http_read_request(c2)
if req2 == null {{
    println("REQ2_NULL")
    exit(1)
}}
http_send_response(c2, 418, "text/plain", "LEN:" + str(len(req2.body)) + ":HDR:" + req2.headers["x-lf"])
tcp_close(c2)

# Conn 3: http_respond with empty headers {{}} + unknown status 299
let c3 = tcp_accept(srv)
let req3 = http_read_request(c3)
let empty_h = {{}}
http_respond(c3, 299, empty_h, "EMPTY_HDR_OK")
tcp_close(c3)

# Conn 4: mixed LF/CRLF + multi-space + >8 headers + explicit Content-Length/Connection in http_respond
let c4 = tcp_accept(srv)
let req4 = http_read_request(c4)
let h4 = req4.headers
let out4 = req4.method + "|" + req4.path + "|" + h4["x-h0"] + "|" + h4["x-h11"]
http_respond(c4, 200, {{"Content-Type": "text/plain", "Content-Length": str(len(out4)), "Connection": "close"}}, out4)
tcp_close(c4)

tcp_close(srv)
println("EDGE_DONE")
'''
        open(sb_path, "w").write(sb_code)

        if mode == "subi":
            proc = subprocess.Popen([SUBI, sb_path], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    text=True, encoding="utf-8", errors="replace")
        else:
            exe = os.path.join(td, "edge_bin")
            rc, out = compile_sub(sb_path, exe, mode)
            if rc != 0:
                fail(f"edge compile ({mode})", out)
                return
            proc = subprocess.Popen([exe + EXE_EXT], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    text=True, encoding="utf-8", errors="replace")

        try:
            deadline = time.time() + 10
            while not os.path.exists(port_file) and time.time() < deadline:
                if proc.poll() is not None:
                    break
                time.sleep(0.02)
            if not os.path.exists(port_file):
                proc.kill()
                out, err = proc.communicate()
                fail(f"edge startup ({mode})", out + err)
                return

            port = int(open(port_file).read().strip())

            # 1. tcp_read(fd) 1-arg
            s1 = socket.create_connection(("127.0.0.1", port), timeout=5)
            s1.sendall(b"one-arg-read")
            r1 = s1.recv(4096).decode()
            s1.close()
            if r1 == "RAW:one-arg-read":
                ok(f"tcp_read 1-arg ({mode})")
            else:
                fail(f"tcp_read 1-arg ({mode})", repr(r1))

            # 2. LF-only HTTP headers + 24 KB body + status 418
            big_body = ("Z" * 24576).encode()
            lf_req = (
                f"POST /big HTTP/1.1\nHost: localhost\nX-LF: lf-ok\nContent-Length: {len(big_body)}\n\n"
            ).encode() + big_body
            s2 = socket.create_connection(("127.0.0.1", port), timeout=5)
            s2.sendall(lf_req)
            resp2 = b""
            while True:
                ch = s2.recv(4096)
                if not ch:
                    break
                resp2 += ch
            s2.close()
            hdr2, _, body2 = resp2.partition(b"\r\n\r\n")
            if b"418 " in hdr2 and body2 == b"LEN:24576:HDR:lf-ok":
                ok(f"LF headers + 24KB body + status 418 ({mode})")
            else:
                fail(f"LF+24KB ({mode})", f"hdr={hdr2!r} body={body2!r}")

            # 3. http_respond with {} + status 299
            s3 = socket.create_connection(("127.0.0.1", port), timeout=5)
            s3.sendall(b"GET /emptyhdr HTTP/1.1\r\nHost: localhost\r\n\r\n")
            resp3 = b""
            while True:
                ch = s3.recv(4096)
                if not ch:
                    break
                resp3 += ch
            s3.close()
            hdr3, _, body3 = resp3.partition(b"\r\n\r\n")
            if b"299 " in hdr3 and body3 == b"EMPTY_HDR_OK":
                ok(f"http_respond empty headers + 299 ({mode})")
            else:
                fail(f"http_respond empty headers ({mode})", f"hdr={hdr3!r} body={body3!r}")

            # 4. Mixed LF/CRLF + multi-space + 12 headers + no duplicate Content-Length/Connection
            s4 = socket.create_connection(("127.0.0.1", port), timeout=5)
            extra_hdrs = "".join(f"X-H{i}: v{i}\r\n" for i in range(12))
            s4.sendall(f"GET   /multi   HTTP/1.1\nHost: localhost\r\n{extra_hdrs}\r\n".encode())
            resp4 = b""
            while True:
                ch = s4.recv(4096)
                if not ch:
                    break
                resp4 += ch
            s4.close()
            hdr4, _, body4 = resp4.partition(b"\r\n\r\n")
            if (body4 == b"GET|/multi|v0|v11" and
                hdr4.lower().count(b"content-length:") == 1 and
                hdr4.lower().count(b"connection:") == 1):
                ok(f"mixed LF/CRLF + >8 headers + no duplicate CL/Conn ({mode})")
            else:
                fail(f"mixed+12hdr ({mode})", f"hdr={hdr4!r} body={body4!r}")

            out, err = proc.communicate(timeout=10)
            if proc.returncode == 0 and "EDGE_DONE" in out:
                ok(f"edge server clean exit ({mode})")
            else:
                fail(f"edge exit ({mode})", f"rc={proc.returncode} out={out} err={err}")
        finally:
            if proc.poll() is None:
                proc.kill()


def main():
    is_linux_x64 = (platform.system() == "Linux" and platform.machine() in ("x86_64", "amd64"))
    if sys.platform == "darwin" and os.environ.get("GITHUB_ACTIONS"):
        print("\n=== TCP / HTTP server suites ===")
        print("  SKIP loopback server suites (blocked by hosted macOS runner firewall; covered on Linux)")
    else:
        modes = ("subi", "native", "via-c") if is_linux_x64 else ("subi", "via-c")
        for mode in modes:
            run_tcp_suite(mode)
            run_http_suite(mode)
            run_edge_suite(mode)
    run_ffi_suite()

    print("\n" + "=" * 40)
    if failures:
        print(f"{len(failures)} failure(s):")
        for f in failures:
            print("  -", f)
        sys.exit(1)
    print("All server & FFI tests passed.")


if __name__ == "__main__":
    main()
