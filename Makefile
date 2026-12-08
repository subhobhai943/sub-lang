# SUB Language Compiler Makefile

CC = gcc

# gnu11 rather than c11: the sources use POSIX (strdup, strcasecmp, getpid)
# and say so with _GNU_SOURCE. glibc honours that even under -std=c11, but
# MinGW keys off __STRICT_ANSI__ instead and hides those declarations, so a
# strict-ANSI build only ever worked on Linux and macOS.
CFLAGS = -Wall -Wextra -std=gnu11 -O2 -Isrc/include -Isrc/core -Isrc/codegen -Isrc/native -I.
LDFLAGS = -lm

# Portable baseline CPU target flags. Release binaries built on modern CI
# runners (e.g. x86-64-v3 / AVX2 / AVX-512 servers or newer macOS hosts) must
# run on older user hardware without SIGILL or OS-version mismatches. Callers
# who want a host-tuned local build can override via `make ARCH_CFLAGS=...`.
UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)
CC_TARGET := $(shell $(CC) -dumpmachine 2>/dev/null)
TARGET_ARCH := $(if $(CC_TARGET),$(CC_TARGET),$(UNAME_M))
IS_DARWIN := $(if $(findstring darwin,$(CC_TARGET)),yes,$(if $(CC_TARGET),,$(if $(filter Darwin,$(UNAME_S)),yes,)))

ifeq ($(origin ARCH_CFLAGS), undefined)
    ifneq (,$(filter x86_64% amd64%,$(TARGET_ARCH)))
        ARCH_CFLAGS = -march=x86-64 -mtune=generic
        ifeq ($(IS_DARWIN),yes)
            ARCH_CFLAGS += -mmacosx-version-min=10.15
        endif
    else ifneq (,$(filter aarch64% arm64%,$(TARGET_ARCH)))
        ifeq ($(IS_DARWIN),yes)
            ARCH_CFLAGS = -mmacosx-version-min=11.0
        else
            ARCH_CFLAGS = -march=armv8-a -mtune=generic
        endif
    else ifneq (,$(filter i386% i486% i586% i686%,$(TARGET_ARCH)))
        ARCH_CFLAGS = -march=i686 -mtune=generic
    else
        ARCH_CFLAGS =
    endif
endif

# Extra flags for callers who want to add to the build rather than replace it.
# CI uses `make EXTRA_CFLAGS=-Werror` so it never has to restate the include
# paths - restating them meant adding a source directory silently broke the
# warnings job while the ordinary build kept working.
CFLAGS += $(ARCH_CFLAGS) $(EXTRA_CFLAGS)

# Optional Rust acceleration crate (`rust/sub_fast`, zero external crates).
# USE_RUST=auto (default): uses Rust when `cargo` is on PATH for native builds,
#                          otherwise falls back seamlessly to C11.
# USE_RUST=1:              require and link rust/sub_fast/target/release/libsub_fast.a.
# USE_RUST=0:              force the portable C11 fallback.
USE_RUST ?= auto
HAS_CARGO := $(shell command -v cargo 2>/dev/null)
IS_CROSS_WIN := $(if $(findstring mingw,$(CC_TARGET)),$(if $(findstring MINGW,$(UNAME_S)),,yes),)
ifeq ($(USE_RUST),1)
    RUST_ENABLED = yes
else ifeq ($(USE_RUST),auto)
    ifneq ($(HAS_CARGO),)
        ifneq ($(IS_CROSS_WIN),yes)
            RUST_ENABLED = yes
        endif
    endif
endif

# Portable baseline CPU flags for Rust staticlib (never target-cpu=native).
ifneq (,$(filter x86_64% amd64%,$(TARGET_ARCH)))
    RUST_CPU_FLAGS = -C target-cpu=x86-64
else ifneq (,$(filter aarch64% arm64%,$(TARGET_ARCH)))
    RUST_CPU_FLAGS = -C target-cpu=generic
else
    RUST_CPU_FLAGS =
endif

SUB_FAST_RUST_LIB = rust/sub_fast/target/release/libsub_fast.a
SUB_FAST_RUST_SRC = rust/sub_fast/Cargo.toml rust/sub_fast/src/lib.rs rust/sub_fast/src/map.rs rust/sub_fast/src/sha256.rs
SUB_FAST_FALLBACK_OBJ = src/core/sub_fast_fallback.o

