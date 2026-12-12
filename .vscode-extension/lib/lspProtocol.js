'use strict';

const { EventEmitter } = require('events');
const { spawn } = require('child_process');

/**
 * Spec-compliant LSP JSON-RPC 2.0 Content-Length framing reader.
 * Operates strictly on raw `Buffer` byte counts (UTF-8 safe).
 */
class LspMessageReader extends EventEmitter {
  constructor(readable) {
    super();
    this._buffer = Buffer.alloc(0);
    this._readable = readable;
    this._onData = (chunk) => this._handleChunk(chunk);
    this._onError = (err) => this.emit('error', err);
    this._onClose = () => this.emit('close');
    readable.on('data', this._onData);
    readable.on('error', this._onError);
    readable.on('end', this._onClose);
    readable.on('close', this._onClose);
  }

  _handleChunk(chunk) {
    const buf = Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk, 'utf8');
    this._buffer = this._buffer.length === 0 ? buf : Buffer.concat([this._buffer, buf]);

    while (true) {
      let headerEnd = this._buffer.indexOf('\r\n\r\n');
      let sepLen = 4;
      if (headerEnd === -1) {
        headerEnd = this._buffer.indexOf('\n\n');
        sepLen = 2;
      }
      if (headerEnd === -1) break;

      const headerStr = this._buffer.slice(0, headerEnd).toString('ascii');
      let contentLength = -1;
      for (const line of headerStr.split(/\r?\n/)) {
        const m = line.match(/^Content-Length:\s*(\d+)\s*$/i);
        if (m) {
          contentLength = parseInt(m[1], 10);
          break;
        }
      }

      if (contentLength < 0) {
        // Skip malformed header chunk
        this._buffer = this._buffer.slice(headerEnd + sepLen);
        continue;
      }

      const bodyStart = headerEnd + sepLen;
      if (this._buffer.length < bodyStart + contentLength) {
        break; // wait for remaining bytes
      }

      const bodyBuf = this._buffer.slice(bodyStart, bodyStart + contentLength);
      this._buffer = this._buffer.slice(bodyStart + contentLength);

      try {
        const msg = JSON.parse(bodyBuf.toString('utf8'));
        this.emit('message', msg);
      } catch (err) {
        this.emit('error', err);
      }
    }
  }

  dispose() {
    this._readable.removeListener('data', this._onData);
    this._readable.removeListener('error', this._onError);
    this._readable.removeListener('end', this._onClose);
    this._readable.removeListener('close', this._onClose);
  }
}

/**
 * Write a JSON-RPC 2.0 payload with byte-accurate Content-Length framing.
 */
function writeLspMessage(writable, payload) {
  if (!writable || writable.destroyed || writable.writableEnded) return;
  const json = JSON.stringify(payload);
  const body = Buffer.from(json, 'utf8');
  const header = Buffer.from(`Content-Length: ${body.length}\r\n\r\n`, 'ascii');
  writable.write(Buffer.concat([header, body]));
}

/**
 * Zero-dependency stdio JSON-RPC 2.0 LSP Client used by the VS Code extension
 * and by end-to-end LSP tests.
 */
class LspClientConnection extends EventEmitter {
  constructor(command, args = [], options = {}) {
    super();
    this._command = command;
    this._args = args;
    this._options = options;
    this._child = null;
    this._reader = null;
    this._nextId = 1;
    this._pending = new Map();
    this._notificationHandlers = new Map();
    this._requestHandlers = new Map();
    this._disposed = false;
  }

  start() {
    if (this._child) return;
    this._child = spawn(this._command, this._args, {
      cwd: this._options.cwd,
      env: this._options.env || process.env,
      stdio: ['pipe', 'pipe', 'pipe'],
      windowsHide: true,
    });

    this._reader = new LspMessageReader(this._child.stdout);
    this._reader.on('message', (msg) => this._handleMessage(msg));
    this._reader.on('error', (err) => this.emit('error', err));

    this._child.stderr.on('data', (chunk) => {
      this.emit('stderr', chunk.toString('utf8'));
    });

    this._child.on('error', (err) => {
      this._rejectAllPending(err);
      this.emit('error', err);
    });

    this._child.on('exit', (code, signal) => {
      this._rejectAllPending(new Error(`SUB LSP exited (code=${code}, signal=${signal})`));
      this.emit('exit', code, signal);
    });
  }

