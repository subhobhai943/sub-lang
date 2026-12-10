# SUB Language Support for VS Code

[![Version](https://img.shields.io/badge/version-1.2.0-blue.svg)](https://github.com/subhobhai943/sub-lang)
[![License](https://img.shields.io/badge/license-MIT-green.svg)](https://github.com/subhobhai943/sub-lang/blob/main/LICENSE)

Official Visual Studio Code extension for the **SUB Programming Language** (`.sb`, `.sub`).

## Features

### Syntax Highlighting & Editor Experience
- Full TextMate grammar mirroring `src/core/lexer.c` (59 keywords, types, classes, `#embed` directives, hex/binary/octal/scientific numbers, bitwise/ternary operators, and 80+ builtins)
- Line (`#`, `//`) and block (`/* ... */`) comments, auto-closing pairs, smart indentation, and code folding
- Canonical SUB snippets (`let`, `const`, `fn`, `fnt`, `switch`, `try`, `tx`, `class`, `import`, `httpserver`, `httpsserver`, `sqlite`, `postgres`, `embedcss`, `subtest`)

### IntelliSense & Navigation
- **Auto-completion**: keywords, 80+ builtins (Core, Math, String, FS/OS, JSON/Crypto, Reversible State, HTTP/TCP, TLS/HTTPS, SQLite/PostgreSQL, Native FFI), all 29 stdlib module names inside `import "..."`, polyglot bridge prefixes (`python:`, `js:`, `rust:`, `c:`), and user-defined symbols
- **Hover documentation**: inline signatures and descriptions for builtins, keywords, stdlib imports, and doc-comments on your own functions/classes
- **Signature help**: active parameter hints when typing `func(...)`
- **Outline & Go to Definition**: navigate functions, classes, methods, constants, variables, and jump directly to local `.sb` or `stdlib/*.sb` imports
- **Document Formatting** (`Shift+Alt+F`): clean brace-aware SUB formatter that preserves strings, comments, and `#embed` blocks
- **Real-time Diagnostics & Quick Fixes**: live syntax, semantic, and deprecated-keyword warnings from `sub` with one-click Quick Fixes (`var` -> `let`, `function`/`def` -> `fn`, `nil` -> `null`)

### One-Click Run, Native Compilation & Transpilation
- **Run SUB File** (`Ctrl+Alt+R` / editor play button): executes the active file with `subi`
- **Compile to Native Binary (Zero GCC)**: compiles directly with `subc --native`
- **Cross-Compile Native Target...**: compile standalone binaries for 11 targets (Linux x86-64/ARM64/ARM32/RISC-V/x86, Windows x86-64 `.exe`, Android 16KB ELF)
- **Transpile to Target Language...**: transpile to 16 targets (`python`, `javascript`, `typescript`, `c`, `cpp`, `rust`, `go`, `java`, `kotlin`, `swift`, `ruby`, `assembly`, `css`, `web`, `android`, `ios`) and preview output side-by-side
- **Interactive REPL**, **Package Listing**, and **`type: "sub"` VS Code Tasks**

## Settings

| Setting | Default | Description |
| --- | --- | --- |
| `sub.subPath` | `""` | Custom path to `sub` (auto-detected from workspace or `PATH`) |
| `sub.subcPath` | `""` | Custom path to `subc` |
| `sub.subiPath` | `""` | Custom path to `subi` |
| `sub.diagnostics.enable` | `true` | Enable live compiler diagnostics |
| `sub.diagnostics.runOnType` | `true` | Run debounced diagnostics while typing |
| `sub.format.indentSize` | `4` | Spaces per indentation level |
| `sub.transpile.openOutput` | `true` | Open transpiled output side-by-side |

## Build & Test Locally

```bash
cd .vscode-extension
npm test
npx @vscode/vsce package --no-dependencies
code --install-extension sub-language-support-1.2.0.vsix
```

## License

MIT License — see [LICENSE](LICENSE).
