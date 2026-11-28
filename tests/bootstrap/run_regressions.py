#!/usr/bin/env python3
"""G1a D1-D7 regression suite: verifies every bootstrap prerequisite behaves
identically across subi, subc --native (with empty PATH), and subc --via-c."""

import os
import subprocess
import sys
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
EXE = ".exe" if os.name == "nt" else ""
SUBI = os.path.join(ROOT, "subi" + EXE)
SUBC = os.path.join(ROOT, "subc" + EXE)
BARE_ENV = {"PATH": "/nonexistent"}
TIMEOUT = 30


def run_cmd(argv, env=None, cwd=None):
    p = subprocess.run(
        argv,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=TIMEOUT,
        env=env,
        cwd=cwd,
    )
    return p.returncode, p.stdout, p.stderr


def build_d2_globals_source():
    lines = [f"let g{i} = {i}" for i in range(320)]
    lines.append("fn sum_edges() { return g0 + g150 + g319 }")
    lines.append("g319 = g319 + 10")
    lines.append("println(sum_edges())")
    return "\n".join(lines) + "\n"


def build_d2_locals_source():
    lines = ["fn big_frame(seed) {"]
    for i in range(320):
        lines.append(f"    let v{i} = seed + {i}")
    lines.append("    return v0 + v100 + v319")
    lines.append("}")
    lines.append("println(big_frame(5))")
    return "\n".join(lines) + "\n"


