<p align="center">
  <img src="docs/sub-lang-logo.png" alt="SUB lang" width="260" />
</p>

<h1 align="center">SUB Programming Language</h1>

<p align="center">
  <em>Simple Universal Builder — A modern, unified multi-paradigm compiled & transpiled language</em>
</p>

<p align="center">
  <a href="https://github.com/subhobhai943/sub-lang/actions/workflows/ci.yml">
    <img src="https://github.com/subhobhai943/sub-lang/actions/workflows/ci.yml/badge.svg" alt="Build" />
  </a>
  <a href="LICENSE">
    <img src="https://img.shields.io/badge/License-MIT-blue.svg" alt="License: MIT" />
  </a>
  <img src="https://img.shields.io/badge/version-1.0.12-brightgreen" alt="Version 1.0.12" />
  <img src="https://img.shields.io/badge/transpiles%20to-13%20languages-orange" alt="Transpiles to 13 languages" />
</p>

<p align="center">
  🌐 <a href="https://subhobhai943.github.io/sub-lang/"><strong>Website</strong></a> · <a href="https://github.com/subhobhai943/sub-lang#readme">Documentation</a>
</p>

---

> **v1.0.12** — Zero-GCC static ELF native compilation across six CPU architectures (`x86_64`, `aarch64`, `arm32`, `riscv64`, `riscv32`, `x86`), a retargetable NIR optimizer with dead-code tree-shaking (62%–88% smaller cross binaries), x86-64 register allocation and runtime optimizations (1.3x–10x faster native binaries), and a computed-goto bytecode VM for `subi`.
>
> **v1.0.10** — FreeBSD joins the family: a native pkg(8) package built on a real FreeBSD VM, plus a plain FreeBSD archive for the universal installer. Installers for every supported platform: a branded Windows `.msi` with a licence page, `.deb` and `.rpm` packages for Linux, macOS `.pkg`, FreeBSD pkg, Arch PKGBUILD, Alpine APKBUILD, AppImage, and a universal `curl | sh` installer. All of them put the tools on your `PATH`, install the standard library where `import` finds it, ship `man` pages, and give `.sb` files an icon.
>
> **v1.0.8** — Native compiler that emits x86-64 machine code itself (no C compiler required), direct AST interpreter (`subi`), multi-target transpiler (`sub`), classes, and UI component declarations. (v1.0.8 also shipped embed blocks, which have since been removed from the language.)

---

## Table of Contents

