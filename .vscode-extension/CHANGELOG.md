# Change Log

## [1.3.0] - 2026-12-12

### Added
- **Standalone LSP 3.17 Language Server (`server/sub-lsp.js` & `tools/sub-lsp`)**:
  - Zero-dependency stdio JSON-RPC 2.0 transport with byte-accurate `Content-Length` framing (`lib/lspProtocol.js`)
  - Full LSP 3.17 server (`lib/lspServer.js`) supporting VS Code, Neovim, Helix, Zed, Emacs, Sublime Text, and Vim
  - Incremental document sync, live `sub --check --stdin` compiler diagnostics, cross-file import symbol resolution, completion, hover, signature help, go-to-definition, find references, document highlights, hierarchical outline, workspace symbols, safe rename (`prepareRename` + `rename`), quick fixes (`codeAction`), formatting, folding ranges, semantic tokens, and parameter inlay hints
- **VS Code Extension LSP Client (`extension.js`)**:
  - Built-in zero-dependency stdio LSP client launching the bundled `sub-lsp` server automatically across Linux, macOS, Windows, and BSD
  - Added `SUB: Restart SUB Language Server (LSP)` command, `sub.lsp.enable`, `sub.lsp.path`, and `sub.inlayHints.enable` settings
  - Updated TextMate grammar and metadata with `sha256_file` and `json_valid` builtins
- Comprehensive `node:test` unit and end-to-end stdio LSP integration test suite (`test/extension.test.js`)

## [1.2.0] - 2026-12-10

### Added
- Initial VS Code extension runtime, expanded TextMate grammar, canonical SUB snippets, and CI packaging workflow.

## [1.1.0] - 2026-11-01

### Added
- Initial TextMate syntax highlighting grammar, language configuration, and basic code snippets for `.sb` and `.sub` files.
