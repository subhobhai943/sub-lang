#!/usr/bin/env bash
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

PASS=0
FAIL=0
SKIP=0

gate_pass() { echo "PASS [$1] $2"; PASS=$((PASS+1)); }
gate_fail() { echo "FAIL [$1] $2"; FAIL=$((FAIL+1)); }
gate_skip() { echo "SKIP [$1] $2"; SKIP=$((SKIP+1)); }

run_gate_cmd() {
  local gate="$1" desc="$2"; shift 2
  local log="/tmp/sub_bootstrap_${gate}_$(echo "$desc" | tr ' /.' '___').log"
  if "$@" >"$log" 2>&1; then
    gate_pass "$gate" "$desc"
  else
    gate_fail "$gate" "$desc (see $log)"
    tail -40 "$log" || true
  fi
}

echo "== SUB bootstrap gates =="
echo "root: $ROOT"

# G0
if make -j4 > /tmp/sub_bootstrap_G0_build.log 2>&1; then
  gate_pass G0 "build"
else
  gate_fail G0 "build (see /tmp/sub_bootstrap_G0_build.log)"
  tail -40 /tmp/sub_bootstrap_G0_build.log || true
fi
run_gate_cmd G0 "run_tests.py" python3 tests/run_tests.py
run_gate_cmd G0 "native_backend.py" python3 tests/native_backend.py
run_gate_cmd G0 "conformance.py_native_native-c" python3 tests/conformance.py native native-c

# G1a
if [ -f tests/bootstrap/run_regressions.py ]; then
  run_gate_cmd G1a "bootstrap_regressions" python3 tests/bootstrap/run_regressions.py
else
  gate_skip G1a "regression harness not created yet"
fi

# G1
if [ -f tests/bootstrap/run_probes.py ]; then
  run_gate_cmd G1 "bootstrap_probes" python3 tests/bootstrap/run_probes.py
else
  gate_skip G1 "no probes yet"
fi

for g in G2 G3 G4 G5 G6; do gate_skip "$g" "not implemented yet"; done

echo "== summary =="
echo "PASS=$PASS FAIL=$FAIL SKIP=$SKIP"
[ "$FAIL" -eq 0 ]
