# SUB Language Specification

This document describes the SUB grammar as it is actually implemented by
the lexer (`src/core/lexer.c`), parser (`src/core/parser_enhanced.c`), and
code generators (`src/codegen/`). If a `.sb` file uses something not listed
here, it will fail to parse or fail semantic analysis.

For features that are planned but not yet implemented, see
[`ROADMAP.md`](ROADMAP.md).

## 1. Introduction

SUB (Simple Universal Builder) is a small, easy-to-learn language that is
interpreted directly (`subi`), compiled directly to static x86-64 ELF machine
code (`subc --native`) or via a C backend (`subc --via-c`), or transpiled to
one of several target languages (`sub`).

## 2. Syntax

### 2.1 Comments

```coffee
# Single-line comment
```

Comments start with `#` and run to the end of the line. There is no
block-comment syntax.

### 2.2 Variables

```coffee
let name = "John"
let age: int = 25
const MAX = 100
```

`let` (and deprecated alias `var`) declares a mutable variable, `const`
declares one that cannot be reassigned. Optional type annotations
(`let x: float = 0`) are preserved where written; unannotated variables infer
their types from initializers and usage.

### 2.3 Data Types and Value Semantics

- **String** — UTF-8/byte text in double or single quotes, with escape sequences; indexable with `s[i]` (negative indices count from the end, returning a 1-character string) and iterable with `for ch in s`
- **Integer** — signed 64-bit integer, including decimal, hex (`0x..`), binary (`0b..`), and octal (`0o..`) literals
- **Float** — 64-bit IEEE-754 floating-point number
- **Boolean** — `true` / `false`
- **Null** — `null` (deprecated alias: `nil`)
- **Array** — `[a, b, ...]`, ordered mutable sequence; **reference semantics**: variable assignment, array/object nesting, and function calls share the same underlying mutable array across `subi`, `subc --native`, and `subc --via-c`
- **Object** — `{k: v, ...}` (string keys, literal or computed dynamic keys `obj[k]`), **reference semantics**: assignment, nesting, and function calls alias the same underlying mutable key/value map across `subi`, `subc --native`, and `subc --via-c`

### 2.4 Operators

- Arithmetic: `+` (also string concatenation), `-`, `*`, `/`, `%`, `**`
- Bitwise: `&`, `|`, `^`, `~`, `<<`, `>>` (arithmetic shift with `[0, 64)` range guard)
- Comparison & Logical: `==`, `!=`, `<`, `<=`, `>`, `>=`, `&&`, `||`, `!`
- Increment / Decrement: prefix and postfix `++` and `--`
- Compound assignment: `+=`, `-=`, `*=`, `/=`, `%=`, `**=`, `&=`, `|=`, `^=`, `<<=`, `>>=` (on identifiers, array elements, object fields, and dynamic object keys)
- Ternary: `cond ? a : b`

### 2.5 Functions

```coffee
fn add(a, b) {
    return a + b
}

# `function` and `def` are accepted as deprecated synonyms for `fn`
```

Top-level functions are hoisted before semantic validation and emitted with
forward declarations, allowing mutual recursion regardless of source order.

### 2.6 Conditionals & Control Flow

```coffee
if x > 5 {
    println("big")
} elif x > 0 {
    println("small positive")
} else {
    println("non-positive")
}

switch kind {
    case "a", "b":
        println("ab")
    default:
        println("other")
}
```

Both brace-block (`{ }`) and `end`-block styles are accepted for any
control-flow construct:

```coffee
if x > 5
    println("big")
else
    println("small")
end
```

### 2.7 Loops

```coffee
for i in range(5) {
    println(i)
}

for i in range(1, 10) {
    println(i)
}

for ch in "abc" {
    println(ch)
}

let i = 0
while i < 5 {
    println(i)
    i++
}

do {
    i--
} while i > 0
```

### 2.8 Built-in Functions

| Function | Description |
|----------|-------------|
| `println(...)` / `print(x)` / `show(x)` | Print values to stdout |
| `eprintln(...)` / `eprint(x)` | Print values to stderr |
| `input(prompt)` | Read a line from stdin |
| `str(x)` / `to_string(x)` / `int(x)` / `float(x)` / `type(x)` | Conversions and runtime type name |
| `len(x)` / `length(x)` | Length of string, array, or object |
| `push(a, v)` / `pop(a)` / `join(a, sep)` | Array mutation & formatting (also methods) |
| `split(s, sep)` / `trim(s)` / `contains(s, sub)` / `replace(s, a, b)` / `substring(s, i, j)` / `char_at(s, i)` / `upper(s)` / `lower(s)` | String helpers (also methods) |
| `ord(s)` / `chr(n)` | Byte value of first character / 1-byte string from `[0, 255]` |
| `keys(obj)` / `object_keys(obj)` / `has_key(obj, k)` | Inspect object keys |
| `read_file(p)` / `write_file(p, s)` / `append_file(p, s)` | UTF-8/text file I/O (`read_file` returns `null` when missing) |
| `read_bytes(p)` / `write_bytes(p, arr)` / `chmod(p, mode)` | Binary file I/O (`[0..255]` byte arrays) and mode bits |
| `file_exists(p)` / `is_dir(p)` / `mkdir(p)` / `list_dir(p)` / `remove(p)` / `rename(a, b)` | Filesystem queries and operations |
| `args()` / `env(name)` / `exit(code)` | CLI user arguments, environment variable lookup, process exit |
| `range(n)` / `range(a, b)` | Integer range for `for` loops |
| `sqrt` / `abs` / `floor` / `ceil` / `round` / `min` / `max` / `sha256` | Math and hashing |

## 3. Reserved Keywords

`let`, `const`, `fn`, `return`, `if`, `elif`, `else`, `for`, `in`, `while`,
`do`, `switch`, `case`, `default`, `end`, `break`, `continue`, `true`,
`false`, `null`, `and`, `or`, `not` (deprecated aliases: `var`, `function`,
`def`, `nil`).

(`embed`/`endembed` were reserved for the embed-block feature, which has been
removed from the language; the lexer may still tokenize the words, but they
are not part of SUB.)

The lexer also recognizes a larger set of keywords reserved for future use
(`class`, `try`/`catch`/`finally`/`throw`, `async`/`await`/`yield`, `ui`,
`extends`, `new`, `this`, etc.) — see [`ROADMAP.md`](ROADMAP.md) for status.

## 4. File Extension

SUB source files use the `.sb` extension.

## 5. Compiler Phases

1. **Lexical Analysis** — tokenization (`src/core/lexer.c`)
2. **Syntax Analysis** — parsing into an AST (`src/core/parser_enhanced.c`)
3. **Semantic Analysis** — type checking and validation (`src/core/semantic.c`)
4. **Code Generation** — target-specific output (`src/codegen/`), or direct
   tree-walking evaluation (`src/core/interpreter.c`) for `subi`

## 6. Supported Transpilation Targets

See the table in the main [README](../README.md#supported-transpilation-targets).

---
**Status**: Reflects the implementation as of this document's last edit.