ifeq ($(RUST_ENABLED),yes)
    SUB_FAST_LINK = $(SUB_FAST_RUST_LIB)
    RUST_SYS_LIBS =
    ifneq (,$(findstring mingw,$(CC_TARGET)))
        RUST_SYS_LIBS += -lws2_32 -luserenv -lbcrypt -lntdll
    else ifeq ($(UNAME_S),Linux)
        RUST_SYS_LIBS += -ldl
    endif
else
    SUB_FAST_LINK = $(SUB_FAST_FALLBACK_OBJ)
    RUST_SYS_LIBS =
endif

# Retargetable multi-architecture native backends (zero GCC/as/ld required):
# Linux/Android static ELF (x86-64, AArch64, ARM32, RISC-V 64/32, x86-32)
# and Windows x86-64 standalone PE32+ (.exe) emitter.
NATIVE_BACKEND_SRC = src/native/x64_emit.c src/native/x64_runtime.c src/native/x64_win_runtime.c src/native/x64_codegen.c src/native/elf64.c src/native/pe64.c src/native/elf_writer.c src/native/nir_runtime.c src/native/nir_lower.c src/native/nir_opt.c src/native/backend_a64.c src/native/backend_arm32.c src/native/backend_rv64.c src/native/backend_rv32.c src/native/backend_x86.c src/native/native_target.c

# Source files for the main compiler/transpiler (sub)
COMPILER_SRC = src/compilers/sub.c $(NATIVE_BACKEND_SRC) src/core/interpreter.c src/core/vm.c src/core/lexer.c src/core/module.c src/core/parser_enhanced.c src/core/semantic.c src/core/type_system.c src/codegen/codegen.c src/codegen/codegen_infer.c src/codegen/codegen_switch.c src/codegen/codegen_globals.c src/codegen/codegen_multilang.c src/codegen/codegen_rust.c src/codegen/codegen_cpp.c src/core/utils.c
COMPILER_OBJ = $(COMPILER_SRC:.c=.o)
COMPILER_TARGET = sub

# Source files for the native compiler (subc).
NATIVE_COMPILER_SRC = src/compilers/sub_native.c $(NATIVE_BACKEND_SRC) src/core/interpreter.c src/core/vm.c src/core/lexer.c src/core/module.c src/core/parser_enhanced.c src/core/semantic.c src/core/type_system.c src/codegen/codegen.c src/codegen/codegen_infer.c src/codegen/codegen_switch.c src/codegen/codegen_globals.c src/codegen/codegen_multilang.c src/codegen/codegen_rust.c src/codegen/codegen_cpp.c src/core/utils.c
NATIVE_COMPILER_OBJ = $(NATIVE_COMPILER_SRC:.c=.o)
NATIVE_COMPILER_TARGET = subc

# Source files for the interpreter (subi)
INTERP_SRC = src/compilers/subi.c src/core/interpreter.c src/core/vm.c src/core/lexer.c src/core/module.c src/core/parser_enhanced.c src/core/semantic.c src/core/type_system.c src/core/utils.c src/codegen/codegen.c src/codegen/codegen_infer.c src/codegen/codegen_switch.c src/codegen/codegen_globals.c src/codegen/codegen_multilang.c src/codegen/codegen_rust.c src/codegen/codegen_cpp.c
INTERP_OBJ = $(INTERP_SRC:.c=.o)
INTERP_TARGET = subi

# Platform detection. Checks the compiler target first, not `uname`, so a
# cross build (e.g. x86_64-w64-mingw32-gcc on Linux) picks up the right
# define and .exe names instead of inheriting the host's Linux settings.
ifneq (,$(findstring mingw,$(CC_TARGET)))
    CFLAGS += -DWINDOWS
    LDFLAGS += -static
    COMPILER_TARGET = sub.exe
    NATIVE_COMPILER_TARGET = subc.exe
    INTERP_TARGET = subi.exe
else ifneq (,$(findstring msvc,$(CC_TARGET)))
    CFLAGS += -DWINDOWS
    LDFLAGS += -static
    COMPILER_TARGET = sub.exe
    NATIVE_COMPILER_TARGET = subc.exe
    INTERP_TARGET = subi.exe
else ifeq ($(UNAME_S),Darwin)
    # macOS
    CFLAGS += -DMACOS
else ifeq ($(UNAME_S),Linux)
    # Linux
    CFLAGS += -DLINUX
    # The interpreter runs on a big-stack pthread. glibc >= 2.34 merged
    # libpthread into libc so this flag is a no-op there, but older glibc
    # (Debian 10, RHEL 8, ...) still needs it to resolve pthread_create.
    LDFLAGS += -pthread
