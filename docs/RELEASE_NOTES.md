# Release Notes

## v1.0.12

Major compiler, interpreter, and multi-architecture native codegen release: zero-GCC static ELF native compilation across six CPU architectures, a retargetable NIR optimizer, x86-64 register allocation and runtime optimizations, and a bytecode VM for `subi`.

### Zero-GCC native compiler for 6 CPU architectures

`subc` now compiles `.sb` programs directly to static Linux ELF executables with no C compiler, assembler, or linker across six CPU architectures via a shared Native IR (`NIR`) and static ELF32/ELF64 writer:

- `x86_64-linux` (`amd64-linux`)
- `aarch64-linux` (`arm64-linux`)
- `arm32-linux` (`arm-linux`, `armv7-linux`)
- `riscv64-linux` (`riscv-linux`)
- `riscv32-linux`
- `x86-linux` (`i386-linux`)

Cross-compile from any host OS with `subc program.sb --target <arch>-linux -o out`.

### Native compiler optimizations (1.3x–10x faster, 62%–88% smaller cross binaries)

- **Retargetable NIR optimizer**: BFS dead-function and runtime tree-shaking (shrinking AArch64 ELF binaries by 62%–88%), intra-block constant propagation and folding, algebraic simplifications, store-load forwarding, copy propagation, and dead-jump elimination.
- **Multi-architecture backends & runtime**: 8-byte word-copy `memcpy`, pointer-equality fast paths for object property access, AArch64 `MOVN` single-instruction negative immediates, and fused compare-and-branch lowering on AArch64 and RISC-V 64.
- **x86-64 register allocation & codegen**: callee-saved register allocation (`RBX`, `R12`–`R15`), global-to-local promotion, constant folding, compact immediate encodings, power-of-2 shift strength reduction, fused compare-and-branch, direct argument passing (`lea`), and pure leaf-function inlining.
- **x86-64 runtime**: page-safe 8-byte SWAR `strlen`, `rep movsb` `memcpy`, leaf fast paths for array `push` and object lookups/writes, plus fixes for a missing callee-saved register spill in `obj_new` and the loop bound check in `arr_contains`.
- **Benchmarks (x86-64 native)**: `func_calls` 80.0ms → 8.0ms (10x), `loop20m` 122.3ms → 22.3ms (5.5x), `object_ops` 75.4ms → 25.1ms (3.0x), `string_ops` 2768.5ms → 1223.4ms (2.3x), `fib` 49.9ms → 22.7ms (2.2x), `array_ops` 36.5ms → 28.1ms (1.3x).

### Bytecode VM & toolchain performance

- **`subi` bytecode VM**: computed-goto stack virtual machine with superinstructions, inline object property caches, zero-allocation call frames, string interning, and amortized O(1) string appends (automatically falling back to the tree-walking interpreter for `why` provenance, `try`/`catch`, and closures).
- **Compiler & transpiler scaling**: O(1) resolved environment lookups in the interpreter, linear-time string builders, and hash-table symbol lookups across the frontend and transpilers.

### Standard library & packaging

- Expanded standard library modules: `path`, `format`, `testing`, `encoding`, `collections`, `fs`, `hash`, `json`, and `semver`, plus new helpers in `math`, `strings`, and `io`.
- Updated Windows `.msi` (`installer/windows/sub-lang.wxs`) to ship all 13 standard library modules, updated Arch `PKGBUILD`, Alpine `APKBUILD`, RPM spec changelog, and added zero-GCC multi-architecture verification to the release workflow.

## v1.0.11

