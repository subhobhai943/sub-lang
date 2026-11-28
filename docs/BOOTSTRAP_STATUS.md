# Bootstrap Status

## Mission

Make SUB bootstrap-ready: a SUB compiler written in SUB must compile itself using SUB's native x86-64 backend, with no C compiler, assembler, or linker involved.

## Gate checklist

- [x] G0: build + `run_tests.py` + `native_backend.py` + `conformance.py` all green
- [x] G1a: each D1-D7 defect has a regression test passing on `subi`, `subc --native`, `subc --via-c`
- [x] G1: `tests/bootstrap/probes/*.sb` give identical output under `subi` and `subc --native`, run with empty PATH
- [ ] G2: lexer token dump identical to C for corpus
- [ ] G3: parser AST dump identical on corpus
- [ ] G4: semantic diagnostics identical
- [ ] G5: byte-identical ELF for accepted conformance/examples programs (or documented exception)
- [ ] G6: `make bootstrap` produces stage1->2->3, `cmp subc2 subc3` passes, tests pass with subc2, build <10s, CI bootstrap job

## Current status

- 2026-11-21: Bootstrap scaffolding created. Baseline verified on Linux x86-64: `make -j4` clean, `run_tests.py` PASS, `native_backend.py` 25/25 PASS, `conformance.py native native-c` 50/50 PASS. Starting P1 (D1-D7).
- 2026-11-28: G0, G1a, and G1 completed and verified on Linux x86-64 (`make EXTRA_CFLAGS=-Werror all` clean, `run_tests.py` PASS, `native_backend.py` 26/26 PASS, `conformance.py` 178/178 across native/native-c/c/cpp/python/javascript/rust with 4 expected object skips, `run_regressions.py` 11/11 PASS across subi/native/via-c, `run_probes.py` 4/4 PASS with empty PATH). Compiler is bootstrap-ready for G2+.

## Blockers

- None yet.