else ifeq ($(UNAME_S),FreeBSD)
    # FreeBSD (DragonFly reports the same way and builds identically)
    CFLAGS += -DFREEBSD
    # The interpreter runs on a big-stack pthread; base clang's static
    # link needs the flag to pull libpthread in.
    LDFLAGS += -pthread
else
    # Unknown host fall back to the compiler target when it says Windows.
    CFLAGS += -DLINUX
endif

.PHONY: all clean compiler native_compiler interpreter rust-test install install-tools \
        install-doc install-desktop uninstall help

# Default target - build all three
all: compiler native_compiler interpreter
	@echo "Build complete! (fast kernels: $(if $(filter yes,$(RUST_ENABLED)),Rust staticlib,portable C11))"
	@echo "Compiler/Transpiler: ./$(COMPILER_TARGET)"
	@echo "Native Compiler:     ./$(NATIVE_COMPILER_TARGET)"
	@echo "Interpreter:         ./$(INTERP_TARGET)"

$(SUB_FAST_RUST_LIB): $(SUB_FAST_RUST_SRC)
	RUSTFLAGS="$(RUST_CPU_FLAGS) $(RUSTFLAGS)" cargo build --release --manifest-path rust/sub_fast/Cargo.toml

rust-test:
	cargo test --manifest-path rust/sub_fast/Cargo.toml

# Main compiler/transpiler
compiler: $(COMPILER_TARGET)

$(COMPILER_TARGET): $(COMPILER_OBJ) $(SUB_FAST_LINK)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(RUST_SYS_LIBS)

# Native compiler (now uses C backend + gcc)
native_compiler: $(NATIVE_COMPILER_TARGET)

$(NATIVE_COMPILER_TARGET): $(NATIVE_COMPILER_OBJ) $(SUB_FAST_LINK)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(RUST_SYS_LIBS)

# Interpreter
interpreter: $(INTERP_TARGET)

$(INTERP_TARGET): $(INTERP_OBJ) $(SUB_FAST_LINK)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(RUST_SYS_LIBS)

# -MMD -MP records which headers each object used, so editing a header
# rebuilds what depends on it. Without this a change to an enum in a shared
# header left already-built objects using the old numbering, and the two
# halves of the program disagreed about what the values meant.
%.o: %.c
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

DEPS = $(COMPILER_OBJ:.o=.d) $(NATIVE_COMPILER_OBJ:.o=.d) $(INTERP_OBJ:.o=.d) $(SUB_FAST_FALLBACK_OBJ:.o=.d)
-include $(DEPS)

# Clean build artifacts
clean:
	@echo "Cleaning build artifacts..."
	@rm -f $(COMPILER_OBJ) $(NATIVE_COMPILER_OBJ) $(INTERP_OBJ) $(SUB_FAST_FALLBACK_OBJ)
	@rm -f $(COMPILER_OBJ:.o=.d) $(NATIVE_COMPILER_OBJ:.o=.d) $(INTERP_OBJ:.o=.d) $(SUB_FAST_FALLBACK_OBJ:.o=.d)
	@rm -f $(COMPILER_TARGET) $(NATIVE_COMPILER_TARGET) $(INTERP_TARGET)
	@rm -f sub.exe subc.exe subi.exe
	@rm -f *.o
	@rm -rf rust/sub_fast/target
	@echo "Clean complete."

# Install. The binaries go in bin/ and the standard library in
# lib/sub/stdlib, which is the second of the two places the module resolver
# looks for it relative to the executable -- so `import "math"` works from
# anywhere after this.
#
# This is also what the .deb and the .rpm are built from
# (installer/linux/build-deb.sh, installer/linux/sub-lang.spec, both with
# PREFIX=/usr). They used to lay out their own file trees by hand, which is
# how the .deb came to install into /usr/local -- a place Debian policy
# reserves for the administrator and forbids to packages. One recipe means
# a path can no longer be right in one package and wrong in another.
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
LIBDIR ?= $(PREFIX)/lib/sub
DATADIR ?= $(PREFIX)/share
MANDIR ?= $(DATADIR)/man/man1
DOCDIR ?= $(DATADIR)/doc/sub-lang
ICONDIR ?= $(DATADIR)/icons/hicolor

# The sizes installer/assets/make-assets.py emits.
ICON_SIZES = 16 22 24 32 48 64 128 256 512

# The freedesktop files -- the desktop entry, the MIME type and the icon
# theme -- mean nothing on macOS, and installing them there would leave
# /usr/local/share/icons/hicolor on a machine that has no such thing. So
# `install` is composed rather than monolithic, and the .pkg gets the same
# recipe as the .deb minus the part that does not apply.
ifeq ($(UNAME_S),Linux)
INSTALL_PARTS = install-tools install-doc install-desktop
else
INSTALL_PARTS = install-tools install-doc
endif

