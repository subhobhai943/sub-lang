'use strict';

/**
 * Authoritative SUB Language metadata shared by the standalone LSP server
 * (`sub-lsp`) and the VS Code extension.
 *
 * Keyword lists mirror `kw_table` in `src/core/lexer.c` plus the five
 * contextual keywords recognized by `src/core/parser_enhanced.c`
 * (`switch`, `match`, `case`, `default`, `in`).
 */

const KEYWORDS = [
  // Declarations
  { name: 'let', kind: 'declaration', detail: 'Mutable variable declaration', doc: 'Declares a mutable variable in the current scope.\n\n```sub\nlet count = 0\nlet name: string = "SUB"\n```' },
  { name: 'const', kind: 'declaration', detail: 'Constant declaration', doc: 'Declares an immutable constant value.\n\n```sub\nconst MAX_RETRIES = 5\n```' },
  { name: 'var', kind: 'declaration', deprecated: true, replacement: 'let', detail: 'Deprecated alias for `let`', doc: 'Deprecated alias for `let` (still supported). Prefer `let` for canonical SUB code.' },
  { name: 'fn', kind: 'declaration', detail: 'Function declaration', doc: 'Declares a named function or method.\n\n```sub\nfn add(a: int, b: int): int {\n    return a + b\n}\n```' },
  { name: 'function', kind: 'declaration', deprecated: true, replacement: 'fn', detail: 'Deprecated alias for `fn`', doc: 'Deprecated alias for `fn` (still supported). Prefer `fn` for canonical SUB code.' },
  { name: 'def', kind: 'declaration', deprecated: true, replacement: 'fn', detail: 'Deprecated alias for `fn`', doc: 'Deprecated alias for `fn` (still supported). Prefer `fn` for canonical SUB code.' },
  { name: 'class', kind: 'declaration', detail: 'Class declaration', doc: 'Declares a class with fields, constructor (`fn init`), and methods.' },
  { name: 'extends', kind: 'declaration', detail: 'Class inheritance', doc: 'Specifies a superclass in a `class` declaration.' },
  { name: 'implements', kind: 'declaration', detail: 'Interface implementation', doc: 'Declares interface conformance on a `class`.' },
  { name: 'import', kind: 'declaration', detail: 'Module or polyglot import', doc: 'Imports a standard library module, local `.sb` file, global package, or polyglot library (`python:`, `js:`, `rust:`, `c:`).' },
  { name: 'ffi', kind: 'declaration', detail: 'Declarative C/native FFI block', doc: 'Declares typed bindings to functions in a native shared library (`.so`, `.dylib`, `.dll`).' },

  // Control flow
  { name: 'if', kind: 'control', detail: 'Conditional branch', doc: 'Executes a block when the condition evaluates to truthy.' },
  { name: 'elif', kind: 'control', detail: 'Else-if conditional branch', doc: 'Chains an additional conditional branch after `if`.' },
  { name: 'else', kind: 'control', detail: 'Fallback branch', doc: 'Executes when preceding `if`/`elif` conditions are false.' },
  { name: 'for', kind: 'control', detail: 'Loop over range or iterable', doc: 'Iterates over an array, string, or `range(...)`.\n\n```sub\nfor i in range(0, 10) {\n    println(i)\n}\n```' },
  { name: 'in', kind: 'control', detail: 'Iteration / membership keyword', doc: 'Used in `for item in iterable` loops.' },
  { name: 'while', kind: 'control', detail: 'Pre-condition loop', doc: 'Repeats a block while the condition remains truthy.' },
  { name: 'do', kind: 'control', detail: 'Post-condition do-while loop', doc: 'Executes the body at least once before checking `while <cond>`.' },
  { name: 'switch', kind: 'control', detail: 'Multi-way branch', doc: 'Matches an expression against `case` labels and optional `default:`.' },
  { name: 'match', kind: 'control', detail: 'Pattern / value match', doc: 'Alias for `switch` multi-way branching.' },
  { name: 'case', kind: 'control', detail: 'Switch/match branch label', doc: 'Defines a matching arm inside `switch` or `match`.' },
  { name: 'default', kind: 'control', detail: 'Default switch/match arm', doc: 'Fallback arm inside `switch` or `match`.' },
  { name: 'break', kind: 'control', detail: 'Exit loop or switch', doc: 'Immediately terminates the innermost loop or `switch`.' },
  { name: 'continue', kind: 'control', detail: 'Skip to next loop iteration', doc: 'Advances the innermost loop to its next iteration.' },
  { name: 'return', kind: 'control', detail: 'Return from function', doc: 'Exits the current function and optionally returns a value.' },
  { name: 'try', kind: 'control', detail: 'Exception handling block', doc: 'Runs code that may throw an error, paired with `catch` and/or `finally`.' },
  { name: 'catch', kind: 'control', detail: 'Catch thrown error', doc: 'Handles an error thrown inside the preceding `try` block.' },
  { name: 'finally', kind: 'control', detail: 'Cleanup block', doc: 'Always executes after `try` / `catch`.' },
  { name: 'throw', kind: 'control', detail: 'Throw an error value', doc: 'Raises an exception caught by an enclosing `try`/`catch`.' },
  { name: 'why', kind: 'control', detail: 'Value provenance inspection', doc: 'Inspects the runtime provenance and derivation trace of a value (`why expr`).' },
  { name: 'tx', kind: 'control', detail: 'Reversible state transaction', doc: 'Executes state updates atomically; rolls back automatically on error or failed `guard()`.' },
  { name: 'end', kind: 'control', deprecated: true, replacement: '}', detail: 'Deprecated block terminator', doc: 'Deprecated block closer (still supported). Prefer `{ ... }` braces in canonical SUB.' },

  // Types
  { name: 'int', kind: 'type', detail: '64-bit signed integer type', doc: '64-bit signed integer type (`int64_t`) and conversion builtin.' },
  { name: 'float', kind: 'type', detail: '64-bit floating-point type', doc: 'IEEE 754 double-precision floating-point type (`double`) and conversion builtin.' },
  { name: 'string', kind: 'type', detail: 'UTF-8 string type', doc: 'UTF-8 text string type.' },
  { name: 'bool', kind: 'type', detail: 'Boolean type', doc: 'Boolean type (`true` or `false`) and conversion builtin.' },
  { name: 'auto', kind: 'type', detail: 'Inferred / dynamic type', doc: 'Lets the compiler infer or dynamically type a binding or parameter.' },
  { name: 'void', kind: 'type', detail: 'No return value', doc: 'Indicates a function or FFI binding returns no value.' },

  // Language constants
  { name: 'true', kind: 'constant', detail: 'Boolean literal true', doc: 'Boolean truth literal.' },
  { name: 'false', kind: 'constant', detail: 'Boolean literal false', doc: 'Boolean falsehood literal.' },
  { name: 'null', kind: 'constant', detail: 'Null literal', doc: 'Represents the absence of a value.' },
  { name: 'nil', kind: 'constant', deprecated: true, replacement: 'null', detail: 'Deprecated alias for `null`', doc: 'Deprecated alias for `null` (still supported). Prefer `null`.' },

  // Other keywords
  { name: 'embed', kind: 'other', detail: 'Embedded foreign code block', doc: 'Starts an embedded code block (`#embed css`, `#embed cpp`, etc.).' },
  { name: 'endembed', kind: 'other', detail: 'End embedded block', doc: 'Closes an `#embed` block.' },
  { name: 'cpp', kind: 'other', detail: 'C++ embed target', doc: 'Target specifier for embedded C++ blocks.' },
  { name: 'python', kind: 'other', detail: 'Python embed target', doc: 'Target specifier for embedded Python blocks.' },
  { name: 'javascript', kind: 'other', detail: 'JavaScript embed target', doc: 'Target specifier for embedded JavaScript blocks.' },
  { name: 'rust', kind: 'other', detail: 'Rust embed target', doc: 'Target specifier for embedded Rust blocks.' },
  { name: 'ui', kind: 'other', detail: 'UI embed block', doc: 'Declarative UI target specifier.' },
  { name: 'new', kind: 'other', detail: 'Object instantiation', doc: 'Instantiates a class (`new ClassName(args...)`).' },
  { name: 'this', kind: 'other', detail: 'Current instance reference', doc: 'Refers to the current class instance inside a method or `init`.' },
  { name: 'super', kind: 'other', detail: 'Superclass reference', doc: 'Refers to the parent class implementation.' },
  { name: 'static', kind: 'other', detail: 'Static class member', doc: 'Marks a class field or method as static.' },
  { name: 'private', kind: 'other', detail: 'Private visibility modifier', doc: 'Restricts member access to the declaring class.' },
  { name: 'public', kind: 'other', detail: 'Public visibility modifier', doc: 'Exposes a class member publicly.' },
  { name: 'protected', kind: 'other', detail: 'Protected visibility modifier', doc: 'Exposes a class member to subclasses.' },
  { name: 'async', kind: 'other', detail: 'Async function modifier', doc: 'Marks a function as asynchronous.' },
  { name: 'await', kind: 'other', detail: 'Await async expression', doc: 'Suspends execution until an async result resolves.' },
  { name: 'yield', kind: 'other', detail: 'Generator yield', doc: 'Yields a value from a generator function.' },
];