Fixes the Windows regression-test failures (the C backend and the
net checks disagreed with Windows' C type model).

### C backend on LLP64

Windows' C compiler is LLP64: `long` is 32-bit there, while Linux and
macOS are LP64 where `long` is 64-bit. The C backend used `long`
everywhere, so `subc --via-c` silently truncated 64-bit integers on
Windows — `9007199254740993` printed as `1`. The emitted C now uses
`long long` for every SUB integer (variables, parameters, return types,
runtime helpers, printf formats `%lld`), which is 64-bit on all three
platforms.

### Networking checks on Windows

`net_fetch`/`net_post` are POSIX-socket builtins; the Windows build
compiles them to the documented runtime-error stub. The test suite now
asserts the stub's behaviour on Windows (and skips, with a reason, the
loopback flow the hosted macOS runners' firewall blocks) instead of
failing checks that were never meant to run there.

## v1.0.10

FreeBSD is now a first-class release platform.

### FreeBSD

- **pkg(8) package** (`installer/bsd/build-txz.sh`): `sub-lang-<version>-amd64.pkg`,
  installed with `sudo pkg install ./sub-lang-*-amd64.pkg`. Native manifest
  with file digests, tools in `/usr/local/bin`, stdlib in
  `/usr/local/lib/sub/stdlib` where `import` looks for it, and `man` pages.
- The release workflow builds it on a real FreeBSD 14 VM (`vmactions`), with
  base clang (`gmake CC=cc`), and verifies the package layout after packing.
  Cross-building from Linux would ship the wrong libc/ELF flavour, so the
  build happens inside FreeBSD itself.
- `subc` on FreeBSD compiles through the C backend (`subc --via-c`); the
  direct machine-code emitter is x86-64 Linux ELF only. `subi` and `sub`
  work everywhere.
- The universal `installer/install.sh` now detects FreeBSD and pulls the
  `sub-freebsd-x86_64` archive from the latest release.

## v1.0.9

Installers. Every supported platform now has a package that installs the
toolchain properly instead of an archive to unpack by hand, and each one is
built, inspected and installed by CI on every push rather than for the first
time when a tag is pushed.

### Windows

The `.msi` carries the project's own artwork: the dragon on the welcome and
finish pages, the logo in the banner across every other page. The licence
page, the directory chooser and the feature tree are included.

`.sb` files get an icon. The association pointed at `subi.exe` for its icon,
and MinGW links the executables with no resource section, so there was no
icon inside to find and Explorer drew the blank generic document. The
installer now ships `sub-lang.ico` and points the association at that.

### Linux Packages & Formats

- **`.deb`** for Debian, Ubuntu, Mint and derivatives, on x86-64 and arm64.
- **`.rpm`** for Fedora, RHEL, CentOS Stream, openSUSE and derivatives, on x86-64
  and aarch64, with the matching `.src.rpm`.
- **Arch Linux PKGBUILD** (`installer/arch/PKGBUILD`) -- build with `makepkg -si`.
- **Alpine Linux APKBUILD** (`installer/alpine/APKBUILD`) -- build with `abuild -r`.
- **AppImage** (`installer/appimage/build-appimage.sh`) -- standalone universal Linux binary.
- **Universal Shell Installer** (`installer/install.sh`):
  ```bash
  curl -fsSL https://raw.githubusercontent.com/subhobhai943/sub-lang/main/installer/install.sh | sh
  ```

All Linux packages install `sub`, `subc` and `subi`, the standard library, `man` pages for
all three tools, and desktop entry and MIME types with logos so `.sb` files show the
SUB icon in file managers and offer the interpreter to open them.

**The `.deb` was installing into `/usr/local`**, which Debian policy reserves
for the local administrator and forbids to packages. It installs into `/usr`
now, with stripped binaries and clean lintian validation.

### macOS

A `.pkg` installer, with the welcome page, licence agreement and summary that
`productbuild` gives you, over the project's artwork. It installs into
`/usr/local`, which is on the default `PATH`. It declares itself Apple
Silicon only, so an Intel Mac refuses it with an explanation rather than
installing three programs that cannot run.
### One recipe for the file layout

`make install` is now what every Unix package is built from -- the `.deb`,
the `.rpm` and the `.pkg` all stage through it -- rather than each one laying
out its own tree. That is what let the `.deb` end up in a different place
from everything else without anyone noticing. It also installs the manual
pages, the icons, the desktop entry and the MIME type, and it leaves the
freedesktop files out on macOS, where they mean nothing.

New targets: `make install-tools`, `install-doc` and `install-desktop` for
the three parts separately, and `PREFIX`, `BINDIR`, `LIBDIR`, `DATADIR`,
`MANDIR`, `DOCDIR` and `ICONDIR` to place them.

### Packaging is tested now

A reusable workflow builds the `.deb` and the `.rpm` on both architectures on
every push. It runs `lintian` at error *and* warning level, then installs the
`.deb` for real, runs a program that imports from the standard library from
outside the source tree, transpiles and compiles it, checks the manual pages
and icons arrived, removes the package and checks nothing was left behind.
The macOS job installs the `.pkg` with `installer -pkg` and does the same.

Everything the installers draw is generated from the logo in the README by
`installer/assets/make-assets.py`, so the artwork cannot drift, and the MSI
job now fails if a bitmap is the wrong size for the dialog WixUI draws it in.

### Also

- The MIT licence text shipped in every release said **`AUTHORDRS`**. Fixed
  in `LICENSE` and in the copy the Windows installer shows.
- `sub`, `subc` and `subi` are clean under AddressSanitizer and
  UndefinedBehaviorSanitizer across the whole conformance suite and every
  example.

## v1.0.8

The stable release of the v1.0.8 line. Most of the work since the betas is
in making one SUB program mean the same thing however you run it.

### `subc` compiles to machine code itself

On x86-64 Linux `subc` no longer needs a C compiler. It encodes x86-64
instructions, emits its own runtime and writes a static ELF64 executable, in
one process - no assembler, no linker, no libc. `examples/fibonacci.sb`
becomes a 3.6 KB static binary instead of a 16 KB dynamically linked one, and
compiles in about a millisecond rather than a hundred.

Programs using something the machine-code backend does not implement yet
(objects, classes, `input()`, string slicing, `try`/`catch`, `switch`,
`do`/`while`) still build through the C backend, and `subc` names the
construct that forced the fallback. `--native` refuses to fall back;
`--via-c` forces the old path.

### Arrays work everywhere

Literals, indexing, indexed assignment, `len`, `push`/`append`, `pop` and
`for x in a` now behave the same in all eleven executed backends. Before
this, arrays were broken in every one of them, each differently - C printed
the array's address, C++ declared `vector<string>` for a list of integers,
and Kotlin and Swift emitted nothing at all for an array literal.

### One answer per question

Several operations had a different answer per backend and now have one:

- **Division by zero** is a runtime error with exit status 70, for integers
  and floats alike. It used to raise SIGFPE in C, print `Infinity` in
  JavaScript, throw in Python and return 0 in the native backend.
- **Integer division** truncates toward zero and **float remainder** follows
  `fmod`, everywhere.
- **Floats print with six significant digits** (`printf`'s `%g`). Python,
  JavaScript, Ruby, Rust, Go and Java were printing every digit needed to
  round-trip a double.
- **Array indices** count from the end when negative, and going out of range
  is an error rather than a silent `null`.
- `break` and `continue` were silently dropped by six backends, turning a
  loop that terminates into one that does not.

### Fixed

- The interpreter segfaulted on `let b = a` followed by `push(b, x)` - two
  bindings shared one array and both freed it.
- The Windows build had never worked. `<windows.h>`, included for a single
  console call, declares a `TokenType` that collides with SUB's.
- `subc` refused every absolute path on Windows, because it built a shell
  command string and rejected the colon in a drive letter. It spawns the
  compiler directly now, so paths with spaces work too.
- Java declared SUB's 64-bit integers as `int`, and `for x in <collection>`
  had no case at all - the loop silently ran ten times over nothing.

### Verified

Fourteen conformance programs run under the interpreter and through eleven
implementations - the machine-code backend, the C backend, Python,
JavaScript, Ruby, C, C++, Rust, Go, Java and Kotlin - with the output and
exit status of each compared against the interpreter, on every push. Swift
joined that list in this release. Windows, macOS, and Linux on x86-64 and
arm64 all build clean.

### Components

- **sub**: transpiler (SUB to Python, JavaScript, C, C++, Rust, Go, Java,
  Kotlin, Swift, Ruby and more)
- **subc**: native compiler (machine code directly on x86-64 Linux, via a C
  compiler elsewhere)
- **subi**: tree-walk interpreter and REPL

### Supported Platforms

- Linux x86_64
- Linux arm64 (aarch64)
- macOS arm64 (Apple Silicon)
- Windows x86_64 (MSI installer)

---

## v1.0.8-alpha

### Changes
- **Windows installer**: Switched from a plain `.zip` archive to a proper `.msi` installer built with WiX Toolset v4.
  The installer registers all three tools system-wide and adds them to the system `PATH` automatically.
- **Linux packages**: Added native `.deb` package format for Debian, Ubuntu, and derivatives (x86_64 / arm64).
- Generic `.tar.gz` archives are still provided for all platforms as before.

### Components
- **sub**: Transpiler (SUB → Python, JavaScript, C, Go, Rust, and more)
- **subc**: Native compiler (SUB → machine binary via C backend)
- **subi**: Tree-walk interpreter (direct execution)

### Supported Platforms
- Linux x86_64
- Linux arm64 (aarch64)
- macOS arm64 (Apple Silicon)
- Windows x86_64 (MSI installer)

---

## v1.0.8-beta

### Changes
- **Removed macOS x86_64 (Intel) builds** — GitHub Actions no longer provides free Intel macOS runners. Only Apple Silicon (arm64) builds are shipped going forward.

### Components
- **sub**: Transpiler (SUB → Python, JavaScript, C, Go, Rust, and more)
- **subc**: Native compiler (SUB → machine binary via C backend)
- **subi**: Tree-walk interpreter (direct execution)

### Supported Platforms
- Linux x86_64
- Linux arm64 (aarch64)
- macOS arm64 (Apple Silicon)
- Windows x86_64 (MinGW)