install: all $(INSTALL_PARTS)
	@echo "Installed to $(DESTDIR)$(PREFIX)"

install-tools:
	@install -d "$(DESTDIR)$(BINDIR)"
	@install -m 755 sub subc subi "$(DESTDIR)$(BINDIR)/"
	@install -d "$(DESTDIR)$(LIBDIR)/stdlib"
	@install -m 644 stdlib/*.sb "$(DESTDIR)$(LIBDIR)/stdlib/"

install-doc:
	@install -d "$(DESTDIR)$(MANDIR)"
	@install -m 644 installer/man/sub.1 installer/man/subc.1 installer/man/subi.1 \
	         "$(DESTDIR)$(MANDIR)/"
	@install -d "$(DESTDIR)$(DOCDIR)"
	@install -m 644 README.md LICENSE "$(DESTDIR)$(DOCDIR)/"

# What gives a .sb file an icon in a file manager and an application to
# open it with. The same artwork goes in under two names: sub-lang for the
# application, and text-x-sub because that is the icon name a file manager
# derives from the MIME type when it draws a .sb file.
install-desktop:
	@install -d "$(DESTDIR)$(DATADIR)/applications"
	@install -m 644 installer/linux/sub-lang.desktop "$(DESTDIR)$(DATADIR)/applications/"
	@install -d "$(DESTDIR)$(DATADIR)/mime/packages"
	@install -m 644 installer/linux/sub-lang-mime.xml "$(DESTDIR)$(DATADIR)/mime/packages/"
	@for s in $(ICON_SIZES); do \
	  install -d "$(DESTDIR)$(ICONDIR)/$${s}x$${s}/apps" \
	             "$(DESTDIR)$(ICONDIR)/$${s}x$${s}/mimetypes"; \
	  install -m 644 "installer/linux/icons/sub-lang-$${s}.png" \
	                 "$(DESTDIR)$(ICONDIR)/$${s}x$${s}/apps/sub-lang.png"; \
	  install -m 644 "installer/linux/icons/sub-lang-$${s}.png" \
	                 "$(DESTDIR)$(ICONDIR)/$${s}x$${s}/mimetypes/text-x-sub.png"; \
	done

uninstall:
	@rm -f "$(DESTDIR)$(BINDIR)/sub" \
	       "$(DESTDIR)$(BINDIR)/subc" \
	       "$(DESTDIR)$(BINDIR)/subi"
	@rm -rf "$(DESTDIR)$(LIBDIR)"
	@rm -f "$(DESTDIR)$(MANDIR)/sub.1" \
	       "$(DESTDIR)$(MANDIR)/subc.1" \
	       "$(DESTDIR)$(MANDIR)/subi.1"
	@rm -rf "$(DESTDIR)$(DOCDIR)"
	@rm -f "$(DESTDIR)$(DATADIR)/applications/sub-lang.desktop"
	@rm -f "$(DESTDIR)$(DATADIR)/mime/packages/sub-lang-mime.xml"
	@for s in $(ICON_SIZES); do \
	  rm -f "$(DESTDIR)$(ICONDIR)/$${s}x$${s}/apps/sub-lang.png" \
	        "$(DESTDIR)$(ICONDIR)/$${s}x$${s}/mimetypes/text-x-sub.png"; \
	done
	@echo "Removed from $(DESTDIR)$(PREFIX)"

# Help
help:
	@echo "SUB Language Build System"
	@echo "--------------------------"
	@echo "Targets:"
	@echo "  all              - Build all three tools (default)"
	@echo "  compiler         - Build the main compiler/transpiler (sub)"
	@echo "  native_compiler  - Build the native compiler (subc)"
	@echo "  interpreter      - Build the interpreter (subi)"
	@echo "  install          - Install to PREFIX (default /usr/local)"
	@echo "  install-tools    - Install only the three programs and the stdlib"
	@echo "  install-doc      - Install only the manual pages and the licence"
	@echo "  install-desktop  - Install only the icons, .desktop and MIME files"
	@echo "  uninstall        - Remove an installation"
	@echo "  clean            - Remove build artifacts"
	@echo "  help             - Show this help message"
	@echo ""
	@echo "Usage:"
	@echo "  ./sub hello.sb python      # transpile to hello.py"
	@echo "  ./subc hello.sb hello      # compile to native binary"
	@echo "  ./subi hello.sb            # interpret directly"