CASES = [
    (
        "d1_operators_and_literals",
        """
let h = 0x7f454c46
let b = 0b10101100
let o = 0o755
println(h, b, o)
println((h >> 24) & 0xff, (0xff ^ 0x0f) | 0x100, ~0, (-16) >> 2, 1 << 10)

let x = 10
let p1 = ++x
let p2 = x++
let p3 = --x
let p4 = x--
println(p1, p2, p3, p4, x)

let arr = [10, 20]
let obj = {cnt: 5, s: "ab"}
obj["dyn"] = 30
println(++arr[0], arr[1]--, obj.cnt++, --obj["dyn"])
println(arr, obj.cnt, obj["dyn"])

let n = 4
n += 6
n -= 2
n *= 3
n /= 4
n %= 4
n **= 3
n |= 0b1000
n &= 0b1100
n ^= 0b0101
n <<= 2
n >>= 1
println(n)

let msg = "hi"
msg += "!"
msg += 42
obj.s += "c"
arr2 = [1, 2]
arr2[0] += 5
println(msg, obj.s, arr2[0])
""".replace("arr2 = [1, 2]", "let arr2 = [1, 2]"),
        0,
        None,
        None,
    ),
    (
        "d1_shift_oob_error",
        """
let v = 1 << 64
println(v)
""",
        70,
        None,
        None,
    ),
    (
        "d2_many_params_and_join",
        """
fn sum10(a, b, c, d, e, f, g, h, i, j) {
    return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 + g * 7 + h * 8 + i * 9 + j * 10
}
fn passthrough8(a, b, c, d, e, f, g, h) {
    return sum10(a, b, c, d, e, f, g, h, 9, 10)
}
println(sum10(1, 2, 3, 4, 5, 6, 7, 8, 9, 10))
println(passthrough8(1, 2, 3, 4, 5, 6, 7, 8))

let parts = []
let idx = 0
while idx < 20000 {
    push(parts, "x" + idx)
    idx++
}
let big = join(parts, ",")
println(len(big), big[0], big[len(big) - 1])
""",
        0,
        None,
        None,
    ),
    ("d2_many_globals", build_d2_globals_source(), 0, None, None),
    ("d2_many_locals", build_d2_locals_source(), 0, None, None),
    (
        "d3_reference_semantics",
        """
fn mutate_both(arr, obj) {
    arr[0] = 99
    push(arr, 4)
    obj.n = 77
    obj["extra"] = "yes"
    push(obj.children, {v: 2})
}

let a = [1, 2, 3]
let a2 = a
let o = {n: 1, children: [{v: 1}]}
let o2 = o
mutate_both(a2, o2)
println(a)
println(o.n, o["extra"], len(o.children), o.children[1].v)
""",
        0,
        None,
        None,
    ),
    (
        "d4_nested_objects_and_slots",
        """
fn check_node(n) {
    let nxt = n.line + 1
    let tag = n.name + "!"
    let eq = n.name == "root"
    let nul = n.missing == null
    let zero_nul = n.zero == null
    println(nxt, tag, eq, nul, zero_nul, !n.missing, !n.zero)
}

let tree = {
    kind: "ast",
    z: 0,
    one: 1,
    b: false,
    t: true,
    n: null,
    s: "",
    nested: {arr: [10, 20], sub: {ok: true}}
}
println(tree.z, tree.one, tree.b, tree.t, tree.n == null, tree.z == null, tree.b == null, tree.s == null)
println(tree)
println(tree.nested.arr[1], tree.nested.sub.ok)

let dyn_k = "score"
tree[dyn_k] = 50
tree[dyn_k] += 7
println(tree[dyn_k])

let mixed = [0, "hi", true, false, null, {a: 3}, [4, 5]]
println(mixed)
check_node({line: 10, name: "root", missing: null, zero: 0})
""",
        0,
        None,
        None,
    ),
    (
        "d5_strings_and_long_concat",
        """
fn first_last(s) {
    return s[0] + ":" + s[-1] + ":" + s[len(s) - 1]
}
fn collect_chars(s) {
    let out = []
    for ch in s {
        push(out, ch)
    }
    return join(out, "-")
}

let text = "hello"
println(first_last(text))
println(collect_chars("sub!"))

let long_s = ""
let i = 0
while i < 1500 {
    long_s += "abcdefghij"
    i++
}
println(len(long_s), long_s[0], long_s[14999])
""",
        0,
        None,
        None,
    ),
    (
        "d5_string_oob_error",
        """
let s = "abc"
println(s[5])
""",
        70,
        None,
        None,
    ),
    (
        "d6_builtins_and_files",
        """
println(ord("A"), ord("9"), chr(65), chr(57), ord(chr(200)))

let obj = {a: 1, n: null, s: "ok"}
println(keys(obj))
println(object_keys(obj))
println(has_key(obj, "a"), has_key(obj, "n"), has_key(obj, "missing"))

mkdir("sub_dir/deep")
write_file("sub_dir/deep/f.txt", "hello")
append_file("sub_dir/deep/f.txt", " world")
println(read_file("sub_dir/deep/f.txt"))
println(read_file("sub_dir/missing.txt") == null)
println(file_exists("sub_dir/deep/f.txt"), is_dir("sub_dir/deep"), is_dir("sub_dir/deep/f.txt"))

write_bytes("sub_dir/bin.dat", [0x7f, 0x45, 0x4c, 0x46, 0x00, 0xff])
chmod("sub_dir/bin.dat", 0o755)
let raw = read_bytes("sub_dir/bin.dat")
println(raw)

rename("sub_dir/deep/f.txt", "sub_dir/deep/g.txt")
println(list_dir("sub_dir/deep"))
println(remove("sub_dir/deep/g.txt"), remove("sub_dir/deep/g.txt"))

let a = args()
println(len(a), a[0], a[1])
println(env("SUB_REG_ENV"))
eprintln("err-line", 99)
exit(42)
""",
        42,
        ["--opt", "in.sb"],
        {"SUB_REG_ENV": "boot-ready"},
    ),
    (
        "d7_mutual_recursion_and_inference",
        """
fn eval_top(x) {
    if x <= 0 { return 0 }
    return eval_mid(x - 1) + x
}
fn eval_mid(x) {
    if x <= 0 { return 1 }
    return eval_top(x - 1) * 2
}
println(eval_top(6))

let f: float = 0
println(type(f), f + 1.5)

let head = null
head = {v: 123}
println(head.v)

let s_arr = ["one", "two", "three"]
let popped = pop(s_arr)
println(popped, len(s_arr), popped + "!")

let o_arr = [{k: "a"}, {k: "b"}]
let po = pop(o_arr)
println(po.k)
""",
        0,
        None,
        None,
    ),
]


