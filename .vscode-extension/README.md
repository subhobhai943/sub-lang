# SUB Language Support & LSP Server (`sub-lsp`)

[![Version](https://img.shields.io/badge/version-1.3.0-blue.svg)](https://github.com/subhobhai943/sub-lang)
[![License](https://img.shields.io/badge/license-MIT-green.svg)](https://github.com/subhobhai943/sub-lang/blob/main/LICENSE)

Official Visual Studio Code extension and standalone **Language Server Protocol (LSP 3.17)** server (`sub-lsp`) for the **SUB Programming Language** (`.sb`, `.sub`).

## Features

### Standalone LSP 3.17 Server (`sub-lsp`)
- **Zero external npm dependencies**: runs over standard JSON-RPC 2.0 stdio on Linux, macOS, Windows, and BSD.
- **Live compiler diagnostics**: runs `sub --check --stdin` in real time (zero stray output files) with incremental document sync, syntax/semantic errors, deprecation warnings, and one-click Quick Fixes (`var` -> `let`, `function`/`def` -> `fn`, `nil` -> `null`, plus Fix All).
- **Rich IntelliSense**: auto-completion for all 59 SUB keywords, 115+ builtins, all 29 `stdlib/*.sb` modules inside `import "..."`, polyglot prefixes (`python:`, `js:`, `rust:`, `c:`), `this.` class members, module aliases, imported `.sb` symbols, and local scope symbols.
- **Hover & Signature Help**: markdown documentation with types/signatures for builtins, keywords, stdlib imports, and doc-comments on your functions and classes.
- **Navigation & Refactoring**: Go to Definition (in-file, local `.sb`, and `stdlib/*.sb` symbols), Find References, Document Highlights, hierarchical Outline (`documentSymbol`), Workspace Symbol search, Safe Rename (`prepareRename` + `rename`), Semantic Tokens, Parameter Inlay Hints, Code Folding, and Brace-Aware Formatting (`Shift+Alt+F`).

### VS Code Extension Commands & Tasks
- **Run SUB File** (`Ctrl+Alt+R` / editor play button) with `subi`
- **Compile to Native Binary** (`subc`) and **Cross-Compile Native Target...** (11 targets: Linux, Windows `.exe`, Android 16KB ELF)
- **Transpile to Target Language...** (16 targets with side-by-side preview)
- **Interactive REPL**, **List Installed Packages**, **Check File Diagnostics**, **Restart SUB Language Server**, and `type: "sub"` VS Code Tasks

## Using `sub-lsp` in Other Editors

Run the standalone LSP server directly via `tools/sub-lsp --stdio` or `node .vscode-extension/server/sub-lsp.js --stdio`.

### Neovim (`nvim-lspconfig` / `vim.lsp.start`)
```lua
vim.api.nvim_create_autocmd("FileType", {
  pattern = "sub",
  callback = function()
    vim.lsp.start({
      name = "sub-lsp",
      cmd = { "node", "/path/to/sub-lang/.vscode-extension/server/sub-lsp.js", "--stdio" },
      root_dir = vim.fs.root(0, { "sub.json", ".git", "Makefile" }),
    })
  end,
})
```

### Helix (`languages.toml`)
```toml
[language-server.sub-lsp]
command = "node"
args = ["/path/to/sub-lang/.vscode-extension/server/sub-lsp.js", "--stdio"]

[[language]]
name = "sub"
file-types = ["sb", "sub"]
language-servers = ["sub-lsp"]
```

## Settings

| Setting | Default | Description |
| --- | --- | --- |
| `sub.subPath` | `""` | Custom path to `sub` (auto-detected from workspace or `PATH`) |
| `sub.subcPath` | `""` | Custom path to `subc` |
| `sub.subiPath` | `""` | Custom path to `subi` |
| `sub.lsp.enable` | `true` | Enable the bundled `sub-lsp` Language Server |
| `sub.lsp.path` | `""` | Optional custom path to an external `sub-lsp` binary |
| `sub.diagnostics.enable` | `true` | Enable live compiler diagnostics |
| `sub.diagnostics.runOnType` | `true` | Run debounced diagnostics while typing |
| `sub.format.indentSize` | `4` | Spaces per indentation level |
| `sub.inlayHints.enable` | `true` | Show parameter name inlay hints on calls |
| `sub.transpile.openOutput` | `true` | Open transpiled output side-by-side |

## Build & Test Locally

```bash
cd .vscode-extension
npm test
npx @vscode/vsce package --no-dependencies
code --install-extension sub-language-support-1.3.0.vsix
```

## License

MIT License — see [LICENSE](LICENSE).
