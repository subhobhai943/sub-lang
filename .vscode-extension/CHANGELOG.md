# Change Log

## [1.2.0] - 2026-12-10

### Added
- Full VS Code extension runtime (`extension.js` + `lib/`):
  - Auto-completion for all SUB keywords, 80+ builtins, 29 stdlib modules inside `import "..."`, polyglot prefixes, and in-file symbols
  - Rich hover documentation (including doc-comments above user functions/classes) and active parameter Signature Help
  - Document Outline (functions, classes, methods, constants, variables) and Go to Definition (in-file + imported `.sb`/stdlib files)
  - Document Formatter (`Shift+Alt+F`) preserving strings, comments, and `#embed` blocks
  - Live `sub` compiler diagnostics (syntax, semantic, and deprecation warnings) with one-click Quick Fixes (`var` -> `let`, `function`/`def` -> `fn`, `nil` -> `null`)
  - Interactive commands: Run SUB File (`Ctrl+Alt+R` + editor title play button), Compile Native Binary, Cross-Compile Native Target (11 targets), Transpile to Target Language (16 targets), Open REPL, List Packages, and Check File Diagnostics
  - VS Code `type: "sub"` Task Provider and Status Bar version indicator
  - Automated `node:test` test suite (`test/extension.test.js`)
- Expanded TextMate grammar with DB, TLS/HTTPS, FFI, JSON, reversible-state builtins, class names, octal/scientific numbers, `#embed` directives, and bitwise/ternary operators
- Updated snippets to canonical SUB syntax (`let`, `const`, `fn`, `switch`, `try`, `tx`) plus HTTP/HTTPS, SQLite/PostgreSQL, CSS embed, and testing templates

## [1.1.0]

### Added
- Initial TextMate syntax highlighting grammar, language configuration, and basic code snippets for `.sb` and `.sub` files.