const KEYWORD_MAP = new Map(KEYWORDS.map((k) => [k.name, k]));

const DEPRECATED_KEYWORDS = {
  var: { replacement: 'let', message: "'var' is deprecated - use 'let' to declare a variable" },
  function: { replacement: 'fn', message: "'function' is deprecated - use 'fn' to declare a function" },
  def: { replacement: 'fn', message: "'def' is deprecated - use 'fn' to declare a function" },
  nil: { replacement: 'null', message: "'nil' is deprecated - use 'null' for the empty value" },
};

/**
 * Helper to define a builtin entry succinctly.
 */
function b(name, params, returns, category, doc) {
  const paramList = params.map((p) => {
    const colon = p.indexOf(':');
    if (colon >= 0) {
      return { name: p.slice(0, colon).trim(), type: p.slice(colon + 1).trim(), label: p.trim() };
    }
    return { name: p.trim(), type: 'auto', label: p.trim() };
  });
  const sig = `${name}(${params.join(', ')})${returns ? `: ${returns}` : ''}`;
  return { name, params: paramList, returns: returns || 'auto', category, signature: sig, doc };
}

const BUILTINS = [
  // Core I/O & conversion
  b('print', ['...values: auto'], 'void', 'Core', 'Writes values to stdout without a trailing newline.'),
  b('println', ['...values: auto'], 'void', 'Core', 'Writes values to stdout followed by a newline.'),
  b('eprintln', ['...values: auto'], 'void', 'Core', 'Writes values to stderr followed by a newline.'),
  b('show', ['...values: auto'], 'void', 'Core', 'Alias for `println(...)`.'),
  b('input', ['prompt?: string'], 'string', 'Core', 'Reads a line of text from stdin (printing optional prompt).'),
  b('len', ['value: string | array | object'], 'int', 'Core', 'Returns the length of a string, array, or object key count.'),
  b('length', ['value: string | array | object'], 'int', 'Core', 'Alias for `len(value)`.'),
  b('range', ['start_or_end: int', 'end?: int', 'step?: int'], 'array', 'Core', 'Creates an integer range array `[start, ..., end)`.'),
  b('type', ['value: auto'], 'string', 'Core', 'Returns the runtime type name of `value` (`"int"`, `"float"`, `"string"`, `"bool"`, `"array"`, `"object"`, `"null"`).'),
  b('str', ['value: auto'], 'string', 'Core', 'Converts any value to its string representation.'),
  b('to_string', ['value: auto'], 'string', 'Core', 'Alias for `str(value)`.'),
  b('int', ['value: auto'], 'int', 'Core', 'Converts a number, boolean, or numeric string to a 64-bit integer.'),
  b('float', ['value: auto'], 'float', 'Core', 'Converts a number or numeric string to a 64-bit float.'),
  b('bool', ['value: auto'], 'bool', 'Core', 'Converts a value to boolean truthiness.'),
  b('ord', ['ch: string'], 'int', 'Core', 'Returns the ASCII/byte code of the first character in `ch`.'),
  b('chr', ['code: int'], 'string', 'Core', 'Returns a single-character string for ASCII/byte `code`.'),

  // Math
  b('abs', ['x: int | float'], 'int | float', 'Math', 'Returns the absolute value of `x`.'),
  b('sqrt', ['x: float'], 'float', 'Math', 'Returns the square root of `x`.'),
  b('min', ['a: int | float', 'b: int | float'], 'int | float', 'Math', 'Returns the smaller of `a` and `b`.'),
  b('max', ['a: int | float', 'b: int | float'], 'int | float', 'Math', 'Returns the larger of `a` and `b`.'),
  b('floor', ['x: float'], 'float', 'Math', 'Rounds `x` down to the nearest integer value.'),
  b('ceil', ['x: float'], 'float', 'Math', 'Rounds `x` up to the nearest integer value.'),
  b('round', ['x: float'], 'float', 'Math', 'Rounds `x` to the nearest integer value.'),
  b('sin', ['radians: float'], 'float', 'Math', 'Computes sine of `radians`.'),
  b('cos', ['radians: float'], 'float', 'Math', 'Computes cosine of `radians`.'),
  b('tan', ['radians: float'], 'float', 'Math', 'Computes tangent of `radians`.'),
  b('log', ['x: float'], 'float', 'Math', 'Computes natural logarithm `ln(x)`.'),
  b('exp', ['x: float'], 'float', 'Math', 'Computes `e^x`.'),
  b('pow', ['base: float', 'exp: float'], 'float', 'Math', 'Computes `base` raised to `exp`.'),

  // Arrays & Strings & Objects
  b('push', ['arr: array', 'item: auto'], 'array', 'Collections', 'Appends `item` to the end of `arr`.'),
  b('pop', ['arr: array'], 'auto', 'Collections', 'Removes and returns the last element of `arr`.'),
  b('append', ['arr: array', 'item: auto'], 'array', 'Collections', 'Appends `item` to `arr`.'),
  b('split', ['text: string', 'delimiter: string'], 'array', 'Strings', 'Splits `text` by `delimiter` into an array of strings.'),
  b('join', ['items: array', 'separator: string'], 'string', 'Strings', 'Joins array elements into a string separated by `separator`.'),
  b('upper', ['text: string'], 'string', 'Strings', 'Converts `text` to uppercase.'),
  b('lower', ['text: string'], 'string', 'Strings', 'Converts `text` to lowercase.'),
  b('trim', ['text: string'], 'string', 'Strings', 'Strips leading and trailing whitespace from `text`.'),
  b('substring', ['text: string', 'start: int', 'end: int'], 'string', 'Strings', 'Returns the slice `[start, end)` of `text`.'),
  b('replace', ['text: string', 'from: string', 'to: string'], 'string', 'Strings', 'Replaces all occurrences of `from` with `to` in `text`.'),
  b('contains', ['haystack: string | array', 'needle: auto'], 'bool', 'Strings', 'Returns `true` if `haystack` contains `needle`.'),
  b('starts_with', ['text: string', 'prefix: string'], 'bool', 'Strings', 'Returns `true` if `text` starts with `prefix`.'),
  b('ends_with', ['text: string', 'suffix: string'], 'bool', 'Strings', 'Returns `true` if `text` ends with `suffix`.'),
  b('index_of', ['text: string', 'needle: string'], 'int', 'Strings', 'Returns the first index of `needle` in `text`, or `-1`.'),
  b('find', ['text: string', 'needle: string'], 'int', 'Strings', 'Returns the first index of `needle` in `text`, or `-1`.'),
  b('char_at', ['text: string', 'index: int'], 'string', 'Strings', 'Returns the 1-character string at `index`.'),
  b('keys', ['obj: object'], 'array', 'Collections', 'Returns an array of all keys in `obj`.'),
  b('object_keys', ['obj: object'], 'array', 'Collections', 'Returns an array of all keys in `obj`.'),
  b('values', ['obj: object'], 'array', 'Collections', 'Returns an array of all values in `obj`.'),
  b('has_key', ['obj: object', 'key: string'], 'bool', 'Collections', 'Returns `true` if `obj` contains `key`.'),
  b('delete_key', ['obj: object', 'key: string'], 'bool', 'Collections', 'Deletes `key` from `obj`.'),

  // Filesystem & OS
  b('read_file', ['path: string'], 'string', 'FS/OS', 'Reads the entire file at `path` as a string.'),
  b('write_file', ['path: string', 'content: string'], 'bool', 'FS/OS', 'Writes `content` to `path`, replacing any existing file.'),
  b('append_file', ['path: string', 'content: string'], 'bool', 'FS/OS', 'Appends `content` to `path`.'),
  b('read_bytes', ['path: string'], 'array', 'FS/OS', 'Reads raw file bytes as an array of integers (`0..255`), binary-safe.'),
  b('write_bytes', ['path: string', 'bytes: array'], 'bool', 'FS/OS', 'Writes an array of raw byte integers (`0..255`) to `path`, binary-safe.'),
  b('file_exists', ['path: string'], 'bool', 'FS/OS', 'Returns `true` if a file or directory exists at `path`.'),
  b('is_dir', ['path: string'], 'bool', 'FS/OS', 'Returns `true` if `path` is a directory.'),
  b('mkdir', ['path: string'], 'bool', 'FS/OS', 'Creates a directory at `path`.'),
  b('list_dir', ['path: string'], 'array', 'FS/OS', 'Lists entry names inside directory `path`.'),
  b('remove', ['path: string'], 'bool', 'FS/OS', 'Removes a file or empty directory at `path`.'),
  b('rename', ['old_path: string', 'new_path: string'], 'bool', 'FS/OS', 'Renames or moves `old_path` to `new_path`.'),
  b('cwd', [], 'string', 'FS/OS', 'Returns the current working directory path (cross-platform Linux/macOS/BSD/Windows).'),
  b('env', ['name: string'], 'string', 'FS/OS', 'Gets environment variable `name` (or `""` if unset).'),
  b('set_env', ['name: string', 'value: string'], 'bool', 'FS/OS', 'Sets environment variable `name` to `value`.'),
  b('args', [], 'array', 'FS/OS', 'Returns command-line arguments passed to the SUB program.'),
  b('exit', ['code?: int'], 'void', 'FS/OS', 'Terminates the process with exit status `code` (default `0`).'),
  b('exec', ['command: string'], 'object', 'FS/OS', 'Executes a shell command and returns `{ok, code, out}`.'),
  b('exec_argv', ['argv: array'], 'object', 'FS/OS', 'Safely executes a program directly without a shell (zero shell injection) on POSIX, BSD, and Windows; returns `{ok, code, out, err}`.'),
  b('time_ms', [], 'int', 'FS/OS', 'Returns monotonic/wall-clock milliseconds as a 64-bit integer.'),
  b('sleep_ms', ['ms: int'], 'void', 'FS/OS', 'Sleeps for `ms` milliseconds.'),

  // JSON & Crypto & Runtime
  b('json_parse', ['text: string'], 'object | array', 'JSON/Crypto', 'Parses RFC 8259 JSON text into SUB objects/arrays/primitives (exits 70 on malformed JSON).'),
  b('json_parse_array', ['text: string'], 'array', 'JSON/Crypto', 'Parses a JSON array string into a SUB array.'),
  b('json_stringify', ['value: auto'], 'string', 'JSON/Crypto', 'Serializes a SUB value to compact RFC 8259 JSON.'),
  b('json_valid', ['text: string'], 'bool', 'JSON/Crypto', 'Non-fatally validates whether `text` is valid RFC 8259 JSON.'),
  b('sha256', ['text: string'], 'string', 'JSON/Crypto', 'Computes the lowercase hex SHA-256 digest of `text`.'),
  b('sha256_file', ['path: string'], 'string', 'JSON/Crypto', 'Computes the binary-safe lowercase hex SHA-256 digest of file `path` (or `""` if unreadable).'),
  b('fast_backend', [], 'string', 'Runtime', 'Returns the active fast kernel backend (`"rust"` or `"c"`).'),

  // Reversible State
  b('guard', ['condition: bool', 'message?: string'], 'void', 'Reversible State', 'Asserts an invariant inside a `tx` block; triggers automatic rollback if false.'),
  b('diff', ['a: auto', 'b: auto'], 'object', 'Reversible State', 'Computes a structural diff between two snapshots/states.'),
  b('timeline', ['target: auto'], 'array', 'Reversible State', 'Returns recorded state history entries for `target`.'),
  b('freeze', ['value: auto'], 'auto', 'Reversible State', 'Creates an immutable snapshot of `value`.'),
  b('fingerprint', ['value: auto'], 'string', 'Reversible State', 'Returns a deterministic content hash fingerprint for `value`.'),

  // Networking & HTTP
  b('net_fetch', ['url: string'], 'string', 'HTTP/TCP', 'Performs an HTTP GET request and returns the response body.'),
  b('net_post', ['url: string', 'body: string', 'content_type?: string'], 'string', 'HTTP/TCP', 'Performs an HTTP POST request and returns the response body.'),
  b('net_download', ['url: string', 'dest_path: string'], 'bool', 'HTTP/TCP', 'Downloads an HTTP resource directly to `dest_path`.'),
  b('tcp_listen', ['host: string', 'port: int'], 'int', 'HTTP/TCP', 'Opens a TCP listening socket (`port = 0` for ephemeral port) and returns a handle or `-1`.'),
  b('tcp_accept', ['server_fd: int'], 'int', 'HTTP/TCP', 'Accepts an incoming TCP connection and returns a client socket handle.'),
  b('tcp_connect', ['host: string', 'port: int'], 'int', 'HTTP/TCP', 'Connects to a remote TCP endpoint and returns a socket handle or `-1`.'),
  b('tcp_read', ['fd: int', 'max_bytes?: int'], 'string', 'HTTP/TCP', 'Reads up to `max_bytes` from a TCP socket.'),
  b('tcp_write', ['fd: int', 'data: string'], 'int', 'HTTP/TCP', 'Writes `data` to a TCP socket and returns bytes written.'),
  b('tcp_close', ['fd: int'], 'bool', 'HTTP/TCP', 'Closes a TCP socket handle.'),
  b('tcp_peer', ['fd: int'], 'string', 'HTTP/TCP', 'Returns the remote peer `"ip:port"` for an accepted socket.'),
  b('tcp_port', ['server_fd: int'], 'int', 'HTTP/TCP', 'Returns the bound local port of a listening TCP socket.'),
  b('http_read_request', ['fd: int'], 'object', 'HTTP/TCP', 'Parses an HTTP/1.1 request from `fd` into `{method, path, query, headers, body}` or `null`.'),
  b('http_send_response', ['fd: int', 'status: int', 'content_type: string', 'body: string'], 'bool', 'HTTP/TCP', 'Sends an HTTP/1.1 response with status, content-type, and body.'),
  b('http_respond', ['fd: int', 'status: int', 'headers: object', 'body: string'], 'bool', 'HTTP/TCP', 'Sends an HTTP/1.1 response with custom sanitized headers.'),
  b('http_route_match', ['path: string', 'prefix: string'], 'bool', 'HTTP/TCP', 'Checks whether `path` matches route `prefix`.'),
  b('http_status_text', ['status: int'], 'string', 'HTTP/TCP', 'Returns the standard HTTP reason phrase for `status`.'),

  // TLS 1.2/1.3 & HTTPS
  b('tls_is_ready', [], 'bool', 'TLS/HTTPS', 'Returns `true` if OpenSSL/LibreSSL was dynamically loaded and TLS is ready.'),
  b('tls_version', [], 'string', 'TLS/HTTPS', 'Returns the loaded OpenSSL/LibreSSL version string.'),
  b('tls_last_error', [], 'string', 'TLS/HTTPS', 'Returns the last TLS error message.'),
  b('tls_listen', ['host: string', 'port: int', 'cert_path: string', 'key_path: string', 'ca_path?: string'], 'int', 'TLS/HTTPS', 'Starts a TLS 1.2/1.3 listening server (with optional mTLS client CA).'),
  b('tls_accept', ['server_handle: int'], 'int', 'TLS/HTTPS', 'Accepts a TLS connection and performs the server handshake.'),
  b('tls_connect', ['host: string', 'port: int', 'verify?: bool', 'ca_path?: string'], 'int', 'TLS/HTTPS', 'Opens a verified TLS 1.2/1.3 client connection with SNI and hostname checks.'),
  b('tls_read', ['handle: int', 'max_bytes?: int'], 'string', 'TLS/HTTPS', 'Reads decrypted bytes from a TLS connection.'),
  b('tls_write', ['handle: int', 'data: string'], 'int', 'TLS/HTTPS', 'Encrypts and writes `data` to a TLS connection.'),
  b('tls_close', ['handle: int'], 'bool', 'TLS/HTTPS', 'Gracefully shuts down and closes a TLS handle.'),
  b('tls_port', ['server_handle: int'], 'int', 'TLS/HTTPS', 'Returns the bound port of a TLS listener.'),
  b('tls_peer_cert', ['handle: int'], 'string', 'TLS/HTTPS', 'Returns peer certificate subject info for a TLS connection.'),
  b('tls_cipher', ['handle: int'], 'string', 'TLS/HTTPS', 'Returns the negotiated TLS cipher suite name.'),
  b('https_read_request', ['handle: int'], 'object', 'TLS/HTTPS', 'Reads and parses an HTTP/1.1 request over TLS (`{method, path, query, headers, body, tls_protocol, tls_cipher}`).'),
  b('https_send_response', ['handle: int', 'status: int', 'content_type: string', 'body: string'], 'bool', 'TLS/HTTPS', 'Sends an HTTPS response with HSTS and security headers.'),
  b('https_respond', ['handle: int', 'status: int', 'headers: object', 'body: string'], 'bool', 'TLS/HTTPS', 'Sends an HTTPS response with custom CRLF-sanitized headers.'),
  b('https_request', ['method: string', 'url: string', 'headers?: object', 'body?: string', 'verify?: bool', 'ca_path?: string'], 'object', 'TLS/HTTPS', 'Performs an HTTPS request with redirect following and cross-origin credential stripping.'),
  b('https_fetch', ['url: string', 'verify?: bool', 'ca_path?: string'], 'object', 'TLS/HTTPS', 'Performs an HTTPS GET request.'),
  b('https_post', ['url: string', 'body: string', 'content_type?: string', 'verify?: bool', 'ca_path?: string'], 'object', 'TLS/HTTPS', 'Performs an HTTPS POST request.'),
  b('https_download', ['url: string', 'dest_path: string', 'headers?: object', 'verify?: bool', 'ca_path?: string'], 'object', 'TLS/HTTPS', 'Streams a binary HTTPS download to `dest_path` with redirect support and SHA-256 digest (`{ok, status, bytes, sha256, error}`).'),

  // Databases (SQLite3 & PostgreSQL Wire v3.0)
  b('db_open', ['dsn: string'], 'int', 'Database', 'Opens a SQLite3 (`sqlite:path` / `:memory:`) or PostgreSQL (`postgres://...`) connection handle.'),
  b('db_close', ['conn: int'], 'bool', 'Database', 'Closes a database connection handle.'),
  b('db_exec', ['conn: int', 'sql: string', 'params?: array'], 'int', 'Database', 'Executes a parameterized DDL/DML SQL statement and returns affected row count.'),
  b('db_query', ['conn: int', 'sql: string', 'params?: array'], 'array', 'Database', 'Executes a parameterized SQL query and returns an array of row objects.'),
  b('db_query_one', ['conn: int', 'sql: string', 'params?: array'], 'object', 'Database', 'Executes a parameterized SQL query and returns the first row object or `null`.'),
  b('db_begin', ['conn: int'], 'bool', 'Database', 'Begins a database transaction.'),
  b('db_commit', ['conn: int'], 'bool', 'Database', 'Commits the current database transaction.'),
  b('db_rollback', ['conn: int'], 'bool', 'Database', 'Rolls back the current database transaction.'),
  b('db_last_insert_id', ['conn: int'], 'int', 'Database', 'Returns the last inserted row ID.'),
  b('db_rows_affected', ['conn: int'], 'int', 'Database', 'Returns the row count affected by the last statement.'),
  b('db_error', ['conn?: int'], 'string', 'Database', 'Returns the last database error message.'),
  b('db_driver', ['conn: int'], 'string', 'Database', 'Returns the active database driver (`"sqlite"` or `"postgres"`).'),
  b('db_available', ['driver: string'], 'bool', 'Database', 'Checks if a database driver (`"sqlite"` or `"postgres"`) is available at runtime.'),
  b('db_version', ['conn?: int'], 'string', 'Database', 'Returns the database engine version string.'),
  b('pg_ping', ['conn: int'], 'bool', 'Database', 'Pings an open PostgreSQL Wire v3.0 connection.'),

  // Native FFI
  b('ffi_open', ['lib_path: string'], 'int', 'FFI', 'Dynamically loads a shared library (`.so`, `.dylib`, `.dll`) and returns a handle or `-1`.'),
  b('ffi_sym', ['lib: int', 'symbol_name: string'], 'int', 'FFI', 'Resolves a symbol address from a loaded library handle.'),
  b('ffi_close', ['lib: int'], 'bool', 'FFI', 'Closes a dynamically loaded library handle.'),
  b('ffi_error', [], 'string', 'FFI', 'Returns the last dynamic loader error string.'),
  b('ffi_call', ['sym: int', 'ret_type: string', 'args: array'], 'auto', 'FFI', 'Invokes a native C symbol with specified return type (`"int"`, `"float"`, `"string"`, `"bool"`, `"void"`).'),
  b('ffi_call_int', ['sym: int', 'args: array'], 'int', 'FFI', 'Invokes a native C symbol returning `int64_t`.'),
  b('ffi_call_float', ['sym: int', 'args: array'], 'float', 'FFI', 'Invokes a native C symbol returning `double`.'),
  b('ffi_call_str', ['sym: int', 'args: array'], 'string', 'FFI', 'Invokes a native C symbol returning `const char*`.'),
  b('ffi_call_void', ['sym: int', 'args: array'], 'void', 'FFI', 'Invokes a native C symbol returning `void`.'),
  b('ffi_alloc', ['size: int'], 'int', 'FFI', 'Allocates `size` zeroed bytes on the C heap and returns a pointer integer.'),
  b('ffi_free', ['ptr: int'], 'void', 'FFI', 'Frees memory allocated with `ffi_alloc`.'),
  b('ffi_read_str', ['ptr: int'], 'string', 'FFI', 'Reads a NUL-terminated C string from pointer `ptr`.'),
  b('ffi_write_bytes', ['ptr: int', 'data: string | array'], 'int', 'FFI', 'Writes string or byte-array data to raw memory at `ptr`.'),
  b('foreign_bind', ['module: object', 'symbol: string', 'ret_type: string', 'arg_types: array'], 'void', 'FFI', 'Binds a typed C symbol onto an imported `c:` polyglot module.'),
];

