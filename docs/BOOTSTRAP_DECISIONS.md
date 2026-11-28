# Bootstrap Decisions

This file records decisions made during the bootstrap effort.

## Owner decisions (pre-decided, do not reopen)

- **Reference semantics for arrays/objects**: arrays and objects use reference semantics (shared mutable nodes). This is required for compiler AST work. Implement identically in `subi`, native, and C backends; document in `docs/LANGUAGE_SPEC.md`; add conformance cases. (D3)
- **C stage0 stays permanently as seed**: the existing C `subc` remains in the repo as the permanent bootstrap seed.
- **Byte-identical output is the target for G5**: the SUB compiler should produce byte-identical ELF output to the C `subc --native` for accepted programs. If a port detail makes that impossible, behavior-identical is acceptable only with a written reason here.

## SUB-core subset (selfhost compiler may use)

Allowed in `selfhost/`: `let`/`const`, `fn`, `if/elif/else`, `while`, `for x in range|array|string`, `switch`, `break/continue/return`, int/string/bool/null, arrays, objects with string keys, string builtins, `ord/chr/keys/has_key`, file builtins, `args()`, `exit()`.

Not allowed in `selfhost/`: classes with methods, closures, `try/catch` (use returned error values), `exec`, `why`, `net_*`.

## Implementation decisions

- **Canonical syntax & CI hygiene**: Examples, conformance tests, and bootstrap probes use canonical `let`/`const` and unprefixed block syntax with zero deprecation warnings under `./subi`.
- **Operators, slots & string formatting (D1, D4, D5)**: Unified `GEN_VK_*` tags in C codegen and `VK_*` tags in the native runtime; added `sub_array_format` and `RT_ARR_STR` O(N) formatting; removed C's 4 KB stack concatenation limit via `sub_str_concat`; added full parity for bitwise/shift/power/compound assignments (`<<`, `>>`, `**`, `&`, `|`, `^`, and compound `=`) alongside OOB bounds and shift checks and NULL-safe equality comparisons.
- **Calls, globals & C symbol isolation (D2)**: Verified >6 function arguments across native and C backends, widened native global/local slot capacities (>128 globals, >64 locals), evaluated print/call arguments left-to-right into C temporaries, and renamed C `main(argc, argv)` parameters to `sub_c_argc`/`sub_c_argv` so SUB globals named `argc`/`argv` never collide.
- **Reference semantics (D3)**: Arrays and objects pass and assign by reference identically in `subi`, `subc --native`, and `subc --via-c` (documented in [docs/LANGUAGE_SPEC.md](LANGUAGE_SPEC.md) and tested in `tests/conformance/26_reference_semantics.sb`).
- **Bootstrap stdlib & file I/O (D6)**: Implemented `ord`, `chr`, `keys`/`object_keys`, `has_key`, `args`, `env`, `exit`, `eprint`/`eprintln`, `read_file`, `write_file`, `append_file`, `read_bytes`, `write_bytes`, `file_exists`, `is_dir`, `mkdir`, `list_dir`, `remove`, `rename`, and `chmod` across `subi`, `subc --native`, and `subc --via-c` (`read_file`/`read_bytes` return `null` on missing files; POSIX headers in generated C are gated by `ast_uses_sys_builtin` for Windows compatibility).
- **Parser & type inference (D7)**: Enabled multiline `&&`/`||`, `}\n elif`/`else`, and trailing commas/newlines in array and object literals; added C/C++ forward prototypes for mutual recursion; pre-seeded variable/object property schemas with strict unknown-element handling and re-inference passes so nested ASTs and symbol tables infer without false `int` defaults.
