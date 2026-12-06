#!/usr/bin/env python3
"""
End-to-end verification suite for:
  1. Zero-dependency Windows x86-64 native compiler (--target x86_64-windows / win64)
     - Validates PE32+ headers, sections, ASLR (.reloc), DEP (NX_COMPAT), and
       kernel32.dll Import Directory (.idata).
     - Loads and ACTUALLY EXECUTES emitted .exe binaries on Linux x86-64 via a
       C PE32+ loader with ASLR relocation, W^X mprotect, and __attribute__((ms_abi))
       kernel32.dll shims, comparing stdout & exit status byte-for-byte against subi
       across all 26 conformance tests + file I/O, args, env, and exit() tests!
  2. Zero-NDK Android native static ELF targets:
     - aarch64-android (arm64-v8a)
     - arm32-android (armeabi-v7a)
     - x86_64-android (amd64-android)
     - x86-android (i386-android)
     Verifies Android 15+ 16 KB PT_LOAD alignment (p_align == 0x4000),
     non-executable PT_GNU_STACK (PF_R|PF_W), zero PT_INTERP, and actually executes
     x86_64-android binaries natively and aarch64-android binaries under our AArch64 CPU emulator.
"""

import glob
import os
import platform
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SUBC = os.path.join(ROOT, "subc")
SUBI = os.path.join(ROOT, "subi")

# Minimal PE32+ loader + kernel32.dll ms_abi shim runner for real execution testing on Linux x86-64
PE_RUNNER_C = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_cmdline[4096];

static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

#define MSABI __attribute__((ms_abi))

static MSABI void shim_ExitProcess(uint32_t code) {
    _exit((int)code);
}

static MSABI void *shim_GetStdHandle(int32_t which) {
    if (which == -11) return (void *)(intptr_t)(1 + 1000);
    if (which == -12) return (void *)(intptr_t)(2 + 1000);
    if (which == -10) return (void *)(intptr_t)(0 + 1000);
    return (void *)(intptr_t)-1;
}

static int handle_to_fd(void *h) {
    intptr_t v = (intptr_t)h;
    if (v == -1) return -1;
    return (int)(v - 1000);
}

static MSABI int32_t shim_WriteFile(void *h, const void *buf, uint32_t len,
                                    uint32_t *written, void *ov) {
    (void)ov;
    int fd = handle_to_fd(h);
    ssize_t n = write(fd, buf, len);
    if (n < 0) return 0;
    if (written) *written = (uint32_t)n;
    return 1;
}

static MSABI int32_t shim_ReadFile(void *h, void *buf, uint32_t len,
                                   uint32_t *rd, void *ov) {
    (void)ov;
    int fd = handle_to_fd(h);
    ssize_t n = read(fd, buf, len);
    if (n < 0) return 0;
    if (rd) *rd = (uint32_t)n;
    return 1;
}

static MSABI void *shim_VirtualAlloc(void *addr, size_t sz, uint32_t type, uint32_t prot) {
    (void)addr; (void)type; (void)prot;
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? NULL : p;
}

static MSABI void *shim_CreateFileA(const char *path, uint32_t access, uint32_t share,
                                    void *sa, uint32_t disp, uint32_t attr, void *tmpl) {
    (void)share; (void)sa; (void)attr; (void)tmpl;
    int flags = 0;
    if ((access & 0x80000000u) && (access & 0x40000000u)) flags = O_RDWR;
    else if (access & 0x00000004u) flags = O_WRONLY | O_APPEND;
    else if (access & 0x40000000u) flags = O_WRONLY;
    else flags = O_RDONLY;

    if (disp == 2) flags |= O_CREAT | O_TRUNC;      /* CREATE_ALWAYS */
    else if (disp == 4) flags |= O_CREAT;           /* OPEN_ALWAYS */
    else if (disp == 1) flags |= O_CREAT | O_EXCL;  /* CREATE_NEW */

    int fd = open(path, flags, 0666);
    if (fd < 0) return (void *)(intptr_t)-1;
    return (void *)(intptr_t)(fd + 1000);
}

