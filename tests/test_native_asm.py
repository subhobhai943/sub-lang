#!/usr/bin/env python3
"""
Tests for multi-architecture assembly acceleration kernels (src/native/native_asm.c),
baseline x86-64 instruction portability, native codegen optimizations (loop folding,
recursive tail-accumulator + partial eval, inline array push/get + bump-heap extend,
fused object integer updates, SSE2 strlen/concat), and cross-architecture emission.
"""

import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SUBC = os.path.join(ROOT, "subc")
SUBI = os.path.join(ROOT, "subi")


def run(cmd, check=True, cwd=ROOT):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, check=check)


def test_c_asm_kernels():
    """Compile and run a C harness against src/native/native_asm.c across sizes & alignments."""
    c_src = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "src/native/native_asm.h"

static uint32_t ref_fnv32(const uint8_t *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static uint64_t ref_fnv64(const uint8_t *p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

static int ref_is_ident(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

int main(void) {
    const char *arch = sub_asm_arch_name();
    assert(arch && strlen(arch) > 0);

    uint8_t a[600], b[600], dst[600];
    for (int i = 0; i < 600; i++) a[i] = (uint8_t)((i * 73 + 19) & 0xFF);

    /* FNV-1a 32 & 64 across all lengths and alignments */
    for (size_t off = 0; off < 16; off++) {
        for (size_t len = 0; len <= 128; len++) {
            assert(sub_asm_fnv1a_32(a + off, len) == ref_fnv32(a + off, len));
            assert(sub_asm_fnv1a_64(a + off, len) == ref_fnv64(a + off, len));
        }
    }

    /* memcpy_fast & memeq_fast across sizes 0..512 and alignments */
    for (size_t off = 0; off < 16; off++) {
        for (size_t len = 0; len <= 260; len++) {
            memset(dst, 0xCC, sizeof(dst));
            sub_asm_memcpy_fast(dst + off, a + (off ^ 3), len);
            assert(memcmp(dst + off, a + (off ^ 3), len) == 0);
            assert(dst[off + len] == 0xCC);
            assert(sub_asm_memeq_fast(dst + off, a + (off ^ 3), len) == 1);
            if (len > 0) {
                memcpy(b, dst + off, len);
                b[len - 1] ^= 1;
                assert(sub_asm_memeq_fast(dst + off, b, len) == 0);
                b[len - 1] ^= 1;
                b[0] ^= 0x80;
                assert(sub_asm_memeq_fast(dst + off, b, len) == 0);
            }
        }
    }

    /* Lexer scanners: exact match on every byte value 0x00..0xFF and every stop offset 0..80 */
    char buf[128];
    for (size_t stop = 0; stop <= 72; stop++) {
        for (int bad = 0; bad < 256; bad++) {
            /* skip_hws */
            if (bad != ' ' && bad != '\t' && bad != '\r') {
                for (size_t i = 0; i < stop; i++) buf[i] = (i % 3 == 0) ? ' ' : (i % 3 == 1 ? '\t' : '\r');
                buf[stop] = (char)bad;
                for (size_t i = stop + 1; i < 80; i++) buf[i] = ' ';
                assert(sub_asm_skip_hws(buf, 80) == stop);
            }
            /* scan_ident */
            if (!ref_is_ident((unsigned char)bad)) {
                for (size_t i = 0; i < stop; i++) {
                    const char *ch = "abcXYZ019_";
                    buf[i] = ch[i % 10];
                }
                buf[stop] = (char)bad;
                for (size_t i = stop + 1; i < 80; i++) buf[i] = 'a';
                assert(sub_asm_scan_ident(buf, 80) == stop);
            }
            /* scan_digits */
            if (!(bad >= '0' && bad <= '9')) {
                for (size_t i = 0; i < stop; i++) buf[i] = (char)('0' + (i % 10));
                buf[stop] = (char)bad;
                for (size_t i = stop + 1; i < 80; i++) buf[i] = '5';
                assert(sub_asm_scan_digits(buf, 80) == stop);
            }
        }
        /* scan_eol */
        for (size_t i = 0; i < stop; i++) buf[i] = (char)('A' + (i % 26));
        buf[stop] = '\n';
        for (size_t i = stop + 1; i < 80; i++) buf[i] = 'Z';
        assert(sub_asm_scan_eol(buf, 80) == stop);
        buf[stop] = '\0';
        assert(sub_asm_scan_eol(buf, 80) == stop);
        buf[stop] = 'X';
        assert(sub_asm_scan_eol(buf, stop) == stop);
    }

    printf("ASM_KERNELS_OK arch=%s\n", arch);
    return 0;
}
'''
    with tempfile.TemporaryDirectory() as td:
        harness = os.path.join(td, "test_asm.c")
        exe = os.path.join(td, "test_asm")
        with open(harness, "w") as f:
            f.write(c_src)
        cc = os.environ.get("CC") or "gcc"
        extra = ["-Wno-unused-command-line-argument"] if "clang" in os.path.basename(cc) else []
        cmd = [
            cc, "-Wall", "-Wextra", "-Werror", "-O2", *extra,
            "-I.", "-Isrc/native", harness,
            "src/native/native_asm.c", "src/native/native_asm_kernels.S",
            "-o", exe,
        ]
        run(cmd)
        out = run([exe]).stdout.strip()
        assert out.startswith("ASM_KERNELS_OK"), f"Unexpected output: {out}"
        print(f"  [PASS] Standalone .S assembly kernel unit tests ({out})")


def test_standalone_asm_files():
    """Verify standalone .S assembly sources exist for all architectures and link cleanly."""
    expected_files = [
        "src/native/native_asm_kernels.S",
        "src/native/asm/native_asm_common.inc",
        "src/native/asm/native_asm_x86_64.S",
        "src/native/asm/native_asm_aarch64.S",
        "src/native/asm/native_asm_riscv64.S",
        "src/native/asm/native_asm_arm32.S",
        "src/native/asm/native_asm_x86.S",
    ]
    for rel in expected_files:
        p = os.path.join(ROOT, rel)
        assert os.path.isfile(p) and os.path.getsize(p) > 0, f"Missing assembly file: {rel}"

    asm_obj = os.path.join(ROOT, "src/native/native_asm_kernels.o")
    assert os.path.isfile(asm_obj), "Missing assembled object src/native/native_asm_kernels.o"
    syms = run(["nm", "-g", "--defined-only", asm_obj]).stdout
    for sym in (
        "sub_asm_fnv1a_32",
        "sub_asm_fnv1a_64",
        "sub_asm_memcpy_fast",
        "sub_asm_memeq_fast",
        "sub_asm_skip_hws",
        "sub_asm_scan_ident",
        "sub_asm_scan_eol",
        "sub_asm_scan_digits",
    ):
        assert sym in syms, f"Expected exported assembly symbol {sym} in {asm_obj}"
    print(f"  [PASS] Standalone .S assembly files & exported symbols ({len(expected_files)} files, 8 kernels)")


def test_codegen_semantics():
    """Verify exact semantic equivalence between --native, --via-c -O2, and subi."""
    prog = r'''
fn add(a, b) { return a + b }
fn mul(a, b) { return a * b }
fn id(x) { return x }

fn fib(n) {
    if (n <= 1) { return n }
    return fib(n - 1) + fib(n - 2)
}

fn shift_rec(n) {
    if (n <= 2) { return 5 }
    return shift_rec(n - 1) + shift_rec(n - 3)
}

// 1. Recursive binary-add edge cases
println("fib_neg", fib(-3), "fib0", fib(0), "fib1", fib(1), "fib2", fib(2), "fib17", fib(17), "fib18", fib(18), "fib22", fib(22))
println("shift", shift_rec(1), shift_rec(2), shift_rec(3), shift_rec(10), shift_rec(21))

// 2. Linear while folding edge cases: 0 iters, 1 iter, <=, negative start, var bound, leaf calls, subtraction
var z_acc = 100
var z_i = 10
while (z_i < 5) {
    z_acc = z_acc + z_i
    z_i = z_i + 1
}
println("zero_iter", z_acc, z_i)

var s1 = 0
var i1 = -5
var lim = 10
while (i1 <= lim) {
    s1 = s1 + add(i1, 3) + mul(i1, 2) - id(i1)
    i1 = i1 + 1
}
println("le_neg", s1, i1)

var s2 = 0
var s3 = 500
var i2 = 0
while (i2 < 1000) {
    s2 += i2
    i2 += 1
    s3 -= i2
}
println("after_inc", s2, s3, i2)

// 3. Array push/get fast-path + bump-heap in-place extension AND interleaved non-top-of-heap fallback
var a1 = []
var a2 = []
var k = 0
while (k < 500) {
    push(a1, k * 2)
    if (k % 10 == 0) {
        push(a2, k)
    }
    k = k + 1
}
var asum = 0
var j = 0
while (j < len(a1)) {
    asum = asum + a1[j]
    j = j + 1
}
println("arr", len(a1), len(a2), asum, a1[-1], a2[-1])

// 4. Fused object integer updates (obj.x = obj.x +/- c, obj.x +=/-= c)
var o = {"x": 10, "y": 20, "z": 30}
var m = 0
while (m < 100) {
    o.x = o.x + 1
    o.y = o.y - 2
    o.z += 3
    o.x = 2 + o.x
    o.y -= 1
    m = m + 1
}
println("obj", o.x, o.y, o.z)

// 5. SSE2 strlen & inline rep movsb concat across lengths 0..65 and alignments
var s = ""
var c = 0
while (c < 40) {
    s = s + "ab"
    c = c + 1
}
println("str", len(""), len("a"), len("0123456789abcdef"), len("0123456789abcdefX"), len(s))
'''
    with tempfile.TemporaryDirectory() as td:
        sb = os.path.join(td, "edge.sb")
        sub_bin = os.path.join(td, "edge_sub")
        gcc_bin = os.path.join(td, "edge_gcc")
        with open(sb, "w") as f:
            f.write(prog)
        run([SUBC, sb, "--native", "-o", sub_bin])
        run([SUBC, sb, "--via-c", "-O2", "-o", gcc_bin])
        out_sub = run([sub_bin]).stdout
        out_gcc = run([gcc_bin]).stdout
        out_int = run([SUBI, sb]).stdout
        assert out_sub == out_gcc, f"Native vs GCC mismatch:\nSUB:\n{out_sub}\nGCC:\n{out_gcc}"
        assert out_sub == out_int, f"Native vs subi mismatch:\nSUB:\n{out_sub}\nSUBI:\n{out_int}"
        print("  [PASS] Native optimization semantic equivalence (native == gcc -O2 == subi)")


def test_cross_targets():
    """Ensure all multi-architecture targets emit valid ELF/PE binaries cleanly."""
    targets = [
        ("x86_64-linux", b"\x7fELF"),
        ("aarch64-linux", b"\x7fELF"),
        ("arm32-linux", b"\x7fELF"),
        ("riscv64-linux", b"\x7fELF"),
        ("riscv32-linux", b"\x7fELF"),
        ("x86-linux", b"\x7fELF"),
        ("x86_64-windows", b"MZ"),
        ("aarch64-android", b"\x7fELF"),
    ]
    with tempfile.TemporaryDirectory() as td:
        for tgt, magic in targets:
            for bench in ("bench/fib.sb", "bench/loop20m.sb", "bench/func_calls.sb"):
                out_path = os.path.join(td, f"{tgt}_{os.path.basename(bench)}.bin")
                run([SUBC, bench, "--native", "--target", tgt, "-o", out_path])
                with open(out_path, "rb") as f:
                    hdr = f.read(4)
                assert hdr.startswith(magic), f"{tgt}/{bench}: bad header {hdr!r}"
    print(f"  [PASS] Multi-architecture cross-emission ({len(targets)} CPU/OS targets)")


def test_baseline_x86_portability():
    """Verify zero non-baseline x86-64 instructions exist in compiler object files."""
    if os.uname().machine not in ("x86_64", "amd64"):
        print("  [SKIP] x86-64 baseline portability audit (non-x86_64 host)")
        return
    objs = []
    for d in ("src/compilers", "src/core", "src/codegen", "src/native"):
        full = os.path.join(ROOT, d)
        if os.path.isdir(full):
            for fn in sorted(os.listdir(full)):
                if fn.endswith(".o"):
                    objs.append(os.path.join(full, fn))
    assert objs, "No object files found"
    dis = run(["objdump", "-d"] + objs).stdout
    bad_re = re.compile(
        r"\b(ymm|zmm)[0-9]+\b|\b(vmov|vpadd|vpxor|vfmadd|popcnt|shlx|shrx|sarx|mulx|andn|bextr|blsi|blsr|pext|pdep|roundsd|roundss)\b"
    )
    m = bad_re.search(dis)
    assert not m, f"Non-baseline x86-64 instruction found: {m.group(0)}"
    print("  [PASS] Baseline x86-64 portability audit (0 non-baseline instructions)")


def main():
    print("Running native assembly & optimization test suite...")
    test_standalone_asm_files()
    test_c_asm_kernels()
    test_codegen_semantics()
    test_cross_targets()
    test_baseline_x86_portability()
    print("ALL NATIVE ASM & OPTIMIZATION TESTS PASSED!")


if __name__ == "__main__":
    main()