const BUILTIN_MAP = new Map(BUILTINS.map((item) => [item.name, item]));

const STDLIB_MODULES = [
  { name: 'arrays', doc: 'Functional array utilities (map, filter, reduce, sort, unique, flatten, chunk).' },
  { name: 'bits', doc: 'Bitwise helpers, bitmasks, shifts, popcount, and rotations.' },
  { name: 'cli', doc: 'Command-line argument parsing (`cli_command`, `cli_positionals`, `cli_has_flag`, `cli_get_option`).' },
  { name: 'collections', doc: 'High-level data structures (Set, Stack, Queue, Map helpers).' },
  { name: 'csv', doc: 'RFC 4180 CSV parser and serializer.' },
  { name: 'datetime', doc: 'Timestamps, ISO-8601 formatting, calendar & duration arithmetic.' },
  { name: 'db', doc: 'Unified SQLite3 & PostgreSQL database helpers.' },
  { name: 'encoding', doc: 'Base64, hex, URL percent-encoding, and UTF-8 codecs.' },
  { name: 'format', doc: 'String templating, padding, number/table formatting.' },
  { name: 'fs', doc: 'Cross-platform filesystem helpers (`ensure_dir`, `read_lines`, `write_lines`, binary-safe `copy_file`, `walk`, guarded `remove_tree`).' },
  { name: 'glob', doc: 'Wildcard glob pattern matching (`*`, `?`, `**`).' },
  { name: 'hash', doc: 'SHA-256, FNV-1a, CRC32, and HMAC hashing utilities.' },
  { name: 'http', doc: 'HTTP/1.1 server routing, query parsing, JSON/HTML responses.' },
  { name: 'https', doc: 'TLS 1.2/1.3 HTTPS server/client helpers (`https_listen`, `https_get_ca`, `https_download_ca`, Express-style routing).' },
  { name: 'ini', doc: 'INI / `.env` configuration file parser and writer.' },
  { name: 'io', doc: 'Buffered console and stream I/O helpers.' },
  { name: 'json', doc: 'RFC 8259 JSON parsing, typed accessors (`json_get_str`, `json_get_int`, `json_get_bool`, `json_get_obj`, `json_get_arr`), validation, and serialization.' },
  { name: 'math', doc: 'Mathematical constants (`PI`, `E`), trigonometry, combinatorics, clamp, lerp.' },
  { name: 'path', doc: 'Cross-platform POSIX & Windows path manipulation (`path_join`, `dirname`, `basename`, `extname`, `is_absolute`, `normalize`).' },
  { name: 'postgres', doc: 'PostgreSQL Wire v3.0 client wrappers with SCRAM-SHA-256 and TLS.' },
  { name: 'random', doc: 'PRNG helpers for integers, floats, choices, and shuffling.' },
  { name: 'semver', doc: 'SemVer 2.0.0 parsing, `semver_valid`, comparison, and full range matching (`^`, `~`, `>=`, `<=`, `>`, `<`, `=`, `*`, `,`, `||`).' },
  { name: 'sqlite', doc: 'SQLite3 convenience wrappers and transaction helpers.' },
  { name: 'stats', doc: 'Descriptive statistics (mean, median, variance, stddev, percentiles).' },
  { name: 'strings', doc: 'Rich string utilities (`strip_prefix`, `strip_suffix`, `capitalize`, `pad_left`, `replace_first`).' },
  { name: 'testing', doc: 'Unit test assertions (`assert_eq`, `assert_ne`, `assert_true`, `assert_contains`).' },
  { name: 'tls', doc: 'Low-level TLS 1.2/1.3 socket server and client wrappers.' },
  { name: 'url', doc: 'URL parser, builder, and query-string utilities.' },
  { name: 'vec', doc: '2D/3D/N-D vector math operations.' },
];

