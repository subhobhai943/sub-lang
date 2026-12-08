#!/usr/bin/env python3
"""
Functional parity test and performance benchmark comparing:
  1. Python stdlib server (examples/http_server.py)
  2. SUB interpreter server (subi examples/http_server.sb)
  3. SUB native x86-64 server (subc --native examples/http_server.sb)
  4. SUB C-backend server (subc --via-c examples/http_server.sb)
"""

import http.client
import json
import os
import socket
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SUBI = os.path.join(ROOT, "subi")
SUBC = os.path.join(ROOT, "subc")
SB_SERVER = os.path.join(ROOT, "examples", "http_server.sb")
PY_SERVER = os.path.join(ROOT, "examples", "http_server.py")


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def get_peak_rss_kb(pid: int) -> int:
    try:
        with open(f"/proc/{pid}/status", "r") as f:
            for line in f:
                if line.startswith("VmHWM:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return 0


def wait_for_port(port: int, proc: subprocess.Popen, timeout: float = 10.0) -> float:
    t0 = time.perf_counter()
    deadline = t0 + timeout
    while time.perf_counter() < deadline:
        if proc.poll() is not None:
            out, err = proc.communicate()
            raise RuntimeError(
                f"Server exited prematurely (rc={proc.returncode}): {out}\n{err}"
            )
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return (time.perf_counter() - t0) * 1000.0
        except OSError:
            time.sleep(0.005)
    proc.kill()
    raise TimeoutError(f"Server did not open port {port} within {timeout}s")


def http_req(port: int, method: str, path: str, body: str | None = None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    headers = {}
    if body is not None:
        headers["Content-Type"] = "application/json"
    conn.request(method, path, body=body, headers=headers)
    resp = conn.getresponse()
    data = resp.read().decode("utf-8", errors="replace")
    status = resp.status
    ctype = resp.getheader("Content-Type", "")
    conn.close()
    return status, ctype, data


def verify_endpoints(port: int, label: str) -> None:
    st, ct, body = http_req(port, "GET", "/")
    assert st == 200 and "text/html" in ct and f"Running on port {port}" in body, (
        f"{label} GET / failed: {st} {ct} {body}"
    )

    st, ct, body = http_req(port, "GET", "/health")
    assert st == 200 and "application/json" in ct, f"{label} GET /health failed: {st} {ct}"
    j = json.loads(body)
    assert j["status"] == "ok" and j["requests"] == 2 and j["uptime_ms"] >= 0, (
        f"{label} /health JSON mismatch: {j}"
    )

    st, ct, body = http_req(port, "GET", "/greet")
    assert st == 200 and json.loads(body) == {"greeting": "Hello, world!"}, (
        f"{label} GET /greet failed: {st} {body}"
    )

    st, ct, body = http_req(port, "GET", "/greet?name=SUB")
    assert st == 200 and json.loads(body) == {"greeting": "Hello, SUB!"}, (
        f"{label} GET /greet?name=SUB failed: {st} {body}"
    )

    st, ct, body = http_req(port, "POST", "/echo", body='{"hello":"world"}')
    assert st == 200 and json.loads(body) == {
        "method": "POST",
        "body": {"hello": "world"},
    }, f"{label} POST /echo failed: {st} {body}"

    st, ct, body = http_req(port, "GET", "/does-not-exist")
    assert st == 404 and "404 Not Found: GET /does-not-exist" in body, (
        f"{label} 404 failed: {st} {body}"
    )


def bench_requests(port: int, n: int = 500):
    latencies_ms = []
    req_bytes = b"GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"
    t_start = time.perf_counter()
    for i in range(n):
        t0 = time.perf_counter()
        with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
            s.sendall(req_bytes)
            chunks = []
            while True:
                chunk = s.recv(4096)
                if not chunk:
                    break
                chunks.append(chunk)
        raw = b"".join(chunks)
        assert b"200 OK" in raw and b'"status":"ok"' in raw, f"Bad response at {i}: {raw!r}"
        latencies_ms.append((time.perf_counter() - t0) * 1000.0)
    total_s = time.perf_counter() - t_start
    lat_sorted = sorted(latencies_ms)
    return {
        "requests": n,
        "total_ms": total_s * 1000.0,
        "rps": n / total_s,
        "avg_ms": statistics.mean(latencies_ms),
        "p50_ms": lat_sorted[int(0.50 * (n - 1))],
        "p95_ms": lat_sorted[int(0.95 * (n - 1))],
        "p99_ms": lat_sorted[int(0.99 * (n - 1))],
    }


def run_target(name: str, cmd_prefix: list[str], binary_size: int | None, compile_ms: float | None, n_reqs: int):
    port = free_port()
    proc = subprocess.Popen(
        cmd_prefix + [str(port)],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        startup_ms = wait_for_port(port, proc)
        verify_endpoints(port, name)
        bench = bench_requests(port, n=n_reqs)
        peak_rss_kb = get_peak_rss_kb(proc.pid)

        st, _, body = http_req(port, "GET", "/quit")
        assert st == 200 and body == "shutting down", f"{name} /quit failed: {st} {body}"
        out, err = proc.communicate(timeout=5)
        assert proc.returncode == 0, f"{name} exit rc={proc.returncode}: {err}"
    finally:
        if proc.poll() is None:
            proc.kill()

    return {
        "name": name,
        "compile_ms": compile_ms,
        "binary_bytes": binary_size,
        "startup_ms": startup_ms,
        "peak_rss_kb": peak_rss_kb,
        **bench,
    }


def main():
    n_reqs = int(sys.argv[1]) if len(sys.argv) > 1 else 500
    results = []

    with tempfile.TemporaryDirectory() as td:
        native_bin = os.path.join(td, "http_server_native")
        t0 = time.perf_counter()
        env_native = os.environ.copy()
        env_native["PATH"] = "/nonexistent"
        r_nat = subprocess.run(
            [SUBC, SB_SERVER, "-o", native_bin, "--native"],
            cwd=ROOT,
            env=env_native,
            capture_output=True,
            text=True,
            timeout=30,
        )
        compile_native_ms = (time.perf_counter() - t0) * 1000.0
        assert r_nat.returncode == 0, f"subc --native failed:\n{r_nat.stdout}\n{r_nat.stderr}"
        native_size = os.path.getsize(native_bin)

        viac_bin = os.path.join(td, "http_server_viac")
        t0 = time.perf_counter()
        r_vc = subprocess.run(
            [SUBC, SB_SERVER, "-o", viac_bin, "--via-c"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=30,
        )
        compile_viac_ms = (time.perf_counter() - t0) * 1000.0
        assert r_vc.returncode == 0, f"subc --via-c failed:\n{r_vc.stdout}\n{r_vc.stderr}"
        viac_size = os.path.getsize(viac_bin)

        results.append(run_target("Python (http.server)", [sys.executable, PY_SERVER], None, None, n_reqs))
        results.append(run_target("SUB (subi interp)", [SUBI, SB_SERVER], None, None, n_reqs))
        results.append(run_target("SUB (subc --native)", [native_bin], native_size, compile_native_ms, n_reqs))
        results.append(run_target("SUB (subc --via-c)", [viac_bin], viac_size, compile_viac_ms, n_reqs))

    print(f"\n=== HTTP Server Parity & Benchmark ({n_reqs} requests each) ===")
    header = (
        f"{'Target':<22} {'Compile':>9} {'BinSize':>10} {'Startup':>9} "
        f"{'PeakRSS':>9} {'RPS':>9} {'Avg':>8} {'p50':>8} {'p95':>8} {'p99':>8}"
    )
    print(header)
    print("-" * len(header))
    for r in results:
        comp = f"{r['compile_ms']:.1f}ms" if r["compile_ms"] is not None else "-"
        bsz = f"{r['binary_bytes']/1024:.1f}KB" if r["binary_bytes"] is not None else "-"
        print(
            f"{r['name']:<22} {comp:>9} {bsz:>10} {r['startup_ms']:>7.1f}ms "
            f"{r['peak_rss_kb']:>7}KB {r['rps']:>9.0f} {r['avg_ms']:>6.3f}ms "
            f"{r['p50_ms']:>6.3f}ms {r['p95_ms']:>6.3f}ms {r['p99_ms']:>6.3f}ms"
        )
    print("\nAll endpoint parity tests and benchmarks passed!")


if __name__ == "__main__":
    main()
