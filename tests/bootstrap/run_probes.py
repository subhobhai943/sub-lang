#!/usr/bin/env python3
"""G1 bootstrap probe harness: verifies tests/bootstrap/probes/*.sb behave
identically under subi, subc --native (with empty PATH), and subc --via-c."""

import os
import platform
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
EXE = ".exe" if os.name == "nt" else ""
SUBI = os.path.join(ROOT, "subi" + EXE)
SUBC = os.path.join(ROOT, "subc" + EXE)
PROBES_DIR = os.path.join(ROOT, "tests", "bootstrap", "probes")
BARE_ENV = {"PATH": "/nonexistent"}
TIMEOUT = 30


def is_static_elf(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"\x7fELF" or data[4] != 2:
        return False, "not a 64-bit ELF"
    phoff = int.from_bytes(data[32:40], "little")
    phentsize = int.from_bytes(data[54:56], "little")
    phnum = int.from_bytes(data[56:58], "little")
    for i in range(phnum):
        off = phoff + i * phentsize
        ptype = int.from_bytes(data[off:off + 4], "little")
        if ptype in (2, 3):  # PT_DYNAMIC, PT_INTERP
            return False, f"dynamic ELF segment {ptype}"
    return True, "static ELF64"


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


def main():
    probes = sorted(
        f for f in os.listdir(PROBES_DIR) if f.endswith(".sb")
    )
    if not probes:
        sys.exit("no probes found in tests/bootstrap/probes")

    failures = []
    for name in probes:
        src = os.path.join(PROBES_DIR, name)
        with tempfile.TemporaryDirectory() as tmp:
            extra = []
            if name.startswith("04_elf_writer"):
                extra = ["emitted_sub.elf"]

            rc_i, out_i, err_i = run_cmd([SUBI, src] + extra, cwd=tmp)
            if rc_i != 0:
                failures.append((name, f"subi failed ({rc_i}): {err_i}"))
                continue

            if name.startswith("04_elf_writer"):
                emitted_i = os.path.join(tmp, "emitted_sub.elf")
                ok, reason = is_static_elf(emitted_i)
                if not ok:
                    failures.append((name, f"subi emitted invalid ELF: {reason}"))
                    continue
                if platform.system() == "Linux" and platform.machine() in ("x86_64", "AMD64"):
                    rc_e, _, _ = run_cmd([emitted_i], env=BARE_ENV, cwd=tmp)
                    if rc_e != 19:
                        failures.append((name, f"subi emitted ELF exited {rc_e}, expected 19"))
                        continue

            native_bin = os.path.join(tmp, "probe_native" + EXE)
            rc_cn, _, err_cn = run_cmd([SUBC, src, "--native", "-o", native_bin], env=BARE_ENV)
            if rc_cn != 0:
                failures.append((name, f"subc --native compile failed: {err_cn}"))
                continue
            ok, reason = is_static_elf(native_bin)
            if not ok:
                failures.append((name, f"native output is {reason}"))
                continue

            n_arg = ["emitted_native.elf"] if extra else []
            rc_rn, out_rn, err_rn = run_cmd([native_bin] + n_arg, env=BARE_ENV, cwd=tmp)
            if rc_rn != rc_i or out_rn != out_i:
                failures.append((name, f"native mismatch rc={rc_rn}!=0 or out mismatch:\n--- subi ---\n{out_i}\n--- native ---\n{out_rn}\nerr={err_rn}"))
                continue

            if name.startswith("04_elf_writer"):
                emitted_n = os.path.join(tmp, "emitted_native.elf")
                if open(os.path.join(tmp, "emitted_sub.elf"), "rb").read() != open(emitted_n, "rb").read():
                    failures.append((name, "native ELF bytes differ from subi ELF bytes"))
                    continue
                if platform.system() == "Linux" and platform.machine() in ("x86_64", "AMD64"):
                    rc_e, _, _ = run_cmd([emitted_n], env=BARE_ENV, cwd=tmp)
                    if rc_e != 19:
                        failures.append((name, f"native emitted ELF exited {rc_e}, expected 19"))
                        continue

            via_c_bin = os.path.join(tmp, "probe_viac" + EXE)
            rc_cc, _, err_cc = run_cmd([SUBC, src, "--via-c", "-o", via_c_bin])
            if rc_cc != 0:
                failures.append((name, f"subc --via-c compile failed: {err_cc}"))
                continue
            c_arg = ["emitted_viac.elf"] if extra else []
            rc_rc, out_rc, err_rc = run_cmd([via_c_bin] + c_arg, cwd=tmp)
            if rc_rc != rc_i or out_rc != out_i:
                failures.append((name, f"via-c mismatch rc={rc_rc} or out mismatch:\n--- subi ---\n{out_i}\n--- via-c ---\n{out_rc}\nerr={err_rc}"))
                continue

            print(f"  OK   {name} (subi == native [empty PATH] == via-c)")

    if failures:
        print("\nFAILURES:")
        for name, msg in failures:
            print(f"  {name}: {msg}")
        return 1
    print(f"\n{len(probes)}/{len(probes)} bootstrap probes passed cleanly.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