static MSABI int32_t shim_CloseHandle(void *h) {
    int fd = handle_to_fd(h);
    if (fd <= 2) return 1;
    return close(fd) == 0 ? 1 : 0;
}

static MSABI int32_t shim_GetFileSizeEx(void *h, int64_t *out_sz) {
    struct stat st;
    if (fstat(handle_to_fd(h), &st) != 0) return 0;
    if (out_sz) *out_sz = (int64_t)st.st_size;
    return 1;
}

static MSABI uint32_t shim_GetFileAttributesA(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0xFFFFFFFFu;
    if (S_ISDIR(st.st_mode)) return 0x10u; /* FILE_ATTRIBUTE_DIRECTORY */
    return 0x80u; /* FILE_ATTRIBUTE_NORMAL */
}

static MSABI int32_t shim_CreateDirectoryA(const char *path, void *sa) {
    (void)sa;
    return mkdir(path, 0755) == 0 ? 1 : 0;
}

static MSABI int32_t shim_DeleteFileA(const char *path) {
    if (unlink(path) == 0) return 1;
    if (rmdir(path) == 0) return 1;
    return 0;
}

static MSABI int32_t shim_MoveFileExA(const char *a, const char *b, uint32_t flags) {
    (void)flags;
    return rename(a, b) == 0 ? 1 : 0;
}

static MSABI const char *shim_GetCommandLineA(void) {
    return g_cmdline;
}

static MSABI uint32_t shim_GetEnvironmentVariableA(const char *name, char *buf, uint32_t sz) {
    const char *val = getenv(name);
    if (!val) return 0;
    size_t n = strlen(val);
    if (n + 1 > sz) return (uint32_t)(n + 1);
    memcpy(buf, val, n + 1);
    return (uint32_t)n;
}

static MSABI int32_t shim_SetConsoleOutputCP(uint32_t cp) {
    (void)cp;
    return 1;
}