const STDLIB_MAP = new Map(STDLIB_MODULES.map((m) => [m.name, m]));

const POLYGLOT_PREFIXES = [
  { prefix: 'python:', detail: 'Import a Python package (uv/pip managed)', doc: 'Imports a Python module from `.sub_pkgs/python_site`, `~/.sub_pkgs/python_venv`, or system Python.' },
  { prefix: 'js:', detail: 'Import a Node.js / npm package (CJS or ESM)', doc: 'Imports a JavaScript/Node.js package via the SUB polyglot bridge.' },
  { prefix: 'rust:', detail: 'Import a compiled Rust cdylib crate', doc: 'Imports a Rust crate built as a `cdylib` under `.sub_pkgs/rust/` or `~/.sub_pkgs/rust/`.' },
  { prefix: 'c:', detail: 'Import a native C shared library', doc: 'Loads a native C shared library (`.so`, `.dylib`, `.dll`) for typed FFI binding.' },
];

const NATIVE_CROSS_TARGETS = [
  { label: 'x86_64-linux', description: 'Linux x86-64 static ELF (zero GCC)' },
  { label: 'aarch64-linux', description: 'Linux ARM64 static ELF (zero GCC)' },
  { label: 'arm32-linux', description: 'Linux ARMv7 32-bit static ELF' },
  { label: 'riscv64-linux', description: 'Linux RISC-V 64-bit static ELF' },
  { label: 'riscv32-linux', description: 'Linux RISC-V 32-bit static ELF' },
  { label: 'x86-linux', description: 'Linux x86 32-bit static ELF' },
  { label: 'x86_64-windows', description: 'Windows x86-64 standalone PE32+ (.exe, zero MinGW)' },
  { label: 'aarch64-android', description: 'Android ARM64-v8a 16KB-page ELF (zero NDK)' },
  { label: 'arm32-android', description: 'Android armeabi-v7a ELF' },
  { label: 'x86_64-android', description: 'Android x86-64 ELF' },
  { label: 'x86-android', description: 'Android x86 ELF' },
];

