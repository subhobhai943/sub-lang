#!/usr/bin/env node
'use strict';

/**
 * sub-lsp — Standalone Language Server Protocol (LSP 3.17) server for SUB.
 *
 * Works over standard stdio JSON-RPC 2.0 with VS Code, Neovim (`nvim-lspconfig`),
 * Helix, Zed, Emacs (`eglot` / `lsp-mode`), Sublime Text (`LSP`), and Vim.
 *
 * Usage:
 *   sub-lsp --stdio [--sub-path /path/to/sub]
 *   sub-lsp --version
 *   sub-lsp --help
 */

const { SubLanguageServer, SERVER_VERSION } = require('../lib/lspServer');

function parseArgs(argv) {
  const opts = { subPath: '', showHelp: false, showVersion: false };
  for (let i = 0; i < argv.length; i++) {
    const arg = argv[i];
    if (arg === '--help' || arg === '-h') {
      opts.showHelp = true;
    } else if (arg === '--version' || arg === '-v') {
      opts.showVersion = true;
    } else if (arg === '--sub-path' && i + 1 < argv.length) {
      opts.subPath = argv[++i];
    } else if (arg.startsWith('--sub-path=')) {
      opts.subPath = arg.slice('--sub-path='.length);
    }
    // `--stdio` is the default transport (accepted for editor client compatibility)
  }
  return opts;
}

const opts = parseArgs(process.argv.slice(2));

if (opts.showVersion) {
  process.stdout.write(`sub-lsp ${SERVER_VERSION}\n`);
  process.exit(0);
}

if (opts.showHelp) {
  process.stdout.write(
    `sub-lsp ${SERVER_VERSION} - Language Server Protocol (LSP 3.17) server for SUB\n\n` +
    `Usage:\n` +
    `  sub-lsp [--stdio] [--sub-path <path-to-sub>]\n` +
    `  sub-lsp --version\n` +
    `  sub-lsp --help\n`
  );
  process.exit(0);
}

const server = new SubLanguageServer({
  input: process.stdin,
  output: process.stdout,
  subPath: opts.subPath,
});

server.start();