  isRunning() {
    return Boolean(this._child && !this._child.killed && this._child.exitCode === null);
  }

  onNotification(method, handler) {
    this._notificationHandlers.set(method, handler);
  }

  onRequest(method, handler) {
    this._requestHandlers.set(method, handler);
  }

  sendRequest(method, params, timeoutMs = 10000) {
    if (!this.isRunning()) {
      return Promise.reject(new Error('SUB LSP server is not running'));
    }
    const id = this._nextId++;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        if (this._pending.has(id)) {
          this._pending.delete(id);
          reject(new Error(`LSP request '${method}' timed out after ${timeoutMs}ms`));
        }
      }, timeoutMs);

      this._pending.set(id, { resolve, reject, timer, method });
      writeLspMessage(this._child.stdin, {
        jsonrpc: '2.0',
        id,
        method,
        params,
      });
    });
  }

  sendNotification(method, params) {
    if (!this.isRunning()) return;
    writeLspMessage(this._child.stdin, {
      jsonrpc: '2.0',
      method,
      params,
    });
  }

  async stop() {
    if (this._disposed) return;
    this._disposed = true;
    if (this.isRunning()) {
      try {
        await this.sendRequest('shutdown', null, 3000);
      } catch (_) {
        // ignore shutdown error
      }
      try {
        this.sendNotification('exit', null);
      } catch (_) {
        // ignore
      }
      await new Promise((resolve) => {
        const timer = setTimeout(() => {
          try { if (this.isRunning()) this._child.kill(); } catch (_) { /* ignore */ }
          resolve();
        }, 1500);
        this._child.once('exit', () => {
          clearTimeout(timer);
          resolve();
        });
      });
    }
    if (this._reader) {
      this._reader.dispose();
      this._reader = null;
    }
    this._child = null;
  }

  _handleMessage(msg) {
    // Response to one of our requests
    if (msg && msg.id !== undefined && (msg.result !== undefined || msg.error !== undefined)) {
      const entry = this._pending.get(msg.id);
      if (!entry) return;
      this._pending.delete(msg.id);
      clearTimeout(entry.timer);
      if (msg.error) {
        const err = new Error(msg.error.message || 'LSP error');
        err.code = msg.error.code;
        err.data = msg.error.data;
        entry.reject(err);
      } else {
        entry.resolve(msg.result);
      }
      return;
    }

    // Server -> Client request
    if (msg && msg.id !== undefined && typeof msg.method === 'string') {
      const handler = this._requestHandlers.get(msg.method);
      if (handler) {
        Promise.resolve(handler(msg.params))
          .then((result) => writeLspMessage(this._child.stdin, { jsonrpc: '2.0', id: msg.id, result: result === undefined ? null : result }))
          .catch((err) => writeLspMessage(this._child.stdin, {
            jsonrpc: '2.0',
            id: msg.id,
            error: { code: -32603, message: err.message || String(err) },
          }));
      } else {
        writeLspMessage(this._child.stdin, { jsonrpc: '2.0', id: msg.id, result: null });
      }
      return;
    }

    // Server -> Client notification
    if (msg && typeof msg.method === 'string') {
      const handler = this._notificationHandlers.get(msg.method);
      if (handler) {
        try { handler(msg.params); } catch (err) { this.emit('error', err); }
      }
      this.emit('notification', msg.method, msg.params);
    }
  }

  _rejectAllPending(err) {
    for (const [id, entry] of this._pending.entries()) {
      clearTimeout(entry.timer);
      entry.reject(err);
      this._pending.delete(id);
    }
  }
}

module.exports = {
  LspMessageReader,
  writeLspMessage,
  LspClientConnection,
};