static void *resolve_kernel32(const char *name) {
    if (!strcmp(name, "ExitProcess"))             return (void *)shim_ExitProcess;
    if (!strcmp(name, "GetStdHandle"))            return (void *)shim_GetStdHandle;
    if (!strcmp(name, "WriteFile"))               return (void *)shim_WriteFile;
    if (!strcmp(name, "ReadFile"))                return (void *)shim_ReadFile;
    if (!strcmp(name, "VirtualAlloc"))            return (void *)shim_VirtualAlloc;
    if (!strcmp(name, "CreateFileA"))             return (void *)shim_CreateFileA;
    if (!strcmp(name, "CloseHandle"))             return (void *)shim_CloseHandle;
    if (!strcmp(name, "GetFileSizeEx"))           return (void *)shim_GetFileSizeEx;
    if (!strcmp(name, "GetFileAttributesA"))      return (void *)shim_GetFileAttributesA;
    if (!strcmp(name, "CreateDirectoryA"))        return (void *)shim_CreateDirectoryA;
    if (!strcmp(name, "DeleteFileA"))             return (void *)shim_DeleteFileA;
    if (!strcmp(name, "MoveFileExA"))             return (void *)shim_MoveFileExA;
    if (!strcmp(name, "GetCommandLineA"))         return (void *)shim_GetCommandLineA;
    if (!strcmp(name, "GetEnvironmentVariableA")) return (void *)shim_GetEnvironmentVariableA;
    if (!strcmp(name, "SetConsoleOutputCP"))      return (void *)shim_SetConsoleOutputCP;
    fprintf(stderr, "pe_runner: unresolved kernel32 import '%s'\n", name);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: pe_runner <prog.exe> [args...]\n"); return 2; }
    const char *exe_path = argv[1];

    /* Build Win32 command line: "prog.exe arg1 arg2 ..." */
    size_t pos = 0;
    pos += (size_t)snprintf(g_cmdline + pos, sizeof(g_cmdline) - pos, "\"%s\"", exe_path);
    for (int i = 2; i < argc && pos + 4 < sizeof(g_cmdline); i++) {
        int has_sp = (strchr(argv[i], ' ') != NULL);
        pos += (size_t)snprintf(g_cmdline + pos, sizeof(g_cmdline) - pos,
                                has_sp ? " \"%s\"" : " %s", argv[i]);
    }

    FILE *f = fopen(exe_path, "rb");
    if (!f) { perror("fopen"); return 2; }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *file = malloc((size_t)fsz);
    if (!file || fread(file, 1, (size_t)fsz, f) != (size_t)fsz) return 2;
    fclose(f);

    if (fsz < 0x100 || file[0] != 'M' || file[1] != 'Z') {
        fprintf(stderr, "pe_runner: missing MZ signature\n"); return 2;
    }
    uint32_t pe_off = rd32(file + 0x3C);
    if (memcmp(file + pe_off, "PE\0\0", 4) != 0) {
        fprintf(stderr, "pe_runner: missing PE signature\n"); return 2;
    }
    const uint8_t *coff = file + pe_off + 4;
    uint16_t machine = rd16(coff + 0);
    uint16_t nsec    = rd16(coff + 2);
    uint16_t opt_sz  = rd16(coff + 16);
    if (machine != 0x8664) { fprintf(stderr, "pe_runner: bad machine 0x%x\n", machine); return 2; }

    const uint8_t *opt = coff + 20;
    if (rd16(opt + 0) != 0x020B) { fprintf(stderr, "pe_runner: not PE32+\n"); return 2; }
    uint32_t entry_rva   = rd32(opt + 16);
    uint64_t image_base  = rd64(opt + 24);
    uint32_t img_size    = rd32(opt + 56);
    uint32_t hdr_size    = rd32(opt + 60);
    uint32_t imp_rva     = rd32(opt + 112 + 1 * 8);
    uint32_t reloc_rva   = rd32(opt + 112 + 5 * 8);
    uint32_t reloc_size  = rd32(opt + 112 + 5 * 8 + 4);

    /* Map at an ASLR-randomized address different from preferred image_base */
    uint8_t *base = mmap(NULL, img_size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) { perror("mmap"); return 2; }
    memcpy(base, file, hdr_size);

    const uint8_t *secs = opt + opt_sz;
    uint32_t text_rva = 0, text_vsize = 0;
    for (uint16_t i = 0; i < nsec; i++) {
        const uint8_t *s = secs + i * 40;
        uint32_t vsize = rd32(s + 8);
        uint32_t rva   = rd32(s + 12);
        uint32_t rsize = rd32(s + 16);
        uint32_t rptr  = rd32(s + 20);
        uint32_t chars = rd32(s + 36);
        if (rsize > 0 && rptr + rsize <= (uint32_t)fsz) {
            memcpy(base + rva, file + rptr, rsize);
        }
        if (chars & 0x20000000u) { text_rva = rva; text_vsize = vsize; }
    }

    /* Apply ASLR base relocations (.reloc) */
    int64_t delta = (int64_t)((uintptr_t)base - (uintptr_t)image_base);
    if (reloc_rva && reloc_size) {
        uint32_t off = 0;
        while (off + 8 <= reloc_size) {
            uint32_t page_rva = rd32(base + reloc_rva + off);
            uint32_t blk_sz   = rd32(base + reloc_rva + off + 4);
            if (blk_sz < 8) break;
            uint32_t count = (blk_sz - 8) / 2;
            for (uint32_t i = 0; i < count; i++) {
                uint16_t ent = rd16(base + reloc_rva + off + 8 + i * 2);
                uint16_t typ = ent >> 12;
                uint16_t roff = ent & 0x0FFFu;
                if (typ == 10) { /* IMAGE_REL_BASED_DIR64 */
                    uint8_t *loc = base + page_rva + roff;
                    uint64_t val = rd64(loc) + (uint64_t)delta;
                    memcpy(loc, &val, 8);
                } else if (typ != 0) {
                    fprintf(stderr, "pe_runner: unsupported reloc type %u\n", typ);
                    return 2;
                }
            }
            off += blk_sz;
        }
    }

    /* Resolve Import Address Table (.idata) */
    if (imp_rva) {
        const uint8_t *desc = base + imp_rva;
        while (rd32(desc + 12) != 0) {
            uint32_t ilt_rva  = rd32(desc + 0);
            uint32_t name_rva = rd32(desc + 12);
            uint32_t iat_rva  = rd32(desc + 16);
            const char *dll = (const char *)(base + name_rva);
            if (strcasecmp(dll, "kernel32.dll") != 0) {
                fprintf(stderr, "pe_runner: unexpected DLL import '%s'\n", dll);
                return 2;
            }
            uint32_t idx = 0;
            while (1) {
                uint64_t thunk = rd64(base + ilt_rva + idx * 8);
                if (!thunk) break;
                const char *fn = (const char *)(base + (uint32_t)thunk + 2);
                void *sym = resolve_kernel32(fn);
                if (!sym) return 2;
                uint64_t addr = (uint64_t)(uintptr_t)sym;
                memcpy(base + iat_rva + idx * 8, &addr, 8);
                idx++;
            }
            desc += 20;
        }
    }

    /* Enforce W^X: .text becomes R|X, all other sections remain R|W (non-exec DEP) */
    uint32_t text_pages = (text_vsize + 4095u) & ~4095u;
    if (mprotect(base + text_rva, text_pages, PROT_READ | PROT_EXEC) != 0) {
        perror("mprotect"); return 2;
    }

    typedef MSABI void (*PeEntry)(void);
    PeEntry entry = (PeEntry)(base + entry_rva);
    entry();
    return 0;
}
'''


def fail(msg):
    print(f"FAIL: {msg}", file=sys.stderr)
    sys.exit(1)


def check_pe32plus_structure(path):
    data = open(path, "rb").read()
    assert data[:2] == b"MZ", f"{path}: bad DOS header"
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    assert data[pe_off:pe_off + 4] == b"PE\x00\x00", f"{path}: bad PE sig"

    machine, nsec, _, _, _, opt_sz, chars = struct.unpack_from("<HHIIIHH", data, pe_off + 4)
    assert machine == 0x8664, f"{path}: expected AMD64 (0x8664), got 0x{machine:x}"
    assert nsec == 4, f"{path}: expected 4 sections, got {nsec}"
    assert chars & 0x0022 == 0x0022, f"{path}: expected EXECUTABLE|LARGE_ADDRESS_AWARE"

    opt = pe_off + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    assert magic == 0x020B, f"{path}: expected PE32+ (0x020B), got 0x{magic:x}"
    subsystem, dll_chars = struct.unpack_from("<HH", data, opt + 68)
    assert subsystem == 3, f"{path}: expected CUI subsystem (3), got {subsystem}"
    assert dll_chars & 0x0040, f"{path}: missing DYNAMIC_BASE (ASLR)"
    assert dll_chars & 0x0100, f"{path}: missing NX_COMPAT (DEP)"

    # Verify section names and contiguous 4KB virtual layout
    sec_off = opt + opt_sz
    names = []
    prev_end = 0x1000
    for i in range(nsec):
        s = data[sec_off + i * 40 : sec_off + (i + 1) * 40]
        nm = s[:8].rstrip(b"\x00").decode("ascii")
        vsize, rva, rsize, rptr = struct.unpack_from("<IIII", s, 8)
        assert rva == prev_end, f"{path}: section {nm} RVA 0x{rva:x} != expected 0x{prev_end:x}"
        prev_end = rva + ((vsize + 0xFFF) & ~0xFFF)
        names.append(nm)
    assert names == [".text", ".idata", ".bss", ".reloc"], f"{path}: unexpected sections {names}"

    # Verify kernel32.dll string in .idata
    assert b"kernel32.dll\x00" in data, f"{path}: kernel32.dll import missing"


def check_android_elf(path, expect_class, expect_machine):
    data = open(path, "rb").read()
    assert data[:4] == b"\x7fELF", f"{path}: bad ELF magic"
    e_class = data[4]
    assert e_class == expect_class, f"{path}: expected class {expect_class}, got {e_class}"

    if e_class == 2:
        e_type, e_mach = struct.unpack_from("<HH", data, 16)
        e_phoff = struct.unpack_from("<Q", data, 32)[0]
        e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
        phdrs = []
        for i in range(e_phnum):
            off = e_phoff + i * e_phentsize
            p_type, p_flags, p_off, p_vaddr, _, p_filesz, p_memsz, p_align = \
                struct.unpack_from("<IIQQQQQQ", data, off)
            phdrs.append((p_type, p_flags, p_off, p_vaddr, p_filesz, p_memsz, p_align))
    else:
        e_type, e_mach = struct.unpack_from("<HH", data, 16)
        e_phoff = struct.unpack_from("<I", data, 28)[0]
        e_phentsize, e_phnum = struct.unpack_from("<HH", data, 42)
        phdrs = []
        for i in range(e_phnum):
            off = e_phoff + i * e_phentsize
            p_type, p_off, p_vaddr, _, p_filesz, p_memsz, p_flags, p_align = \
                struct.unpack_from("<IIIIIIII", data, off)
            phdrs.append((p_type, p_flags, p_off, p_vaddr, p_filesz, p_memsz, p_align))

    assert e_type == 2, f"{path}: expected ET_EXEC (2), got {e_type}"
    assert e_mach == expect_machine, f"{path}: expected machine {expect_machine}, got {e_mach}"

    # Android compliance checks:
    # 1. Zero PT_INTERP (static, no Bionic dynamic loader dependency)
    # 2. Every PT_LOAD has p_align == 0x4000 (16 KB Android 15+ page-size alignment)
    # 3. PT_GNU_STACK present with PF_R|PF_W (non-executable stack for SELinux)
    pt_loads = [p for p in phdrs if p[0] == 1]
    pt_interps = [p for p in phdrs if p[0] == 3]
    pt_stacks = [p for p in phdrs if p[0] == 0x6474E551]
    assert len(pt_interps) == 0, f"{path}: must not contain PT_INTERP"
    assert len(pt_loads) == 2, f"{path}: expected 2 PT_LOAD segments, got {len(pt_loads)}"
    for p in pt_loads:
        assert p[6] == 0x4000, f"{path}: PT_LOAD p_align=0x{p[6]:x}, expected 0x4000 (16KB)"
        assert (p[3] % 0x4000) == 0, f"{path}: PT_LOAD vaddr 0x{p[3]:x} not 16KB aligned"
    assert len(pt_stacks) == 1, f"{path}: missing PT_GNU_STACK"
    assert pt_stacks[0][1] == 6, f"{path}: PT_GNU_STACK flags={pt_stacks[0][1]}, expected 6 (PF_R|PF_W)"


def main():
    tmp = tempfile.mkdtemp(prefix="sub_win_android_test_")
    try:
        # 1. Build the Linux x86-64 PE32+ ms_abi execution harness
        runner_src = os.path.join(tmp, "pe_runner.c")
        runner_bin = os.path.join(tmp, "pe_runner")
        with open(runner_src, "w") as f:
            f.write(PE_RUNNER_C)
        r = subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror", runner_src, "-o", runner_bin],
                           capture_output=True, text=True)
        if r.returncode != 0:
            fail(f"Failed to compile pe_runner:\n{r.stderr}")

        # 2. Test ALL 26 conformance programs compiled to x86_64-windows PE32+ (.exe)
        #    and ACTUALLY EXECUTED under ASLR + W^X + ms_abi kernel32 shims!
        conf_files = sorted(glob.glob(os.path.join(ROOT, "tests", "conformance", "*.sb")))
        assert len(conf_files) >= 26, f"Expected >=26 conformance tests, found {len(conf_files)}"
        print(f"=== Windows x86-64 PE32+ Zero-Dependency Native Compiler ({len(conf_files)} conformance suites) ===")
        no_cc_env = {"PATH": "/nonexistent"}
        for sb in conf_files:
            name = os.path.basename(sb)
            exe = os.path.join(tmp, name.replace(".sb", ".exe"))
            c = subprocess.run([SUBC, sb, "--target", "x86_64-windows", "-o", exe],
                               capture_output=True, text=True, env=no_cc_env)
            if c.returncode != 0:
                fail(f"x86_64-windows compile failed on {name}:\n{c.stdout}\n{c.stderr}")
            check_pe32plus_structure(exe)

            # Run reference via subi
            ref = subprocess.run([SUBI, sb], capture_output=True, text=True, timeout=15)
            # Run emitted Windows .exe natively under pe_runner (with ASLR relocation + W^X)
            got = subprocess.run([runner_bin, exe], capture_output=True, text=True, timeout=15)
            if got.returncode != ref.returncode or got.stdout != ref.stdout:
                fail(
                    f"Windows PE32+ output mismatch on {name}:\n"
                    f"  want rc={ref.returncode}, got rc={got.returncode}\n"
                    f"  want stdout={ref.stdout!r}\n"
                    f"  got  stdout={got.stdout!r}\n"
                    f"  got  stderr={got.stderr!r}"
                )
        print(f"  PASS: All {len(conf_files)}/{len(conf_files)} conformance programs compiled & executed cleanly as Windows PE32+ .exe under ASLR+W^X!")

        # 3. Test Windows-specific runtime builtins: args(), env(), file I/O, bytes I/O, mkdir, file_exists, is_dir, rename, remove, exit()
        win_sys_sb = os.path.join(tmp, "win_sys_test.sb")
        win_sys_exe = os.path.join(tmp, "win_sys_test.exe")
        work_dir = os.path.join(tmp, "win_io_work")
        with open(win_sys_sb, "w") as f:
            f.write(f'''