- [What is SUB?](#what-is-sub)
- [Key Highlights](#key-highlights)
- [Quick Start](#quick-start)
  - [Install a release](#install-a-release)
  - [Build from Source](#build-from-source)
- [The Three Tools](#the-three-tools)
- [Language Syntax Guide](#language-syntax-guide)
  - [Variables & Types](#variables--types)
  - [Value Provenance (`why`)](#value-provenance-why)
  - [Functions](#functions)
  - [Classes & Objects](#classes--objects)
  - [Control Flow](#control-flow)
  - [Loops & Iteration](#loops--iteration)
  - [Pattern Matching](#pattern-matching)
  - [Exception Handling](#exception-handling)
  - [Networking](#networking)
  - [String & Array Methods](#string--array-methods)
  - [Cross-Platform UI Declarations](#cross-platform-ui-declarations)
- [Built-in Functions](#built-in-functions)
- [Standard Library](#standard-library)
- [Supported Transpilation Targets](#supported-transpilation-targets)
- [Numbers, division and errors](#numbers-division-and-errors)
- [Testing](#testing)
- [Architecture](#architecture)
- [Contributing](#contributing)
- [Security](#security)
- [License](#license)

---

## What is SUB?

**SUB (Simple Universal Builder)** is a clean, versatile programming language designed for developer productivity and maximum portability:

- 🚀 **Native Compilation**: `subc` emits machine code and static ELF executables itself for 6 CPU architectures (`x86_64`, `aarch64`, `arm32`, `riscv64`, `riscv32`, `x86`) — no assembler, no linker, no C compiler, no libc.
- 🔄 **Multi-Target Transpilation**: Generates idiomatic code in Python, JavaScript, TypeScript, C, C++, Rust, Go, Java, Kotlin, Swift, Ruby, x86-64 Assembly, and CSS.
- ⚡ **Direct AST Interpretation**: Run `.sb` programs instantly or interactively in REPL mode via `subi`.
- 🎨 **Minimal, Expressive Syntax**: One canonical spelling per idea - `let`, `fn`, `null`, and brace-delimited `{}` blocks. Older spellings still compile, with a deprecation note.

---

## Key Highlights

- **A compiler, not a wrapper**: on x86-64 Linux `subc` goes from `.sb` straight to machine code in one process. Nothing is shelled out to, so the machine that compiles a SUB program needs no toolchain beyond `subc` itself.
- **Dynamic & Static Flexibility**: SUB is dynamically typed, but a shared inference pass gives every function a concrete signature when targeting a statically typed language - so `fn add(a, b)` becomes `long add(long, long)` in C and `fn add(a: i64, b: i64) -> i64` in Rust without annotations.
- **Standard Library**: portable modules — `math`, `arrays`, `strings`, `io`, `path`, `format`, `testing`, `encoding`, and `collections` — plus interpreter-oriented package modules loaded with `import`.
- **Cross-Platform UI Tree**: First-class declarative syntax for UI windows, labels, buttons, and inputs.

---

## Quick Start

### Install a release

Every release ships a package for each supported platform, from the
[releases page](https://github.com/subhobhai943/sub-lang/releases). They all
install the same thing: `sub`, `subc` and `subi` on your `PATH`, the standard
library where `import` finds it, and `man sub`, `man subc`, `man subi`.

| Platform | Package | Install |
|---|---|---|
| Debian, Ubuntu, Mint | `sub-lang_*_amd64.deb` / `_arm64.deb` | `sudo dpkg -i sub-lang_*.deb` |
| Fedora, RHEL, CentOS, openSUSE | `sub-lang-*.x86_64.rpm` / `.aarch64.rpm` | `sudo dnf install ./sub-lang-*.rpm` |
| Arch Linux, Manjaro | PKGBUILD | `makepkg -si` (from `installer/arch/`) |
| Alpine Linux | APKBUILD | `abuild -r` (from `installer/alpine/`) |
| Windows | `sub-lang-*-windows-x86_64.msi` | double-click it |
| macOS (Apple Silicon) | `sub-lang-*-macos-arm64.pkg` | double-click it |
| FreeBSD | `sub-lang-*-amd64.pkg` (pkg(8)) | `sudo pkg install ./sub-lang-*-amd64.pkg` |
| Any Linux | AppImage | download and `chmod +x` it |
| Any of the above | `sub-*.tar.gz` | unpack it anywhere |

Or install with one command:

```bash
curl -fsSL https://raw.githubusercontent.com/subhobhai943/sub-lang/main/installer/install.sh | sh
```

The Windows and macOS installers ask you to accept the licence and let you
choose what gets installed. On Windows the `.msi` also associates `.sb`
files with the interpreter; on Linux the packages register the same
association with your desktop, so a `.sb` file gets the SUB icon in a file
manager.

To check it worked:

```bash
subi --version
echo 'println("hello")' > hello.sb && subi hello.sb
```

### Build from Source

```bash
git clone https://github.com/subhobhai943/sub-lang.git
cd sub-lang
make
```

This builds the three primary CLI tools:
- `./subc` — Native compiler
- `./subi` — Direct AST interpreter & REPL
- `./sub` — Multi-language transpiler

### Platform notes

The toolchain builds and runs on Linux, macOS and Windows (MinGW/MSYS2 or
MSVC). Platform handling is resolved at build time rather than assumed:

- On **x86-64 Linux**, `subc` emits machine code directly and needs no other
  tool. Everywhere else it falls back to generating C and building it with a
  host compiler, and says so when it does.
- `subc` generates code for the **host** platform and appends `.exe`
  automatically on Windows.
- On the fallback path the C compiler defaults to `clang` on macOS and `gcc`
  elsewhere. Set `CC` to override it:

  ```bash
  CC=clang ./subc hello.sb --via-c -o hello
  ```

- Console output is switched to UTF-8 on Windows so the banner and any
  box-drawing characters render correctly.

---

## The Three Tools

### 1. Native Compiler (`subc`)

Compiles SUB source code to a standalone native executable:

```bash
# Compile and create executable (default: ./hello)
./subc examples/hello_native.sb

# Specify custom executable name
./subc calculator.sb -o calc

# Run native binary
./calc
```

**Two backends.** On x86-64 Linux the default is the built-in machine-code
backend: `subc` encodes x86-64 instructions, emits its own runtime, and
writes a static ELF64 executable, all in-process. On other hosts, and for
programs using something the machine-code backend does not implement yet, it
generates C and hands that to a host compiler instead - printing a note
saying which construct forced the fallback.

```bash
./subc hello.sb --native     # require the machine-code backend; fail rather than fall back
./subc hello.sb --via-c      # generate C and build it with $CC
```

The difference is visible in what comes out:

| | machine-code backend | via a C compiler |
|---|---|---|
| Tools needed at compile time | none | a working `cc` |
| `examples/fibonacci.sb` binary | ~3.5 KB, static, no `libc` | ~16 KB, dynamically linked |
| Compile time | ~1 ms | ~100 ms |
| `fib(30)` runtime | ~13 ms | ~3 ms (`gcc -O2`) |

The generated code is unoptimised - one accumulator register, everything else
through memory - so it gives up roughly 4x against `gcc -O2` while still
running about 90x faster than the interpreter. What it buys is that nothing
else has to be installed.

**Not yet in the machine-code backend:** `input()`, `try`/`catch`,
iterating a string, and functions of more than six parameters. Programs using
these compile through the C backend automatically, and `subc` names the
construct that forced the fallback rather than failing silently.

Everything else compiles to machine code, including arrays (literals,
indexing, indexed assignment, `len`, `push`/`append`, `pop`, `for x in a`),
objects and classes (key/value objects with tagged slots, `obj.k` and
`obj["k"]` reads and writes, `o.length`, `ClassName.new` seeded with the
class's field defaults, `{key: value, ...}` rendering), the string builtins
(`substring`, `char_at`, `contains`, `replace`, `split`, `join`), `switch`,
`do`/`while`, `break`/`continue`, and top-level variables read and assigned
from inside functions.

### 2. Direct Interpreter (`subi`)

Executes SUB source code on the fly:

```bash
# Execute a script
./subi examples/fizzbuzz.sb

# Run the interactive REPL
./subi
```

All three tools accept `--help` and `--version`:

```bash
./sub --version     # sub 1.0.12
./subc --help
./subi --help
```

### 3. Multi-Target Transpiler (`sub`)

Translates `.sb` code into the target programming language of your choice:

```bash
./sub examples/fibonacci.sb python      # -> fibonacci.py
./sub examples/fibonacci.sb js          # -> fibonacci.js
./sub examples/fibonacci.sb ts          # -> fibonacci.ts
./sub examples/fibonacci.sb c           # -> fibonacci.c
./sub examples/fibonacci.sb cpp         # -> fibonacci.cpp
./sub examples/fibonacci.sb rust        # -> fibonacci.rs
./sub examples/fibonacci.sb go          # -> fibonacci.go
./sub examples/fibonacci.sb java        # -> fibonacci.java
./sub examples/fibonacci.sb kotlin      # -> fibonacci.kt
./sub examples/fibonacci.sb swift       # -> fibonacci.swift
./sub examples/fibonacci.sb ruby        # -> fibonacci.rb
./sub examples/fibonacci.sb asm         # -> fibonacci.asm
./sub examples/fibonacci.sb css         # -> fibonacci.css
```

---

## Language Syntax Guide

SUB has **one canonical spelling for each idea**. Older spellings still
compile, so existing programs keep working, but the compiler prints a
deprecation note and the docs below teach only the canonical form.

| Idea | Use this | Still accepted (deprecated) |
|------|----------|-----------------------------|
| Variable | `let` | `var` |
| Function | `fn` | `function`, `def` |
| Empty value | `null` | `nil` |
| Block | `{ ... }` | `end`-delimited blocks |

`const` is **not** an alias for `let` - it declares a value that cannot be
reassigned, so it stays.

### Variables & Types

```coffee
let name  = "SUB"        # string
let age   = 25           # integer
let pi    = 3.14159      # float
let ok    = true         # boolean
let empty = null         # empty value
const MAX = 100          # constant (cannot be reassigned)
```

### Value Provenance (`why`)

The interpreter provides `why <expr>` to inspect how a value was produced.
It returns an object rather than only printing text:

```coffee
let a = 10
let b = a * 2
let c = b + 5

let history = why(c)
println(history.depth)
println(history.sources)
println(history.text)
```

The object has `depth`, `sources`, `value`, and `text` properties. Sources
include assignments, operations, user-function calls, and runtime `input()`
values. Traces are cycle-safe and capped at 64 entries. Provenance tracking is
enabled only for a parsed program containing `why`; ordinary `subi` programs
do not create provenance records.

`why` is currently an interpreter-only feature. The C backend rejects a
program containing it with a clear compile error because it cannot preserve
runtime value history without changing the generated program's representation.

### Functions

Declare functions with `fn`:

```coffee
fn greet(name) {
    return "Hello, " + name + "!"
}

fn add(a, b) {
    return a + b
}

println(greet("World"))   # Hello, World!
println(add(10, 20))      # 30
```

Parameter and return types are inferred, including when compiling to a
statically typed target - `add` above becomes `long add(long, long)` in C and
`fn add(a: i64, b: i64) -> i64` in Rust. You can annotate explicitly when you
want to; an explicit type always wins over inference.

A function can read and assign a variable declared at the top level:

```coffee
let calls = 0

fn bump() {
    calls = calls + 1
}

bump()
bump()
println(calls)            # 2
```

There is one `calls`, and every function shares it. A parameter or a `let` of
the same name inside a function is that function's own and leaves the
top-level one alone.

Each backend spells this the way its target does - a file-scope variable in C
and C++, a `static` field in Java, a `static mut` in Rust, a `$global` in
Ruby, a `global` statement in Python, a fixed cell in the machine-code
backend - so the program means the same thing through all ten.

### Classes & Objects

```coffee
class Point {
    let x = 0
    let y = 0
}

let p = Point.new
p.x = 10
p.y = 20

println(p.x)  # 10
println(p.y)  # 20
```

A class body holds field declarations; each `.new` evaluates the defaults
into a fresh object, so instances are independent. `p.x = 10` writes the
object's slot and `p.x` reads it. Objects work through the interpreter,
both `subc` backends, and the python, javascript and ruby transpilers;
the remaining statically typed transpilers refuse a program that declares
a class (or uses an object literal) with a clear message rather than
emitting code that means something else.

### Control Flow

Blocks use braces:

```coffee
let score = 85

if score >= 90 {
    println("Grade: A")
} elif score >= 80 {
    println("Grade: B")
} else {
    println("Grade: C")
}
```

The older `end`-delimited style still parses, but braces are the documented
form and the one every example uses.

### Loops & Iteration

```coffee
# Numeric range iteration
for i in range(1, 6) {
    println(i)          # 1, 2, 3, 4, 5
}

# Array iteration
let items = [10, 20, 30]
for item in items {
    println(item)
}

# String character iteration
for ch in "hello" {
    println(ch)         # h, e, l, l, o
}

# While loop
let n = 3
while n > 0 {
    println(n)
    n -= 1
}

# Break and Continue
for i in range(10) {
    if i % 2 == 1 { continue }
    if i == 6 { break }
    println(i)          # 0, 2, 4
}
```

### Pattern Matching

Cases do not fall through: the clause that matches runs its body and nothing
else, so `break` at the end of a case is optional. A `break` in the middle of
a case skips the rest of it, and `continue` belongs to the loop around the
switch, not to the switch.

```coffee
let choice = 2

switch choice {
    case 1:
        println("First choice")
    case 2, 3:            # one clause, several values
        println("Second choice")
    default:
        println("Other choice")
}
```

The scrutinee can be any value, not just an integer — strings and floats
match too, and a case value can be any expression rather than a constant.
Every backend lowers a switch to an if/else chain for that reason, so all ten
agree on which clause runs.

### Exception Handling

```coffee
try {
    throw "Fatal operation error"
} catch (err) {
    println("Caught exception:", err)
} finally {
    println("Cleanup completed")
}
```

### Networking

Plain HTTP is a builtin, the same way `input()` is: no import, no library,
no external tool. `net_fetch(url)` performs an HTTP GET and returns the
response body as a string, `net_post(url, body)` POSTs and returns the
response, and `net_download(url, path)` writes the body to a file and
returns the byte count.

```coffee
let body = net_fetch("http://127.0.0.1:8000/hello.txt")
println(body)                     # whatever the server sent

let answer = net_post("http://127.0.0.1:8000/echo", "ping")
println(answer)                   # the server's response to the POST

let n = net_download("http://127.0.0.1:8000/hello.txt", "copy.txt")
println(n)                        # bytes written
```

`http://` only - the builtin client has no TLS, so an `https://` URL is a
clear runtime error rather than a silently empty body. A connection
failure or an unresolvable host is a runtime error with exit status 70,
like every other runtime error.

The three builtins work through `subi`, through `subc` (a net program
automatically builds through the C backend - the machine-code backend
refuses them by name, with a note saying so), and through the `python`,
`javascript` and `go` transpilers. `tests/run_tests.py` starts its own
servers on loopback and checks all of the above offline.

### String & Array Methods

#### Strings
```coffee
let s = "Hello World"
println(s.length)              # 11
println(s.upper())             # HELLO WORLD
println(s.lower())             # hello world
println(s.substring(0, 5))     # Hello
println(s.contains("World"))   # true
println(s.replace("World", "SUB")) # Hello SUB
println(s.trim())              # trims whitespace
println(s.char_at(0))          # H

let parts = "a,b,c".split(",")
println(parts[0])              # a
println(parts.join("|"))       # a|b|c
```

`s.substring(0, 5)` and `substring(s, 0, 5)` are the same call: the parser
rewrites the method spelling into the function one, so both mean the same
thing under the interpreter and all ten backends.

#### Arrays
```coffee
let list = [1, 2, 3]
list.push(4)
println(list.length)           # 4
println(list.pop())            # 4
println(list.join(" - "))      # 1 - 2 - 3
```

### Cross-Platform UI Declarations

```coffee
fn handleClick() {
    println("Button clicked!")
}

ui.window(title="SUB App", width=800, height=600) {
    ui.label(text="Welcome to SUB!", size=24)
    ui.button(text="Click Me", onclick=handleClick)
    ui.input(placeholder="Enter name", id="nameInput")
}
```

---

## Built-in Functions

| Function | Description | Example |
|---|---|---|
| `print(x)` / `show(x)` | Prints expression with newline | `print("hi")` |
| `println(a, b...)` | Prints space-separated arguments | `println("val:", 42)` |
| `input(prompt)` | Reads string input from stdin | `let s = input("Enter: ")` |
| `str(x)` / `to_string(x)` | Converts value to string | `str(123)` |
| `int(x)` | Converts value to integer | `int("42")` |
| `float(x)` | Converts value to float | `float("3.14")` |
| `type(x)` | Returns type string (`"int"`, `"string"`, etc.) | `type(42)` -> `"int"` |
| `len(x)` | Length of string or array | `len([1, 2])` |
| `range(end)` / `range(start, end)` | Generates iteration range | `range(1, 5)` |
| `abs(x)` / `sqrt(x)` | Absolute value / square root | `sqrt(16)` -> `4.0` |
| `min(a, b)` / `max(a, b)` | Minimum / Maximum of two values | `max(10, 20)` |
| `floor(x)` / `ceil(x)` / `round(x)` | Rounding operations | `floor(3.7)` -> `3` |
| `push(arr, val)` / `pop(arr)` | Array operations | `push(arr, 10)` |
| `upper(s)` / `lower(s)` / `trim(s)` | Case and whitespace | `upper("hi")` |
| `substring(s, start[, end])` | A slice; both bounds are clamped | `substring("hello", 1, 3)` -> `"el"` |
| `char_at(s, i)` | One character; `i` may count from the end | `char_at("abc", -1)` -> `"c"` |
| `contains(s, needle)` | Substring test | `contains("hello", "ell")` |
| `replace(s, old, new)` | Every occurrence | `replace("a-b", "-", "+")` |
| `split(s[, sep])` | Cut into an array; empty fields kept | `split("a,,b", ",")` |
| `join(arr[, sep])` | Join an array into a string | `join(arr, ", ")` |
| `net_fetch(url)` | HTTP GET; returns the response body | `net_fetch("http://127.0.0.1:8000/hi.txt")` |
| `net_post(url, body)` | HTTP POST; returns the response body | `net_post(url, "payload")` |
| `net_download(url, path)` | GET to a file; returns bytes written | `net_download(url, "out.txt")` |
| `read_file(path)` | Reads a binary-safe file; missing files are runtime errors | `read_file("manifest.json")` |
| `write_file(path, content)` / `append_file(path, content)` | Writes or appends bytes; returns the byte count | `write_file("x", "data")` |
| `file_exists(path)` / `is_dir(path)` | Filesystem queries | `is_dir("stdlib")` |
| `mkdir(path)` / `list_dir(path)` | Create parent directories or list sorted names | `mkdir("build/cache")` |
| `remove(path)` / `rename(from, to)` | Remove a file/empty directory or rename a path | `rename("a", "b")` |
| `env(name)` / `args()` | Read an environment value or script arguments | `args()` |
| `exit(code)` | Terminates with the supplied status | `exit(1)` |
| `exec(command)` | Runs a shell command and returns `{code, out}` | `exec("tar -tf archive.tar")` |

These system builtins are currently implemented by the interpreter. `exec`
deliberately uses the platform shell, so callers must never pass unsanitized
user input. The machine-code and generated-C backends reject these names
explicitly until their runtimes support filesystem arrays and objects; `subc`
reports the limitation instead of emitting an undefined C call.

All ten backends and the interpreter agree on these, down to the edge cases:
`substring` clamps a negative bound to 0 rather than counting from the end,
`replace` with an empty pattern changes nothing, `split` keeps empty fields
and always yields at least one, and `char_at` outside the string stops the
program with the interpreter's exit status. `tests/conformance/21_strings.sb`
is what holds them to it.

---

## Standard Library

The original portable modules are written in SUB and checked through every
backend. The package-manager modules (`json`, `semver`, and `fs`) currently
target the interpreter because they rely on dynamic objects, arrays, and the
system builtins; unsupported compiled backends refuse them explicitly.

```coffee
import "math"
import "arrays"
import "strings"
import "io"
import "path"
import "format"

heading("primes")
let primes = []
for n in range(2, 30) {
    if is_prime(n) {
        push(primes, n)
    }
}
println(primes)

let scores = [72, 91, 68, 91, 55, 83]
println(sorted_int(scores))
println(pad_left(str(max_int(scores)), 5, " "))
println(path_join(["build", "output", "bin"]))
ok("done")
```

| Module | What it has |
|---|---|
| `math` | `PI`, `E`, `TAU`, `gcd`, `lcm`, `factorial`, `fib`, `is_prime`, `ipow`, `clamp`, `sign`, `hypot`, `close_to`, `round_to`, `sign_float`, `clamp_float`, `modulo`, `cbrt` |
| `arrays` | `sum_int`/`sum_float`, `min_*`/`max_*`, `mean_float`, `index_of_int`, `sorted_int`, `unique_int`, `reverse_int`, `slice_int`, `concat_int` |
| `strings` | `repeat`, `pad_left`, `pad_right`, `center`, `eq_ignore_case`, `is_empty`, `is_blank`, `is_alpha`, `is_digit`, `is_numeric`, `snake_case`, `camel_case`, `slugify`, `escape_html`, `indent` |
| `io` | ANSI colour, `info`/`ok`/`warn`/`fail`, `heading`, `row`, `rule`, `progress`, `plain` |
| `path` | `path_join`, `dirname`, `basename`, `extension`, `stem`, `is_absolute`, `normalize` |
| `format` | `fmt`, `pad_number`, `repeat_char`, `table_row`, `table_rule` |
| `testing` | `assert`, `assert_eq`, `assert_ne`, `assert_true`, `assert_false`, `test`, `summary` |
| `encoding` | `hex_encode`, `hex_decode`, `url_encode` |
| `collections` | `set_union`, `set_intersection`, `set_difference`, `set_has`, `peek`, `peek_front` |
| `json` | `json_parse`, `json_stringify` |
| `hash` | `sha256` (interpreter and C backend runtime builtin; FIPS 180-4) |
| `semver` | `semver_parse`, `semver_compare`, `semver_satisfies` |
| `fs` | `read_lines`, `write_lines`, `copy_file`, `remove_tree`, `ensure_dir`, `walk` |

`examples/stdlib_tour.sb` exercises the core modules; `stdlib/README.md`
documents every function, and is candid about what is missing and why.

### import

An import is resolved and spliced at parse time, so what each backend compiles
is one flat program: a module's functions are ordinary functions and its `let`
is an ordinary global. A module is looked for beside the importing file first,
then in `$SUB_PATH`, then in the `stdlib/` that ships beside the executable
(or `../lib/sub/stdlib` after `make install`). The `.sb` extension is
optional, importing the same module twice splices it once, and a cycle is
reported rather than followed.

Writing your own module is just writing a `.sb` file:

```coffee
# geometry.sb
fn area_of_circle(r: float): float {
    return 3.141592653589793 * r * r
}
```

```coffee
import "geometry"
println(area_of_circle(2.0))
```

Annotate parameter and return types in a module you intend to compile: the
statically typed backends need a concrete type for each, and an explicit
annotation is never overridden by inference.

---

## Supported Transpilation Targets

| Target | Command | Output File | Verified |
|---|---|---|---|
| **Python** | `./sub file.sb python` | `file.py` | ✅ executed in CI |
| **JavaScript** | `./sub file.sb js` | `file.js` | ✅ executed in CI |
| **C** | `./sub file.sb c` | `file.c` | ✅ executed in CI |
| **C++** | `./sub file.sb cpp` | `file.cpp` | ✅ executed in CI |
| **Rust** | `./sub file.sb rust` | `file.rs` | ✅ executed in CI |
| **Go** | `./sub file.sb go` | `file.go` | ✅ executed in CI |
| **Java** | `./sub file.sb java` | `SubProgram.java` | ✅ executed in CI |
| **Ruby** | `./sub file.sb ruby` | `file.rb` | ✅ executed in CI |
| **Kotlin** | `./sub file.sb kotlin` | `file.kt` | ✅ executed in CI |
| **Swift** | `./sub file.sb swift` | `file.swift` | ✅ executed in CI |
| **TypeScript** | `./sub file.sb ts` | `file.ts` | ✅ executed in CI |
| **Assembly (x86-64)** | `./sub file.sb asm` | `file.s` | ✅ executed in CI (x86-64 Linux) |
| **CSS** | `./sub file.sb css` | `file.css` | ✅ verified stylesheet output |

"Executed in CI" means the conformance suite compiles and runs the generated
code and diffs its output against the interpreter, on every push. Twelve of the
thirteen language targets execute that way (including TypeScript and x86-64
Assembly), and CSS is verified for valid stylesheet structure, tokens, nesting,
and crash-safety across all test programs.

Java (and the `android` platform target) is the one target whose filename is
fixed rather than derived: the public class is named `SubProgram`, so the file
is written as `SubProgram.java`.

Notes on the two specialised targets:

- **Assembly** emits PIE-safe x86-64 GNU AS Intel-syntax assembly (`.s`,
  built and linked with `gcc output.s -o output -lm && ./output`). It lowers
  scoped locals/globals/shadowing, integers, IEEE-754 floats, strings,
  booleans, `null`, `if`/`elif`/`else`, `while`, `do`-`while`, `for` ranges
  and string iteration, `break`/`continue`, `switch`/`case`/`default`,
  recursion, >6 arguments, and core math/string builtins. Higher-level heap
  containers (arrays, objects, classes, FFI, and `try`/`catch`) are
  **rejected with a clear error** at transpile time.
- **CSS** turns SUB design tokens (`let`/`const` scalars and `theme`/`tokens`
  objects) into `:root` custom properties and `var(--...)` references, lowers
  style objects (including nested `:hover`/`::before`/`@media` rules) and
  `class` declarations into flat CSS3 rules, emits deduplicated UI component
  styles, and preserves `#embed css` blocks.

---

## Testing

There are two suites, and they answer different questions.

**Regression suite** - does each tool run without crashing?

```bash
python3 tests/run_tests.py
```

Validates `subi`, `subc` (native binary execution), `sub python`, `sub js`,
and `sub cpp` (compiled via `g++`).

**Native backend suite** - did `subc` really compile that without help?

```bash
python3 tests/native_backend.py
```

Compiles every conformance case with `PATH` emptied, runs the result with
`PATH` emptied, and reads the ELF header to confirm there is no dynamic
segment and no interpreter named. A green run means no compiler, assembler,
linker or `libc` was involved - which is the one thing the conformance suite
cannot tell you, since it only compares output. On hosts the backend does not
target it reports that and exits 0.

**Conformance suite** - does a program *mean the same thing* on every backend?

```bash
make                                     # build first
python3 tests/conformance.py             # every installed target
python3 tests/conformance.py python c    # just these
```

The interpreter is the reference. For each program in `tests/conformance/`,
the harness runs it under `subi`, then compiles it with `subc` through both
of its backends (`native` and `native-c`) and transpiles it to every target
whose toolchain is on `PATH`, builds and runs each result, and diffs the
output against the reference. That is what catches the class of
bug where the same source silently produces different answers depending on
how you ran it.

Targets whose toolchain is missing are reported and skipped, and a run in
which nothing actually executed is reported as a failure rather than a pass -
a missing toolchain can never look green.

Adding a case is just dropping a `.sb` file into `tests/conformance/`;
whatever the interpreter prints - and the status it exits with - becomes the
expected result. A program that ends in a runtime error is a legitimate case,
because how a program fails is part of what the language means.

> **What this cannot catch:** because the interpreter is the reference, a bug
> *in the interpreter* makes every backend agree on the wrong answer and the
> suite still passes. Interpreter behaviour has to be checked against
> independently known-correct values. Read a green run as "the
> implementations agree", not "the language is correct".

---

## Numbers, division and errors

A few behaviours are worth stating outright, because they are the ones where
languages disagree with each other and a transpiler can quietly inherit the
wrong one. SUB picks a single answer and every backend implements it.

**Integer division truncates toward zero**, and the remainder takes the sign
of the left operand - the C, Java and Go rule, not the Python and Ruby one:

```
 9 / 2   ->  4          -7 / 2   ->  -3
 7 % 3   ->  1          -7 % 3   ->  -1        7 % -3  ->  1
```

**Float remainder follows `fmod`**, which keeps the sign of the left operand:
`-7.5 % 3.0` is `-1.5`, not `1.5`.

**Dividing by zero is a runtime error**, for integers and floats alike:

```
RuntimeError: division by zero
```

and the program stops with exit status **70**. It is not an infinity, not a
NaN, not a silent zero, and not a crash. This is the interpreter's behaviour,
and the compiled and transpiled backends were brought into line with it -
before that, `7 / 0` raised SIGFPE in C, printed `Infinity` in JavaScript,
threw in Python and produced `0` in the native backend. Every backend now
routes `/` and `%` through a small generated helper, so this is also the one
place to change if a program wants IEEE infinities instead.

**An array is a value.** Binding one copies it; `push` and `pop` change the
array they are given:

```
let a = [1, 2]
let b = a
push(b, 3)
println(a)      # [1, 2]
println(b)      # [1, 2, 3]
```

Indexing out of range, and popping an empty array, are runtime errors with
exit status 70 - not a silent zero and not a language-specific exception:

```
RuntimeError: array index 5 out of bounds [0, 3)
```

**Floats print with six significant digits** (`printf`'s `%g`), trailing
zeros dropped, switching to exponent form outside `1e-4 … 1e+6`:

```
1.0 / 3.0  ->  0.333333        sqrt(16.0)  ->  4        1e20  ->  1e+20
```

Languages that print every digit needed to round-trip a double - JavaScript,
Python, Rust, Go, Java - go through a formatter that reproduces `%g`, so the
same program prints the same text everywhere.

---

## Architecture

```
source.sb
    │
    ├── Lexer         (src/core/lexer.c)
    ├── Parser        (src/core/parser_enhanced.c)
    ├── Semantic      (src/core/semantic.c)
    └── Type System   (src/core/type_system.c)
         │
         ├── subi  ─ Tree-Walk Interpreter (src/compilers/subi.c + src/core/interpreter.c)
         │         └── Direct AST evaluation & interactive REPL
         │           (values are dynamic at runtime - no inference needed)
         │
         └── Signature Inference (src/codegen/codegen_infer.c)
             │   Runs before any codegen. Annotates every function, variable
             │   and identifier with a concrete type, so the statically typed
             │   backends emit consistent signatures instead of each guessing.
             │
             ├── subc  ─ Native Compiler (src/compilers/sub_native.c)
             │         ├── src/native/  x86-64 machine code -> static ELF64
             │         │                (default on x86-64 Linux; no external tools)
             │         └── src/codegen/codegen.c  C99 + runtime -> $CC -> binary
             │                          (fallback, and the path on other hosts)
             │
             └── sub   ─ Multi-Target Transpiler (src/compilers/sub.c + src/codegen/)
                       └── Codegen modules for Python, JS, TS, C, C++, Rust,
                           Go, Java, Swift, Kotlin, Ruby, ASM, CSS
```

Inference is the reason a single fix reaches every backend: it writes types
onto the AST once, and each codegen module reads them rather than re-deriving
them. The interpreter bypasses it entirely, since it carries real values at
runtime.

---

## Contributing

Pull requests are welcome. [`docs/CONTRIBUTING.md`](docs/CONTRIBUTING.md) covers
the layout, the build, how to add a builtin or a backend, and the one rule that
governs everything: the interpreter is the specification, and every backend has
to agree with it.

The quickest way to see whether a change is sound:

```bash
make
python3 tests/run_tests.py
python3 tests/conformance.py        # every target whose toolchain is installed
```

## Security

To report a vulnerability, please use
[private vulnerability reporting](https://github.com/subhobhai943/sub-lang/security/advisories/new)
rather than a public issue. [`docs/SECURITY.md`](docs/SECURITY.md) sets out what is in
scope, what is not — running a `.sb` program is running code, and there is no
sandbox — and what the language can reach at all.

## License

Distributed under the **MIT License**. See [`LICENSE`](LICENSE) for more information.

Copyright &copy; [Subhadip Sarkar](https://github.com/subhobhai943).