const TRANSPILE_TARGETS = [
  { label: 'python', extension: '.py', description: 'Python 3' },
  { label: 'javascript', extension: '.js', description: 'JavaScript (Node.js)' },
  { label: 'typescript', extension: '.ts', description: 'TypeScript' },
  { label: 'c', extension: '.c', description: 'Portable C11' },
  { label: 'cpp', extension: '.cpp', description: 'C++' },
  { label: 'rust', extension: '.rs', description: 'Rust' },
  { label: 'go', extension: '.go', description: 'Go' },
  { label: 'java', extension: '.java', description: 'Java' },
  { label: 'kotlin', extension: '.kt', description: 'Kotlin' },
  { label: 'swift', extension: '.swift', description: 'Swift' },
  { label: 'ruby', extension: '.rb', description: 'Ruby' },
  { label: 'assembly', extension: '.asm', description: 'x86-64 Assembly' },
  { label: 'css', extension: '.css', description: 'CSS3 Stylesheet' },
  { label: 'web', extension: '.html', description: 'HTML/JS Web App' },
  { label: 'android', extension: '.java', description: 'Android Java' },
  { label: 'ios', extension: '.swift', description: 'iOS Swift' },
];

module.exports = {
  KEYWORDS,
  KEYWORD_MAP,
  DEPRECATED_KEYWORDS,
  BUILTINS,
  BUILTIN_MAP,
  STDLIB_MODULES,
  STDLIB_MAP,
  POLYGLOT_PREFIXES,
  NATIVE_CROSS_TARGETS,
  TRANSPILE_TARGETS,
};