let a = args()
println(len(a))
println(a[0])
println(a[1])
println(env("SUB_WIN_TEST_VAR"))
mkdir("{work_dir}")
println(is_dir("{work_dir}"))
let p1 = "{work_dir}/hello.txt"
let p2 = "{work_dir}/renamed.txt"
write_file(p1, "hello ")
append_file(p1, "win64")
println(file_exists(p1))
println(read_file(p1))
rename(p1, p2)
println(file_exists(p1))
println(read_file(p2))
let bp = "{work_dir}/bin.dat"
write_bytes(bp, [65, 66, 67, 255])
let rb = read_bytes(bp)
println(len(rb))
println(rb[0])
println(rb[3])
remove(p2)
remove(bp)
println(file_exists(p2))
exit(42)
''')
        c = subprocess.run([SUBC, win_sys_sb, "--target", "win64", "-o", win_sys_exe],
                           capture_output=True, text=True)
        if c.returncode != 0:
            fail(f"win_sys_test compile failed:\n{c.stdout}\n{c.stderr}")
        check_pe32plus_structure(win_sys_exe)
        env = os.environ.copy()
        env["SUB_WIN_TEST_VAR"] = "zero_mingw_magic"
        got = subprocess.run([runner_bin, win_sys_exe, "alpha", "hello world"],
                             capture_output=True, text=True, env=env, timeout=15)
        want_sys_out = "2\nalpha\nhello world\nzero_mingw_magic\ntrue\ntrue\nhello win64\nfalse\nhello win64\n4\n65\n255\nfalse\n"
        if got.returncode != 42 or got.stdout != want_sys_out:
            fail(f"win_sys_test mismatch: rc={got.returncode} (want 42)\nwant={want_sys_out!r}\ngot ={got.stdout!r}\nerr ={got.stderr!r}")
        print("  PASS: Windows PE32+ args(), env(), file/binary I/O, mkdir/rename/remove, and exit(42) verified!")

        # 4. Test default .exe auto-suffix when --target x86_64-windows is used without -o
        auto_sb = os.path.join(tmp, "auto_win.sb")
        with open(auto_sb, "w") as f:
            f.write('println("auto exe ok")\n')
        c = subprocess.run([SUBC, auto_sb, "--target", "x86_64-windows"],
                           cwd=tmp, capture_output=True, text=True)
        if c.returncode != 0:
            fail(f"auto .exe suffix compile failed:\n{c.stdout}\n{c.stderr}")
        auto_exe = os.path.join(tmp, "auto_win.exe")
        if not os.path.exists(auto_exe):
            fail("Expected auto_win.exe to be created automatically")
        got = subprocess.run([runner_bin, auto_exe], capture_output=True, text=True, timeout=10)
        if got.returncode != 0 or got.stdout != "auto exe ok\n":
            fail(f"auto_win.exe run failed: rc={got.returncode}, out={got.stdout!r}")
        print("  PASS: Auto .exe suffix for `--target x86_64-windows` verified!")

        # 5. Test Android static ELF targets (zero NDK/GCC)
        print("\n=== Android Zero-NDK Static ELF Targets (16KB PT_LOAD + NX PT_GNU_STACK) ===")
        android_prog = os.path.join(tmp, "android_demo.sb")
        with open(android_prog, "w") as f:
            f.write('''