def main():
    failures = []
    for name, src_code, want_rc, cli_args, extra_env in CASES:
        cli_args = cli_args or []
        with tempfile.TemporaryDirectory() as tmp:
            src_path = os.path.join(tmp, f"{name}.sb")
            with open(src_path, "w", encoding="utf-8") as f:
                f.write(src_code)

            run_env = os.environ.copy()
            if extra_env:
                run_env.update(extra_env)

            native_env = BARE_ENV.copy()
            if extra_env:
                native_env.update(extra_env)

            # Work inside isolated subdirs per backend so file builtins never collide.
            dirs = {}
            for tag in ("subi", "native", "viac"):
                d = os.path.join(tmp, f"work_{tag}")
                os.makedirs(d, exist_ok=True)
                dirs[tag] = d

            t0 = time.monotonic()
            rc_i, out_i, err_i = run_cmd([SUBI, src_path] + cli_args, env=run_env, cwd=dirs["subi"])
            t_i = time.monotonic() - t0
            if rc_i != want_rc:
                failures.append((name, f"subi rc={rc_i} != expected {want_rc}; err={err_i}"))
                continue

            native_bin = os.path.join(tmp, "prog_native" + EXE)
            rc_cn, _, err_cn = run_cmd([SUBC, src_path, "--native", "-o", native_bin], env=BARE_ENV)
            if rc_cn != 0:
                failures.append((name, f"subc --native compile failed: {err_cn}"))
                continue

            t0 = time.monotonic()
            rc_n, out_n, err_n = run_cmd([native_bin] + cli_args, env=native_env, cwd=dirs["native"])
            t_n = time.monotonic() - t0
            if rc_n != rc_i or out_n != out_i:
                failures.append((name, f"native mismatch rc={rc_n} (expected {rc_i}):\n--- subi ---\n{out_i}\n--- native ---\n{out_n}\nerr={err_n}"))
                continue

            viac_bin = os.path.join(tmp, "prog_viac" + EXE)
            rc_cc, _, err_cc = run_cmd([SUBC, src_path, "--via-c", "-o", viac_bin], env=run_env)
            if rc_cc != 0:
                failures.append((name, f"subc --via-c compile failed: {err_cc}"))
                continue

            t0 = time.monotonic()
            rc_c, out_c, err_c = run_cmd([viac_bin] + cli_args, env=run_env, cwd=dirs["viac"])
            t_c = time.monotonic() - t0
            if rc_c != rc_i or out_c != out_i:
                failures.append((name, f"via-c mismatch rc={rc_c} (expected {rc_i}):\n--- subi ---\n{out_i}\n--- via-c ---\n{out_c}\nerr={err_c}"))
                continue

            if name == "d6_builtins_and_files":
                for tag, serr in (("subi", err_i), ("native", err_n), ("via-c", err_c)):
                    if "err-line 99" not in serr:
                        failures.append((name, f"{tag} stderr missing eprintln output: {serr!r}"))
                        break

            if max(t_i, t_n, t_c) > 5.0:
                failures.append((name, f"scaling regression: timings subi={t_i:.2f}s native={t_n:.2f}s via-c={t_c:.2f}s"))
                continue

            print(f"  OK   {name} (subi={t_i:.2f}s native={t_n:.2f}s via-c={t_c:.2f}s)")

    if failures:
        print("\nFAILURES:")
        for name, msg in failures:
            print(f"  {name}: {msg}")
        return 1
    print(f"\n{len(CASES)}/{len(CASES)} D1-D7 regression cases passed across subi, native, and via-c.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