function fib(n) {
    if (n <= 1) {
        return n
    }
    return fib(n - 1) + fib(n - 2)
}
println("Android SUB")
println(fib(10))
let sum = 0
let i = 1
while (i <= 10) {
    sum = sum + i
    i = i + 1
}
println(sum)
''')
        android_want = "Android SUB\n55\n55\n"

        sys.path.insert(0, os.path.join(ROOT, "tests"))
        import test_native_all_arches as emu

        android_targets = [
            ("aarch64-android", "aarch64-linux", 2, 183),
            ("arm32-android",   "arm32-linux",   1, 40),
            ("x86_64-android",  "x86_64-linux",  2, 62),
            ("x86-android",     "x86-linux",     1, 3),
        ]
        for tgt, emu_key, e_class, e_mach in android_targets:
            out_bin = os.path.join(tmp, f"prog_{tgt}")
            c = subprocess.run([SUBC, android_prog, "--target", tgt, "-o", out_bin],
                               capture_output=True, text=True, env=no_cc_env)
            if c.returncode != 0:
                fail(f"{tgt} compile failed (PATH=/nonexistent):\n{c.stdout}\n{c.stderr}")
            check_android_elf(out_bin, e_class, e_mach)

            if tgt == "x86_64-android" and platform.machine() == "x86_64":
                r = subprocess.run([out_bin], capture_output=True, text=True, timeout=10)
                if r.returncode != 0 or r.stdout != android_want:
                    fail(f"x86_64-android execution mismatch: rc={r.returncode}, out={r.stdout!r}")
                print(f"  PASS: {tgt:16s} -> 16KB ELF64 + NX stack + EXECUTED NATIVELY (zero NDK/GCC)")
            else:
                rc_emu, out_emu, err_emu = emu.execute_binary(out_bin, emu_key)
                out_str = out_emu.decode("utf-8", errors="replace") if isinstance(out_emu, bytes) else out_emu
                if rc_emu != 0 or out_str != android_want:
                    fail(f"{tgt} emulator mismatch: rc={rc_emu}, out={out_str!r}, err={err_emu!r}")
                print(f"  PASS: {tgt:16s} -> 16KB ELF{32 if e_class == 1 else 64} + NX stack + EXECUTED ON EMULATOR (zero NDK/GCC)")

        print("\nALL WINDOWS PE32+ AND ANDROID ELF TESTS PASSED!")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
