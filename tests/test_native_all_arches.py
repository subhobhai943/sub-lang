#!/usr/bin/env python3
"""
Cross-architecture verification suite for SUB's zero-GCC native compiler (`subc`).

Compiles a broad test suite across ALL 6 supported CPU architectures with
PATH=/nonexistent (proving zero external C compiler / assembler / linker usage),
validates the emitted static ELF64 / ELF32 headers and program headers, and
executes EVERY binary (natively on x86-64, and via spec-accurate Python
user-space ISA emulators for AArch64, ARM32/ARMv7+VFPv3, RISC-V 64, RISC-V 32,
and x86-32+SSE2) comparing stdout and exit code byte-for-byte against `subi`.
"""

import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SUBC = os.path.join(ROOT, "subc")
SUBI = os.path.join(ROOT, "subi")

# ---------------------------------------------------------------------------
# Helpers: signed / unsigned bit math & IEEE-754 float64
# ---------------------------------------------------------------------------

def u64(x): return x & 0xFFFFFFFFFFFFFFFF
def s64(x):
    x &= 0xFFFFFFFFFFFFFFFF
    return x - 0x10000000000000000 if (x & 0x8000000000000000) else x

def u32(x): return x & 0xFFFFFFFF
def s32(x):
    x &= 0xFFFFFFFF
    return x - 0x100000000 if (x & 0x80000000) else x

def sext(val, bits):
    sign = 1 << (bits - 1)
    mask = (1 << bits) - 1
    val &= mask
    return val - (1 << bits) if (val & sign) else val

def bits_to_f64(b): return struct.unpack("<d", struct.pack("<Q", u64(b)))[0]
def f64_to_bits(d): return struct.unpack("<Q", struct.pack("<d", float(d)))[0]

def trunc_div(a, b):
    # C/ISA signed truncating division toward zero
    if b == 0:
        return -1
    q = abs(a) // abs(b)
    return -q if ((a < 0) ^ (b < 0)) else q

def trunc_rem(a, b):
    if b == 0:
        return a
    return a - trunc_div(a, b) * b

# ---------------------------------------------------------------------------
# Sparse byte-addressable Memory for ELF user-space emulation
# ---------------------------------------------------------------------------

class Memory:
    PAGE = 4096

    def __init__(self):
        self.pages = {}

    def _page(self, paddr):
        p = self.pages.get(paddr)
        if p is None:
            p = bytearray(self.PAGE)
            self.pages[paddr] = p
        return p

    def write_bytes(self, addr, data):
        n = len(data)
        i = 0
        while i < n:
            cur = addr + i
            paddr = cur & ~(self.PAGE - 1)
            off = cur & (self.PAGE - 1)
            chunk = min(n - i, self.PAGE - off)
            p = self._page(paddr)
            p[off:off + chunk] = data[i:i + chunk]
            i += chunk

    def read_bytes(self, addr, n):
        out = bytearray(n)
        i = 0
        while i < n:
            cur = addr + i
            paddr = cur & ~(self.PAGE - 1)
            off = cur & (self.PAGE - 1)
            chunk = min(n - i, self.PAGE - off)
            p = self.pages.get(paddr)
            if p is not None:
                out[i:i + chunk] = p[off:off + chunk]
            i += chunk
        return bytes(out)

    def r8(self, a):
        p = self.pages.get(a & ~(self.PAGE - 1))
        return p[a & (self.PAGE - 1)] if p is not None else 0

    def w8(self, a, v):
        self._page(a & ~(self.PAGE - 1))[a & (self.PAGE - 1)] = v & 0xFF

    def r16(self, a): return struct.unpack("<H", self.read_bytes(a, 2))[0]
    def r32(self, a): return struct.unpack("<I", self.read_bytes(a, 4))[0]
    def r64(self, a): return struct.unpack("<Q", self.read_bytes(a, 8))[0]
    def w16(self, a, v): self.write_bytes(a, struct.pack("<H", v & 0xFFFF))
    def w32(self, a, v): self.write_bytes(a, struct.pack("<I", v & 0xFFFFFFFF))
    def w64(self, a, v): self.write_bytes(a, struct.pack("<Q", v & 0xFFFFFFFFFFFFFFFF))


# ---------------------------------------------------------------------------
# Strict ELF64 / ELF32 validator & loader
# ---------------------------------------------------------------------------

EXPECTED_ELF = {
    "x86_64-linux":  (2, 62,  0),        # ELFCLASS64, EM_X86_64
    "aarch64-linux": (2, 183, 0),        # ELFCLASS64, EM_AARCH64
    "riscv64-linux": (2, 243, 0x0004),   # ELFCLASS64, EM_RISCV, EF_RISCV_FLOAT_ABI_DOUBLE
    "arm32-linux":   (1, 40,  0x05000400),  # ELFCLASS32, EM_ARM, EABI5 + hard-float
    "riscv32-linux": (1, 243, 0x0004),   # ELFCLASS32, EM_RISCV, EF_RISCV_FLOAT_ABI_DOUBLE
    "x86-linux":     (1, 3,   0),        # ELFCLASS32, EM_386
}

def load_and_validate_elf(path, target):
    with open(path, "rb") as f:
        data = f.read()

    if len(data) < 52 or data[:4] != b"\x7fELF":
        raise AssertionError(f"{path}: invalid ELF magic")

    exp_class, exp_machine, exp_flags = EXPECTED_ELF[target]
    ei_class = data[4]
    ei_data = data[5]
    if ei_class != exp_class:
        raise AssertionError(f"{path}: EI_CLASS={ei_class}, expected {exp_class}")
    if ei_data != 1:
        raise AssertionError(f"{path}: EI_DATA={ei_data}, expected little-endian (1)")

    mem = Memory()
    has_rx_entry = False

    if ei_class == 2:
        e_type, e_machine, e_ver, e_entry, e_phoff, e_shoff, e_flags, \
            e_ehsize, e_phentsize, e_phnum = struct.unpack_from("<HHIQQQIHHH", data, 16)
        if e_type != 2:
            raise AssertionError(f"{path}: e_type={e_type}, expected ET_EXEC (2)")
        if e_machine != exp_machine:
            raise AssertionError(f"{path}: e_machine={e_machine}, expected {exp_machine}")
        if exp_flags and (e_flags & exp_flags) != exp_flags:
            raise AssertionError(f"{path}: e_flags=0x{e_flags:x}, expected 0x{exp_flags:x}")
        for i in range(e_phnum):
            off = e_phoff + i * e_phentsize
            p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = \
                struct.unpack_from("<IIQQQQQQ", data, off)
            if p_type in (2, 3):  # PT_DYNAMIC, PT_INTERP
                raise AssertionError(f"{path}: dynamic segment p_type={p_type} found in static ELF")
            if p_type == 1:  # PT_LOAD
                if p_filesz > 0:
                    mem.write_bytes(p_vaddr, data[p_offset:p_offset + p_filesz])
                if (p_flags & 1) and p_vaddr <= e_entry < p_vaddr + p_memsz:
                    has_rx_entry = True
    else:
        e_type, e_machine, e_ver, e_entry, e_phoff, e_shoff, e_flags, \
            e_ehsize, e_phentsize, e_phnum = struct.unpack_from("<HHIIIIIHHH", data, 16)
        if e_type != 2:
            raise AssertionError(f"{path}: e_type={e_type}, expected ET_EXEC (2)")
        if e_machine != exp_machine:
            raise AssertionError(f"{path}: e_machine={e_machine}, expected {exp_machine}")
        if exp_flags and (e_flags & exp_flags) != exp_flags:
            raise AssertionError(f"{path}: e_flags=0x{e_flags:x}, expected 0x{exp_flags:x}")
        for i in range(e_phnum):
            off = e_phoff + i * e_phentsize
            p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = \
                struct.unpack_from("<IIIIIIII", data, off)
            if p_type in (2, 3):
                raise AssertionError(f"{path}: dynamic segment p_type={p_type} found in static ELF")
            if p_type == 1:
                if p_filesz > 0:
                    mem.write_bytes(p_vaddr, data[p_offset:p_offset + p_filesz])
                if (p_flags & 1) and p_vaddr <= e_entry < p_vaddr + p_memsz:
                    has_rx_entry = True

    if not has_rx_entry:
        raise AssertionError(f"{path}: entry 0x{e_entry:x} not inside executable PT_LOAD")

    return mem, e_entry


# ---------------------------------------------------------------------------
# Linux syscall handler shared across emulators
# ---------------------------------------------------------------------------

def handle_linux_syscall(mem, stdout_buf, stderr_buf, nr, a0, a1, a2, a3, abi):
    # abi: "generic" (aarch64/riscv64/riscv32), "arm32", "i386"
    if abi == "generic":
        SYS_WRITE, SYS_EXIT, SYS_EXIT_GROUP = 64, 93, 94
    elif abi == "arm32":
        SYS_WRITE, SYS_EXIT, SYS_EXIT_GROUP = 4, 1, 248
    elif abi == "i386":
        SYS_WRITE, SYS_EXIT, SYS_EXIT_GROUP = 4, 1, 252
    else:
        raise RuntimeError(f"unknown syscall ABI {abi}")

    if nr == SYS_WRITE:
        fd = s32(a0)
        buf = a1
        cnt = a2
        data = mem.read_bytes(buf, cnt)
        if fd == 1:
            stdout_buf.extend(data)
        elif fd == 2:
            stderr_buf.extend(data)
        return cnt, None
    if nr in (SYS_EXIT, SYS_EXIT_GROUP):
        return 0, (a0 & 0xFF)
    raise RuntimeError(f"unsupported syscall nr={nr} (abi={abi})")


# ---------------------------------------------------------------------------
# 1. AArch64 (ARM64) ISA Emulator (ARMv8-A)
# ---------------------------------------------------------------------------

def run_aarch64(mem, entry, max_steps=5_000_000):
    x = [0] * 32  # x[31] = SP
    d = [0] * 32  # 64-bit FP regs as raw u64
    x[31] = 0x7FFF0000
    pc = entry
    N = Z = C = V = 0
    out, err = bytearray(), bytearray()

    def rreg(r, is_sp=False):
        if r == 31:
            return x[31] if is_sp else 0
        return x[r]

    def wreg(r, v, is_sp=False):
        if r == 31:
            if is_sp:
                x[31] = u64(v)
        else:
            x[r] = u64(v)

    def cond_holds(cond):
        c = cond & 0xE
        if c == 0x0: res = (Z == 1)
        elif c == 0x2: res = (C == 1)
        elif c == 0x4: res = (N == 1)
        elif c == 0x6: res = (V == 1)
        elif c == 0x8: res = (C == 1 and Z == 0)
        elif c == 0xA: res = (N == V)
        elif c == 0xC: res = (Z == 0 and N == V)
        else: res = True
        return (not res) if (cond & 1) else res

    for _ in range(max_steps):
        ins = mem.r32(pc)
        npc = pc + 4

        # SVC #imm
        if (ins & 0xFFE0001F) == 0xD4000001:
            ret, code = handle_linux_syscall(mem, out, err, x[8], x[0], x[1], x[2], x[3], "generic")
            if code is not None:
                return code, bytes(out), bytes(err)
            x[0] = u64(ret)
            pc = npc
            continue

        # B / BL
        if (ins & 0x7C000000) == 0x14000000:
            imm26 = sext(ins & 0x03FFFFFF, 26) << 2
            if ins & 0x80000000:  # BL
                x[30] = npc
            pc = u64(pc + imm26)
            continue

        # CBZ / CBNZ (64-bit)
        if (ins & 0x7E000000) == 0x34000000:
            sf = (ins >> 31) & 1
            op = (ins >> 24) & 1
            imm19 = sext((ins >> 5) & 0x7FFFF, 19) << 2
            rt = ins & 31
            v = rreg(rt) if sf else u32(rreg(rt))
            if (v != 0) if op else (v == 0):
                npc = u64(pc + imm19)
            pc = npc
            continue

        # B.cond
        if (ins & 0xFF000010) == 0x54000000:
            imm19 = sext((ins >> 5) & 0x7FFFF, 19) << 2
            if cond_holds(ins & 0xF):
                npc = u64(pc + imm19)
            pc = npc
            continue

        # RET / BR / BLR
        if (ins & 0xFFFFFC1F) == 0xD65F0000:  # RET
            rn = (ins >> 5) & 31
            pc = rreg(rn)
            continue
        if (ins & 0xFFFFFC1F) == 0xD61F0000:  # BR
            pc = rreg((ins >> 5) & 31)
            continue
        if (ins & 0xFFFFFC1F) == 0xD63F0000:  # BLR
            x[30] = npc
            pc = rreg((ins >> 5) & 31)
            continue

        # MOVN / MOVZ / MOVK (64-bit & 32-bit)
        if (ins & 0x1F800000) == 0x12800000:
            sf = (ins >> 31) & 1
            opc = (ins >> 29) & 3
            hw = (ins >> 21) & 3
            imm16 = (ins >> 5) & 0xFFFF
            rd = ins & 31
            shift = hw * 16
            if opc == 0:  # MOVN
                val = ~(imm16 << shift)
            elif opc == 2:  # MOVZ
                val = imm16 << shift
            elif opc == 3:  # MOVK
                cur = rreg(rd)
                val = (cur & ~(0xFFFF << shift)) | (imm16 << shift)
            else:
                raise RuntimeError(f"A64 bad MOV wide 0x{ins:08x} @ 0x{pc:x}")
            wreg(rd, val if sf else u32(val))
            pc = npc
            continue

        # ADD / ADDS / SUB / SUBS immediate
        if (ins & 0x1F000000) == 0x11000000:
            sf = (ins >> 31) & 1
            sub = (ins >> 30) & 1
            S = (ins >> 29) & 1
            sh = (ins >> 22) & 1
            imm12 = ((ins >> 10) & 0xFFF) << (12 if sh else 0)
            rn = (ins >> 5) & 31
            rd = ins & 31
            a = rreg(rn, is_sp=True)
            if not sf:
                a = u32(a)
            b = imm12
            if sub:
                full = a + (u64(~b) if sf else u32(~b)) + 1
                res = u64(full) if sf else u32(full)
                if S:
                    bits = 64 if sf else 32
                    N = (res >> (bits - 1)) & 1
                    Z = 1 if res == 0 else 0
                    C = 1 if (full >> bits) else 0
                    sa, sb, sr = (a >> (bits - 1)) & 1, (b >> (bits - 1)) & 1, N
                    V = 1 if (sa != sb and sr != sa) else 0
            else:
                full = a + b
                res = u64(full) if sf else u32(full)
                if S:
                    bits = 64 if sf else 32
                    N = (res >> (bits - 1)) & 1
                    Z = 1 if res == 0 else 0
                    C = 1 if (full >> bits) else 0
                    sa, sb, sr = (a >> (bits - 1)) & 1, (b >> (bits - 1)) & 1, N
                    V = 1 if (sa == sb and sr != sa) else 0
            wreg(rd, res, is_sp=(not S))
            pc = npc
            continue

        # ADD / ADDS / SUB / SUBS shifted register
        if (ins & 0x1F200000) == 0x0B000000:
            sf = (ins >> 31) & 1
            sub = (ins >> 30) & 1
            S = (ins >> 29) & 1
            shift_t = (ins >> 22) & 3
            rm = (ins >> 16) & 31
            imm6 = (ins >> 10) & 0x3F
            rn = (ins >> 5) & 31
            rd = ins & 31
            a = rreg(rn)
            b = rreg(rm)
            if not sf:
                a, b = u32(a), u32(b)
            if shift_t == 0: b = (b << imm6)
            elif shift_t == 1: b = (b >> imm6)
            elif shift_t == 2: b = (s64(b) >> imm6) if sf else (s32(b) >> imm6)
            b = u64(b) if sf else u32(b)
            bits = 64 if sf else 32
            if sub:
                full = a + (u64(~b) if sf else u32(~b)) + 1
                res = u64(full) if sf else u32(full)
                if S:
                    N = (res >> (bits - 1)) & 1
                    Z = 1 if res == 0 else 0
                    C = 1 if (full >> bits) else 0
                    sa, sb, sr = (a >> (bits - 1)) & 1, (b >> (bits - 1)) & 1, N
                    V = 1 if (sa != sb and sr != sa) else 0
            else:
                full = a + b
                res = u64(full) if sf else u32(full)
                if S:
                    N = (res >> (bits - 1)) & 1
                    Z = 1 if res == 0 else 0
                    C = 1 if (full >> bits) else 0
                    sa, sb, sr = (a >> (bits - 1)) & 1, (b >> (bits - 1)) & 1, N
                    V = 1 if (sa == sb and sr != sa) else 0
            wreg(rd, res)
            pc = npc
            continue

        # Logical shifted register (AND/ORR/EOR/ANDS + N bit -> BIC/ORN/EON/MVN)
        if (ins & 0x1F000000) == 0x0A000000:
            sf = (ins >> 31) & 1
            opc = (ins >> 29) & 3
            shift_t = (ins >> 22) & 3
            inv = (ins >> 21) & 1
            rm = (ins >> 16) & 31
            imm6 = (ins >> 10) & 0x3F
            rn = (ins >> 5) & 31
            rd = ins & 31
            a = rreg(rn)
            b = rreg(rm)
            if not sf:
                a, b = u32(a), u32(b)
            if shift_t == 0: b = b << imm6
            elif shift_t == 1: b = b >> imm6
            elif shift_t == 2: b = (s64(b) >> imm6) if sf else (s32(b) >> imm6)
            elif shift_t == 3:
                bits = 64 if sf else 32
                b = ((b >> imm6) | (b << (bits - imm6))) if imm6 else b
            b = u64(b) if sf else u32(b)
            if inv:
                b = u64(~b) if sf else u32(~b)
            if opc == 0: res = a & b
            elif opc == 1: res = a | b
            elif opc == 2: res = a ^ b
            else:
                res = a & b
                bits = 64 if sf else 32
                N = (res >> (bits - 1)) & 1
                Z = 1 if res == 0 else 0
                C = V = 0
            wreg(rd, u64(res) if sf else u32(res))
            pc = npc
            continue

        # CSINC / CSSEL / CSINV / CSNEG (includes CSET)
        if (ins & 0x1FE00000) == 0x1A800000:
            sf = (ins >> 31) & 1
            op = (ins >> 30) & 1
            rm = (ins >> 16) & 31
            cond = (ins >> 12) & 0xF
            op2 = (ins >> 10) & 3
            rn = (ins >> 5) & 31
            rd = ins & 31
            if cond_holds(cond):
                res = rreg(rn)
            else:
                v = rreg(rm)
                if op == 0 and op2 == 0: res = v
                elif op == 0 and op2 == 1: res = v + 1
                elif op == 1 and op2 == 0: res = ~v
                else: res = -v
            wreg(rd, u64(res) if sf else u32(res))
            pc = npc
            continue

        # Data-processing (2 source): UDIV / SDIV / LSLV / LSRV / ASRV / RORV
        if (ins & 0x5FE00000) == 0x1AC00000:
            sf = (ins >> 31) & 1
            rm = (ins >> 16) & 31
            opcode = (ins >> 10) & 0x3F
            rn = (ins >> 5) & 31
            rd = ins & 31
            a, b = rreg(rn), rreg(rm)
            if not sf:
                a, b = u32(a), u32(b)
            bits = 64 if sf else 32
            if opcode == 2:  # UDIV
                res = (a // b) if b != 0 else 0
            elif opcode == 3:  # SDIV
                sa = s64(a) if sf else s32(a)
                sb = s64(b) if sf else s32(b)
                if sb == 0: res = 0
                elif sa == -(1 << (bits - 1)) and sb == -1: res = sa
                else: res = trunc_div(sa, sb)
            elif opcode == 8:  # LSLV
                res = a << (b & (bits - 1))
            elif opcode == 9:  # LSRV
                res = a >> (b & (bits - 1))
            elif opcode == 10:  # ASRV
                sa = s64(a) if sf else s32(a)
                res = sa >> (b & (bits - 1))
            elif opcode == 11:  # RORV
                sh = b & (bits - 1)
                res = ((a >> sh) | (a << (bits - sh))) if sh else a
            else:
                raise RuntimeError(f"A64 bad 2-src op {opcode} @ 0x{pc:x}")
            wreg(rd, u64(res) if sf else u32(res))
            pc = npc
            continue

        # Data-processing (3 source): MADD / MSUB (includes MUL)
        if (ins & 0x7FE00000) == 0x1B000000:
            sf = (ins >> 31) & 1
            rm = (ins >> 16) & 31
            o0 = (ins >> 15) & 1
            ra = (ins >> 10) & 31
            rn = (ins >> 5) & 31
            rd = ins & 31
            a, b, c = rreg(rn), rreg(rm), rreg(ra)
            res = (c - a * b) if o0 else (c + a * b)
            wreg(rd, u64(res) if sf else u32(res))
            pc = npc
            continue

        # LDP / STP (64-bit)
        if (ins & 0x3A000000) == 0x28000000:
            opc = (ins >> 30) & 3
            Vbit = (ins >> 26) & 1
            idx_mode = (ins >> 23) & 3  # 1=post, 2=signed-off, 3=pre
            L = (ins >> 22) & 1
            imm7 = sext((ins >> 15) & 0x7F, 7)
            rt2 = (ins >> 10) & 31
            rn = (ins >> 5) & 31
            rt = ins & 31
            scale = 3 if opc == 2 else 2
            off = imm7 << scale
            base = rreg(rn, is_sp=True)
            addr = base if idx_mode == 1 else u64(base + off)
            if Vbit:
                raise RuntimeError(f"A64 FP LDP/STP not expected @ 0x{pc:x}")
            if L:
                if scale == 3:
                    wreg(rt, mem.r64(addr))
                    wreg(rt2, mem.r64(addr + 8))
                else:
                    wreg(rt, mem.r32(addr))
                    wreg(rt2, mem.r32(addr + 4))
            else:
                if scale == 3:
                    mem.w64(addr, rreg(rt))
                    mem.w64(addr + 8, rreg(rt2))
                else:
                    mem.w32(addr, rreg(rt))
                    mem.w32(addr + 4, rreg(rt2))
            if idx_mode in (1, 3):
                wreg(rn, u64(base + off), is_sp=True)
            pc = npc
            continue

        # LDR / STR unsigned offset (64/32/16/8-bit GP & FP)
        if (ins & 0x3B000000) == 0x39000000:
            size = (ins >> 30) & 3
            Vbit = (ins >> 26) & 1
            opc = (ins >> 22) & 3
            imm12 = (ins >> 10) & 0xFFF
            rn = (ins >> 5) & 31
            rt = ins & 31
            addr = u64(rreg(rn, is_sp=True) + (imm12 << size))
            if Vbit:
                if opc == 1 and size == 3: d[rt] = mem.r64(addr)
                elif opc == 0 and size == 3: mem.w64(addr, d[rt])
                else: raise RuntimeError(f"A64 FP LDR/STR 0x{ins:08x}")
            else:
                if opc == 0:  # STR
                    if size == 3: mem.w64(addr, rreg(rt))
                    elif size == 2: mem.w32(addr, rreg(rt))
                    elif size == 1: mem.w16(addr, rreg(rt))
                    else: mem.w8(addr, rreg(rt))
                elif opc == 1:  # LDR (zero-extend)
                    if size == 3: wreg(rt, mem.r64(addr))
                    elif size == 2: wreg(rt, mem.r32(addr))
                    elif size == 1: wreg(rt, mem.r16(addr))
                    else: wreg(rt, mem.r8(addr))
                elif opc == 2:  # LDRS 64-bit
                    if size == 0: wreg(rt, sext(mem.r8(addr), 8))
                    elif size == 1: wreg(rt, sext(mem.r16(addr), 16))
                    elif size == 2: wreg(rt, sext(mem.r32(addr), 32))
                else:
                    raise RuntimeError(f"A64 LDR/STR opc={opc} @ 0x{pc:x}")
            pc = npc
            continue

        # LDUR / STUR unscaled signed imm9
        if (ins & 0x3B200C00) == 0x38000000:
            size = (ins >> 30) & 3
            Vbit = (ins >> 26) & 1
            opc = (ins >> 22) & 3
            imm9 = sext((ins >> 12) & 0x1FF, 9)
            rn = (ins >> 5) & 31
            rt = ins & 31
            addr = u64(rreg(rn, is_sp=True) + imm9)
            if Vbit:
                raise RuntimeError(f"A64 FP LDUR/STUR 0x{ins:08x}")
            if opc == 0:
                if size == 3: mem.w64(addr, rreg(rt))
                elif size == 2: mem.w32(addr, rreg(rt))
                elif size == 1: mem.w16(addr, rreg(rt))
                else: mem.w8(addr, rreg(rt))
            elif opc == 1:
                if size == 3: wreg(rt, mem.r64(addr))
                elif size == 2: wreg(rt, mem.r32(addr))
                elif size == 1: wreg(rt, mem.r16(addr))
                else: wreg(rt, mem.r8(addr))
            elif opc == 2:
                if size == 0: wreg(rt, sext(mem.r8(addr), 8))
                elif size == 1: wreg(rt, sext(mem.r16(addr), 16))
                elif size == 2: wreg(rt, sext(mem.r32(addr), 32))
            pc = npc
            continue

        # FP <-> GP: FMOV, SCVTF, FCVTZS (64-bit double <-> 64-bit GP)
        if (ins & 0xFFFFFC00) == 0x9E670000:  # FMOV Dd, Xn
            d[ins & 31] = rreg((ins >> 5) & 31)
            pc = npc
            continue
        if (ins & 0xFFFFFC00) == 0x9E660000:  # FMOV Xd, Dn
            wreg(ins & 31, d[(ins >> 5) & 31])
            pc = npc
            continue
        if (ins & 0xFFFFFC00) == 0x9E620000:  # SCVTF Dd, Xn
            d[ins & 31] = f64_to_bits(float(s64(rreg((ins >> 5) & 31))))
            pc = npc
            continue
        if (ins & 0xFFFFFC00) == 0x9E780000:  # FCVTZS Xd, Dn
            fv = bits_to_f64(d[(ins >> 5) & 31])
            if math.isnan(fv): iv = 0
            elif fv >= float(0x7FFFFFFFFFFFFFFF): iv = 0x7FFFFFFFFFFFFFFF
            elif fv <= float(-0x8000000000000000): iv = -0x8000000000000000
            else: iv = int(fv)
            wreg(ins & 31, iv)
            pc = npc
            continue

        # FP 2-source (double): FADD/FSUB/FMUL/FDIV
        if (ins & 0xFFE00C00) == 0x1E600800:
            rm = (ins >> 16) & 31
            opc = (ins >> 12) & 0xF
            rn = (ins >> 5) & 31
            rd = ins & 31
            a, b = bits_to_f64(d[rn]), bits_to_f64(d[rm])
            if opc == 0: r = a * b
            elif opc == 1: r = (a / b) if b != 0.0 else (math.copysign(math.inf, a * b) if a != 0.0 else math.nan)
            elif opc == 2: r = a + b
            elif opc == 3: r = a - b
            else: raise RuntimeError(f"A64 FP2 opc={opc} @ 0x{pc:x}")
            d[rd] = f64_to_bits(r)
            pc = npc
            continue

        # FP 1-source (double): FNEG / FSQRT / FABS
        if (ins & 0xFFE07C00) == 0x1E604000:
            opc = (ins >> 15) & 0x3F
            rn = (ins >> 5) & 31
            rd = ins & 31
            if opc == 1: d[rd] = d[rn] & 0x7FFFFFFFFFFFFFFF  # FABS
            elif opc == 2: d[rd] = d[rn] ^ 0x8000000000000000  # FNEG
            elif opc == 3:
                fv = bits_to_f64(d[rn])
                d[rd] = f64_to_bits(math.sqrt(fv) if fv >= 0.0 else math.nan)
            else: raise RuntimeError(f"A64 FP1 opc={opc} @ 0x{pc:x}")
            pc = npc
            continue

        # FCMP Dn, Dm
        if (ins & 0xFFE0FC1F) == 0x1E602000:
            rm = (ins >> 16) & 31
            rn = (ins >> 5) & 31
            a, b = bits_to_f64(d[rn]), bits_to_f64(d[rm])
            if math.isnan(a) or math.isnan(b):
                N, Z, C, V = 0, 0, 1, 1
            elif a == b:
                N, Z, C, V = 0, 1, 1, 0
            elif a < b:
                N, Z, C, V = 1, 0, 0, 0
            else:
                N, Z, C, V = 0, 0, 1, 0
            pc = npc
            continue

        raise RuntimeError(f"A64 unimplemented instruction 0x{ins:08x} @ 0x{pc:x}")

    raise RuntimeError("A64 step limit exceeded")


# ---------------------------------------------------------------------------
# 2. RISC-V 64 / 32 (RV64IMAFD & RV32IMAFD) ISA Emulator
# ---------------------------------------------------------------------------

def run_riscv(mem, entry, xlen=64, max_steps=5_000_000):
    mask = (1 << xlen) - 1
    ux = (lambda v: v & mask)
    sx = s64 if xlen == 64 else s32
    x = [0] * 32
    f = [0] * 32  # 64-bit IEEE-754 double registers
    x[2] = 0x7FFF0000  # SP
    pc = entry
    out, err = bytearray(), bytearray()

    for _ in range(max_steps):
        ins = mem.r32(pc)
        npc = ux(pc + 4)
        op = ins & 0x7F
        rd = (ins >> 7) & 31
        f3 = (ins >> 12) & 7
        rs1 = (ins >> 15) & 31
        rs2 = (ins >> 20) & 31
        f7 = (ins >> 25) & 0x7F

        if op == 0x37:  # LUI
            res = sext(ins & 0xFFFFF000, 32)
            if rd: x[rd] = ux(res)
        elif op == 0x17:  # AUIPC
            res = pc + sext(ins & 0xFFFFF000, 32)
            if rd: x[rd] = ux(res)
        elif op == 0x6F:  # JAL
            imm = (((ins >> 31) & 1) << 20) | (((ins >> 12) & 0xFF) << 12) | \
                  (((ins >> 20) & 1) << 11) | (((ins >> 21) & 0x3FF) << 1)
            imm = sext(imm, 21)
            if rd: x[rd] = npc
            npc = ux(pc + imm)
        elif op == 0x67:  # JALR
            imm = sext((ins >> 20) & 0xFFF, 12)
            target = ux((x[rs1] + imm) & ~1)
            if rd: x[rd] = npc
            npc = target
        elif op == 0x63:  # BRANCH
            imm = (((ins >> 31) & 1) << 12) | (((ins >> 7) & 1) << 11) | \
                  (((ins >> 25) & 0x3F) << 5) | (((ins >> 8) & 0xF) << 1)
            imm = sext(imm, 13)
            a, b = x[rs1], x[rs2]
            sa, sb = sx(a), sx(b)
            take = (a == b) if f3 == 0 else (a != b) if f3 == 1 else \
                   (sa < sb) if f3 == 4 else (sa >= sb) if f3 == 5 else \
                   (a < b) if f3 == 6 else (a >= b) if f3 == 7 else False
            if take:
                npc = ux(pc + imm)
        elif op == 0x03:  # LOAD
            addr = ux(x[rs1] + sext((ins >> 20) & 0xFFF, 12))
            if f3 == 0: val = sext(mem.r8(addr), 8)
            elif f3 == 1: val = sext(mem.r16(addr), 16)
            elif f3 == 2: val = sext(mem.r32(addr), 32)
            elif f3 == 3 and xlen == 64: val = mem.r64(addr)
            elif f3 == 4: val = mem.r8(addr)
            elif f3 == 5: val = mem.r16(addr)
            elif f3 == 6 and xlen == 64: val = mem.r32(addr)
            else: raise RuntimeError(f"RV{xlen} bad LOAD f3={f3} @ 0x{pc:x}")
            if rd: x[rd] = ux(val)
        elif op == 0x23:  # STORE
            imm = sext((((ins >> 25) & 0x7F) << 5) | ((ins >> 7) & 0x1F), 12)
            addr = ux(x[rs1] + imm)
            if f3 == 0: mem.w8(addr, x[rs2])
            elif f3 == 1: mem.w16(addr, x[rs2])
            elif f3 == 2: mem.w32(addr, x[rs2])
            elif f3 == 3 and xlen == 64: mem.w64(addr, x[rs2])
            else: raise RuntimeError(f"RV{xlen} bad STORE f3={f3} @ 0x{pc:x}")
        elif op == 0x13:  # OP-IMM
            imm = sext((ins >> 20) & 0xFFF, 12)
            sh = (ins >> 20) & (0x3F if xlen == 64 else 0x1F)
            a = x[rs1]
            if f3 == 0: res = a + imm
            elif f3 == 2: res = 1 if sx(a) < imm else 0
            elif f3 == 3: res = 1 if a < ux(imm) else 0
            elif f3 == 4: res = a ^ ux(imm)
            elif f3 == 6: res = a | ux(imm)
            elif f3 == 7: res = a & ux(imm)
            elif f3 == 1: res = a << sh
            elif f3 == 5: res = (sx(a) >> sh) if (ins & 0x40000000) else (a >> sh)
            if rd: x[rd] = ux(res)
        elif op == 0x1B and xlen == 64:  # OP-IMM-32
            imm = sext((ins >> 20) & 0xFFF, 12)
            sh = (ins >> 20) & 0x1F
            a = u32(x[rs1])
            if f3 == 0: res = sext(a + imm, 32)
            elif f3 == 1: res = sext(a << sh, 32)
            elif f3 == 5: res = sext((s32(a) >> sh) if (ins & 0x40000000) else (a >> sh), 32)
            else: raise RuntimeError(f"RV64 OP-IMM-32 f3={f3}")
            if rd: x[rd] = ux(res)
        elif op == 0x33:  # OP (RV + M ext)
            a, b = x[rs1], x[rs2]
            sh = b & (xlen - 1)
            if f7 == 0x01:  # M extension
                if f3 == 0: res = a * b
                elif f3 == 1: res = (sx(a) * sx(b)) >> xlen
                elif f3 == 3: res = (a * b) >> xlen
                elif f3 == 4:
                    sa, sb = sx(a), sx(b)
                    if sb == 0: res = -1
                    elif sa == -(1 << (xlen - 1)) and sb == -1: res = sa
                    else: res = trunc_div(sa, sb)
                elif f3 == 5:
                    res = (a // b) if b != 0 else mask
                elif f3 == 6:
                    sa, sb = sx(a), sx(b)
                    if sb == 0: res = sa
                    elif sa == -(1 << (xlen - 1)) and sb == -1: res = 0
                    else: res = trunc_rem(sa, sb)
                elif f3 == 7:
                    res = (a % b) if b != 0 else a
                else: raise RuntimeError(f"RV{xlen} bad M f3={f3}")
            else:
                if f3 == 0: res = (a - b) if f7 == 0x20 else (a + b)
                elif f3 == 1: res = a << sh
                elif f3 == 2: res = 1 if sx(a) < sx(b) else 0
                elif f3 == 3: res = 1 if a < b else 0
                elif f3 == 4: res = a ^ b
                elif f3 == 5: res = (sx(a) >> sh) if f7 == 0x20 else (a >> sh)
                elif f3 == 6: res = a | b
                elif f3 == 7: res = a & b
            if rd: x[rd] = ux(res)
        elif op == 0x3B and xlen == 64:  # OP-32
            a, b = u32(x[rs1]), u32(x[rs2])
            sh32 = b & 31
            if f3 == 0: res = sext((a - b) if f7 == 0x20 else (a + b), 32)
            elif f3 == 1: res = sext(u32(a << sh32), 32)
            elif f3 == 5: res = sext((s32(a) >> sh32) if f7 == 0x20 else (a >> sh32), 32)
            else: raise RuntimeError(f"RV64 OP-32 f3={f3}")
            if rd: x[rd] = ux(res)
        elif op == 0x07:  # FLD
            addr = ux(x[rs1] + sext((ins >> 20) & 0xFFF, 12))
            if f3 == 3: f[rd] = mem.r64(addr)
            else: raise RuntimeError(f"RV{xlen} FL f3={f3}")
        elif op == 0x27:  # FSD
            imm = sext((((ins >> 25) & 0x7F) << 5) | ((ins >> 7) & 0x1F), 12)
            addr = ux(x[rs1] + imm)
            if f3 == 3: mem.w64(addr, f[rs2])
            else: raise RuntimeError(f"RV{xlen} FS f3={f3}")
        elif op == 0x53:  # OP-FP (D extension)
            a, b = bits_to_f64(f[rs1]), bits_to_f64(f[rs2])
            if f7 == 0x01: f[rd] = f64_to_bits(a + b)
            elif f7 == 0x05: f[rd] = f64_to_bits(a - b)
            elif f7 == 0x09: f[rd] = f64_to_bits(a * b)
            elif f7 == 0x0D:
                r = (a / b) if b != 0.0 else (math.copysign(math.inf, a * b) if a != 0.0 else math.nan)
                f[rd] = f64_to_bits(r)
            elif f7 == 0x2D:  # FSQRT.D
                f[rd] = f64_to_bits(math.sqrt(a) if a >= 0.0 else math.nan)
            elif f7 == 0x11:  # FSGNJ / FSGNJN / FSGNJX
                if f3 == 0: f[rd] = (f[rs1] & 0x7FFFFFFFFFFFFFFF) | (f[rs2] & 0x8000000000000000)
                elif f3 == 1: f[rd] = (f[rs1] & 0x7FFFFFFFFFFFFFFF) | ((~f[rs2]) & 0x8000000000000000)
                elif f3 == 2: f[rd] = f[rs1] ^ (f[rs2] & 0x8000000000000000)
            elif f7 == 0x51:  # FEQ/FLT/FLE.D
                if math.isnan(a) or math.isnan(b): res = 0
                elif f3 == 2: res = 1 if a == b else 0
                elif f3 == 1: res = 1 if a < b else 0
                elif f3 == 0: res = 1 if a <= b else 0
                else: raise RuntimeError(f"RV FCMP f3={f3}")
                if rd: x[rd] = res
            elif f7 == 0x61:  # FCVT.{W,WU,L,LU}.D
                if math.isnan(a): iv = 0
                elif rs2 == 0:  # W (signed 32)
                    iv = max(-0x80000000, min(0x7FFFFFFF, int(a)))
                elif rs2 == 1:  # WU (unsigned 32)
                    iv = max(0, min(0xFFFFFFFF, int(a)))
                elif rs2 == 2:  # L (signed 64)
                    iv = max(-0x8000000000000000, min(0x7FFFFFFFFFFFFFFF, int(a)))
                else:
                    raise RuntimeError(f"RV FCVT.int.D rs2={rs2}")
                if rd: x[rd] = ux(iv)
            elif f7 == 0x69:  # FCVT.D.{W,WU,L,LU}
                if rs2 == 0: f[rd] = f64_to_bits(float(s32(x[rs1])))
                elif rs2 == 1: f[rd] = f64_to_bits(float(u32(x[rs1])))
                elif rs2 == 2: f[rd] = f64_to_bits(float(s64(x[rs1])))
                elif rs2 == 3: f[rd] = f64_to_bits(float(u64(x[rs1])))
                else: raise RuntimeError(f"RV FCVT.D.int rs2={rs2}")
            elif f7 == 0x71 and xlen == 64:  # FMV.X.D
                if rd: x[rd] = f[rs1]
            elif f7 == 0x79 and xlen == 64:  # FMV.D.X
                f[rd] = x[rs1]
            else:
                raise RuntimeError(f"RV{xlen} bad OP-FP f7=0x{f7:x} ins=0x{ins:08x} @ 0x{pc:x}")
        elif op == 0x73 and ins == 0x00000073:  # ECALL
            ret, code = handle_linux_syscall(mem, out, err, x[17], x[10], x[11], x[12], x[13], "generic")
            if code is not None:
                return code, bytes(out), bytes(err)
            x[10] = ux(ret)
        else:
            raise RuntimeError(f"RV{xlen} unimplemented ins=0x{ins:08x} op=0x{op:x} @ 0x{pc:x}")

        pc = npc

    raise RuntimeError(f"RV{xlen} step limit exceeded")


# ---------------------------------------------------------------------------
# 3. ARM32 (ARMv7-A + VFPv3-D16) ISA Emulator
# ---------------------------------------------------------------------------

def run_arm32(mem, entry, max_steps=5_000_000):
    r = [0] * 16
    r[13] = 0x7FFF0000  # SP
    r[15] = entry
    d = [0] * 32  # 64-bit VFP double regs
    N = Z = C = V = 0
    out, err = bytearray(), bytearray()

    def cond_holds(cond):
        c = cond & 0xE
        if c == 0x0: res = (Z == 1)
        elif c == 0x2: res = (C == 1)
        elif c == 0x4: res = (N == 1)
        elif c == 0x6: res = (V == 1)
        elif c == 0x8: res = (C == 1 and Z == 0)
        elif c == 0xA: res = (N == V)
        elif c == 0xC: res = (Z == 0 and N == V)
        else: res = True
        return (not res) if (cond & 1) else res

    def ror32(v, sh):
        sh &= 31
        return u32((v >> sh) | (v << (32 - sh))) if sh else u32(v)

    for _ in range(max_steps):
        pc = r[15]
        ins = mem.r32(pc)
        npc = u32(pc + 4)
        cond = (ins >> 28) & 0xF
        if cond != 0xE and not cond_holds(cond):
            r[15] = npc
            continue

        # SVC #imm
        if (ins & 0x0F000000) == 0x0F000000:
            ret, code = handle_linux_syscall(mem, out, err, r[7], r[0], r[1], r[2], r[3], "arm32")
            if code is not None:
                return code, bytes(out), bytes(err)
            r[0] = u32(ret)
            r[15] = npc
            continue

        # BX / BLX Rm
        if (ins & 0x0FFFFFF0) == 0x012FFF10:  # BX
            r[15] = u32(r[ins & 0xF] & ~1)
            continue
        if (ins & 0x0FFFFFF0) == 0x012FFF30:  # BLX
            r[14] = npc
            r[15] = u32(r[ins & 0xF] & ~1)
            continue

        # B / BL
        if (ins & 0x0E000000) == 0x0A000000:
            imm24 = sext(ins & 0xFFFFFF, 24) << 2
            if ins & 0x01000000:  # BL
                r[14] = npc
            r[15] = u32(pc + 8 + imm24)
            continue

        # MOVW / MOVT
        if (ins & 0x0FF00000) == 0x03000000:  # MOVW
            rd = (ins >> 12) & 0xF
            imm16 = (((ins >> 16) & 0xF) << 12) | (ins & 0xFFF)
            r[rd] = imm16
            r[15] = npc
            continue
        if (ins & 0x0FF00000) == 0x03400000:  # MOVT
            rd = (ins >> 12) & 0xF
            imm16 = (((ins >> 16) & 0xF) << 12) | (ins & 0xFFF)
            r[rd] = (r[rd] & 0xFFFF) | (imm16 << 16)
            r[15] = npc
            continue

        # MUL / UMULL / SMULL
        if (ins & 0x0FC000F0) == 0x00000090:  # MUL / MLA
            rd = (ins >> 16) & 0xF
            rn = (ins >> 12) & 0xF
            rs = (ins >> 8) & 0xF
            rm = ins & 0xF
            acc = r[rn] if (ins & 0x00200000) else 0
            r[rd] = u32(r[rm] * r[rs] + acc)
            r[15] = npc
            continue
        if (ins & 0x0F8000F0) == 0x00800090:  # UMULL / SMULL
            rdhi = (ins >> 16) & 0xF
            rdlo = (ins >> 12) & 0xF
            rs = (ins >> 8) & 0xF
            rm = ins & 0xF
            signed = (ins >> 22) & 1
            prod = (s32(r[rm]) * s32(r[rs])) if signed else (r[rm] * r[rs])
            r[rdlo] = u32(prod)
            r[rdhi] = u32(prod >> 32)
            r[15] = npc
            continue

        # VFPv3-D16 (cp11 / cp10)
        if (ins & 0x0F000E00) in (0x0C000A00, 0x0D000A00, 0x0E000A00):
            # VLDR / VSTR Dd, [Rn, +/-imm8*4]
            if (ins & 0x0F300F00) in (0x0D100B00, 0x0D000B00, 0x0D900B00, 0x0D800B00):
                U = (ins >> 23) & 1
                Dbit = (ins >> 22) & 1
                L = (ins >> 20) & 1
                rn = (ins >> 16) & 0xF
                vd = ((ins >> 12) & 0xF) | (Dbit << 4)
                off = (ins & 0xFF) << 2
                base = (pc + 8) if rn == 15 else r[rn]
                addr = u32(base + off) if U else u32(base - off)
                if L: d[vd] = mem.r64(addr)
                else: mem.w64(addr, d[vd])
                r[15] = npc
                continue
            # VMOV Dd, Rt, Rt2 (0x0C400B10) / VMOV Rt, Rt2, Dm (0x0C500B10)
            if (ins & 0x0FE00FD0) == 0x0C400B10:
                to_arm = (ins >> 20) & 1
                rt2 = (ins >> 16) & 0xF
                rt = (ins >> 12) & 0xF
                Mbit = (ins >> 5) & 1
                vm = (ins & 0xF) | (Mbit << 4)
                if to_arm:
                    r[rt] = u32(d[vm])
                    r[rt2] = u32(d[vm] >> 32)
                else:
                    d[vm] = u32(r[rt]) | (u32(r[rt2]) << 32)
                r[15] = npc
                continue
            # VMOV Sn, Rt / Rt, Sn (for VCVT.F64.S32 / S32.F64)
            if (ins & 0x0FE00F7F) == 0x0E000A10:
                to_arm = (ins >> 20) & 1
                vn = ((ins >> 16) & 0xF) * 2 + ((ins >> 7) & 1)
                rt = (ins >> 12) & 0xF
                di, half = vn // 2, vn % 2
                if to_arm:
                    r[rt] = u32(d[di] >> (32 * half))
                else:
                    if half == 0: d[di] = (d[di] & 0xFFFFFFFF00000000) | u32(r[rt])
                    else: d[di] = (d[di] & 0x00000000FFFFFFFF) | (u32(r[rt]) << 32)
                r[15] = npc
                continue
            # VMRS APSR_nzcv, FPSCR
            if (ins & 0x0FFFFFFF) == 0x0EF1FA10:
                # Flags were already stored in VFP_N/Z/C/V? We update N,Z,C,V directly on VCMP!
                r[15] = npc
                continue
            # VFP data processing (cp11, 64-bit)
            if (ins & 0x0F000F10) == 0x0E000B00:
                Dbit = (ins >> 22) & 1
                Nbit = (ins >> 7) & 1
                Mbit = (ins >> 5) & 1
                vd = ((ins >> 12) & 0xF) | (Dbit << 4)
                vn = ((ins >> 16) & 0xF) | (Nbit << 4)
                vm = (ins & 0xF) | (Mbit << 4)
                opc1 = (ins >> 20) & 0xF
                opc3 = (ins >> 6) & 1
                a, b = bits_to_f64(d[vn]), bits_to_f64(d[vm])
                if (opc1 & 0xB) == 0x3:  # VADD / VSUB
                    d[vd] = f64_to_bits((a - b) if opc3 else (a + b))
                elif (opc1 & 0xB) == 0x2 and opc3 == 0:  # VMUL
                    d[vd] = f64_to_bits(a * b)
                elif (opc1 & 0xB) == 0x8 and opc3 == 0:  # VDIV
                    res = (a / b) if b != 0.0 else (math.copysign(math.inf, a * b) if a != 0.0 else math.nan)
                    d[vd] = f64_to_bits(res)
                elif (opc1 & 0xB) == 0xB:
                    op2 = (ins >> 16) & 0xF
                    if op2 == 0x1 and Nbit == 0 and opc3 == 1:  # VNEG.F64
                        d[vd] = d[vm] ^ 0x8000000000000000
                    elif op2 == 0x1 and Nbit == 1 and opc3 == 1:  # VSQRT.F64
                        fv = bits_to_f64(d[vm])
                        d[vd] = f64_to_bits(math.sqrt(fv) if fv >= 0.0 else math.nan)
                    elif op2 == 0x4 and opc3 == 1:  # VCMP.F64 Dd, Dm
                        x1, x2 = bits_to_f64(d[vd]), bits_to_f64(d[vm])
                        if math.isnan(x1) or math.isnan(x2): N, Z, C, V = 0, 0, 1, 1
                        elif x1 == x2: N, Z, C, V = 0, 1, 1, 0
                        elif x1 < x2: N, Z, C, V = 1, 0, 0, 0
                        else: N, Z, C, V = 0, 0, 1, 0
                    elif op2 == 0x8:  # VCVT.F64.{S32,U32} Dd, Sm (bit 7 Nbit=1 -> S32, 0 -> U32)
                        sm = ((ins & 0xF) * 2) | Mbit
                        raw = u32(d[sm // 2] >> (32 * (sm % 2)))
                        d[vd] = f64_to_bits(float(s32(raw)) if Nbit else float(raw))
                    elif op2 in (0xC, 0xD):  # VCVT.U32/S32.F64 Sd, Dm
                        sd = (((ins >> 12) & 0xF) * 2) | Dbit
                        fv = bits_to_f64(d[vm])
                        if math.isnan(fv): iv = 0
                        elif op2 == 0xD: iv = max(-0x80000000, min(0x7FFFFFFF, int(fv)))
                        else: iv = max(0, min(0xFFFFFFFF, int(fv)))
                        di, half = sd // 2, sd % 2
                        if half == 0: d[di] = (d[di] & 0xFFFFFFFF00000000) | u32(iv)
                        else: d[di] = (d[di] & 0x00000000FFFFFFFF) | (u32(iv) << 32)
                    else:
                        raise RuntimeError(f"ARM32 VFP op2=0x{op2:x} opc3={opc3} ins=0x{ins:08x} @ 0x{pc:x}")
                else:
                    raise RuntimeError(f"ARM32 VFP opc1=0x{opc1:x} ins=0x{ins:08x} @ 0x{pc:x}")
                r[15] = npc
                continue
            raise RuntimeError(f"ARM32 VFP unimplemented 0x{ins:08x} @ 0x{pc:x}")

        # LDM / STM (PUSH / POP)
        if (ins & 0x0E000000) == 0x08000000:
            P = (ins >> 24) & 1
            U = (ins >> 23) & 1
            W = (ins >> 21) & 1
            L = (ins >> 20) & 1
            rn = (ins >> 16) & 0xF
            rlist = ins & 0xFFFF
            cnt = bin(rlist).count("1")
            base = r[rn]
            if U:
                addr = u32(base + 4) if P else base
                end_addr = u32(base + 4 * cnt)
            else:
                addr = u32(base - 4 * cnt) if P else u32(base - 4 * cnt + 4)
                end_addr = u32(base - 4 * cnt)
            wrote_pc = False
            for reg in range(16):
                if rlist & (1 << reg):
                    if L:
                        r[reg] = mem.r32(addr)
                        if reg == 15: wrote_pc = True
                    else:
                        mem.w32(addr, (pc + 8) if reg == 15 else r[reg])
                    addr = u32(addr + 4)
            if W and not (L and (rlist & (1 << rn))):
                r[rn] = end_addr
            if not wrote_pc:
                r[15] = npc
            continue

        # LDR / STR / LDRB / STRB (single data transfer)
        if (ins & 0x0C000000) == 0x04000000:
            I = (ins >> 25) & 1
            P = (ins >> 24) & 1
            U = (ins >> 23) & 1
            B = (ins >> 22) & 1
            W = (ins >> 21) & 1
            L = (ins >> 20) & 1
            rn = (ins >> 16) & 0xF
            rd = (ins >> 12) & 0xF
            if not I:
                off = ins & 0xFFF
            else:
                rm = ins & 0xF
                sh_amt = (ins >> 7) & 0x1F
                sh_t = (ins >> 5) & 3
                v = r[rm]
                if sh_t == 0: off = u32(v << sh_amt)
                elif sh_t == 1: off = v >> (sh_amt or 32)
                elif sh_t == 2: off = u32(s32(v) >> (sh_amt or 32))
                else: off = ror32(v, sh_amt)
            base = (pc + 8) if rn == 15 else r[rn]
            new_addr = u32(base + off) if U else u32(base - off)
            addr = new_addr if P else base
            if L:
                val = mem.r8(addr) if B else mem.r32(addr)
                r[rd] = val
                if rd == 15:
                    continue
            else:
                val = (pc + 8) if rd == 15 else r[rd]
                if B: mem.w8(addr, val)
                else: mem.w32(addr, val)
            if (not P) or W:
                r[rn] = new_addr
            r[15] = npc
            continue

        # Extra load/store (LDRH/STRH/LDRSB/LDRSH)
        if (ins & 0x0E000090) == 0x00000090 and (ins & 0x00000060) != 0:
            P = (ins >> 24) & 1
            U = (ins >> 23) & 1
            I = (ins >> 22) & 1
            W = (ins >> 21) & 1
            L = (ins >> 20) & 1
            rn = (ins >> 16) & 0xF
            rd = (ins >> 12) & 0xF
            sh = (ins >> 5) & 3
            off = (((ins >> 8) & 0xF) << 4) | (ins & 0xF) if I else r[ins & 0xF]
            base = r[rn]
            new_addr = u32(base + off) if U else u32(base - off)
            addr = new_addr if P else base
            if L:
                if sh == 1: r[rd] = mem.r16(addr)
                elif sh == 2: r[rd] = u32(sext(mem.r8(addr), 8))
                elif sh == 3: r[rd] = u32(sext(mem.r16(addr), 16))
            else:
                if sh == 1: mem.w16(addr, r[rd])
            if (not P) or W:
                r[rn] = new_addr
            r[15] = npc
            continue

        # Data Processing
        if (ins & 0x0C000000) == 0x00000000:
            I = (ins >> 25) & 1
            opc = (ins >> 21) & 0xF
            S = (ins >> 20) & 1
            rn = (ins >> 16) & 0xF
            rd = (ins >> 12) & 0xF
            a = (pc + 8) if rn == 15 else r[rn]
            sh_carry = C
            if I:
                rot = ((ins >> 8) & 0xF) * 2
                imm8 = ins & 0xFF
                b = ror32(imm8, rot)
                if rot: sh_carry = (b >> 31) & 1
            else:
                rm = ins & 0xF
                v = (pc + 8) if rm == 15 else r[rm]
                sh_t = (ins >> 5) & 3
                if ins & 0x10:  # register shift
                    sh = r[(ins >> 8) & 0xF] & 0xFF
                    if sh == 0: b = v
                    elif sh_t == 0:
                        sh_carry = (v >> (32 - sh)) & 1 if sh <= 32 else 0
                        b = u32(v << sh) if sh < 32 else 0
                    elif sh_t == 1:
                        sh_carry = (v >> (sh - 1)) & 1 if sh <= 32 else 0
                        b = (v >> sh) if sh < 32 else 0
                    elif sh_t == 2:
                        sh_carry = (v >> min(sh - 1, 31)) & 1
                        b = u32(s32(v) >> min(sh, 31))
                    else:
                        b = ror32(v, sh)
                        sh_carry = (b >> 31) & 1
                else:  # immediate shift
                    sh = (ins >> 7) & 0x1F
                    if sh_t == 0:
                        if sh == 0: b = v
                        else:
                            sh_carry = (v >> (32 - sh)) & 1
                            b = u32(v << sh)
                    elif sh_t == 1:
                        if sh == 0:
                            sh_carry = (v >> 31) & 1
                            b = 0
                        else:
                            sh_carry = (v >> (sh - 1)) & 1
                            b = v >> sh
                    elif sh_t == 2:
                        if sh == 0:
                            sh_carry = (v >> 31) & 1
                            b = 0xFFFFFFFF if sh_carry else 0
                        else:
                            sh_carry = (v >> (sh - 1)) & 1
                            b = u32(s32(v) >> sh)
                    else:
                        if sh == 0:  # RRX
                            sh_carry = v & 1
                            b = (C << 31) | (v >> 1)
                        else:
                            b = ror32(v, sh)
                            sh_carry = (b >> 31) & 1

            write_rd = True
            arith = False
            if opc == 0: res = a & b
            elif opc == 1: res = a ^ b
            elif opc == 2:  # SUB
                full = a + u32(~b) + 1
                res = u32(full); arith = True
                if S:
                    C = 1 if (full >> 32) else 0
                    V = 1 if (((a ^ b) & (a ^ res)) >> 31) else 0
            elif opc == 3:  # RSB
                full = b + u32(~a) + 1
                res = u32(full); arith = True
                if S:
                    C = 1 if (full >> 32) else 0
                    V = 1 if (((b ^ a) & (b ^ res)) >> 31) else 0
            elif opc == 4:  # ADD
                full = a + b
                res = u32(full); arith = True
                if S:
                    C = 1 if (full >> 32) else 0
                    V = 1 if (((~(a ^ b)) & (a ^ res)) >> 31) else 0
            elif opc == 5:  # ADC
                full = a + b + C
                res = u32(full); arith = True
                if S:
                    C = 1 if (full >> 32) else 0
                    V = 1 if (((~(a ^ b)) & (a ^ res)) >> 31) else 0
            elif opc == 6:  # SBC
                full = a + u32(~b) + C
                res = u32(full); arith = True
                if S:
                    C = 1 if (full >> 32) else 0
                    V = 1 if (((a ^ b) & (a ^ res)) >> 31) else 0
            elif opc == 7:  # RSC
                full = b + u32(~a) + C
                res = u32(full); arith = True
                if S:
                    C = 1 if (full >> 32) else 0
                    V = 1 if (((b ^ a) & (b ^ res)) >> 31) else 0
            elif opc == 8: res = a & b; write_rd = False  # TST
            elif opc == 9: res = a ^ b; write_rd = False  # TEQ
            elif opc == 10:  # CMP
                full = a + u32(~b) + 1
                res = u32(full); arith = True; write_rd = False
                C = 1 if (full >> 32) else 0
                V = 1 if (((a ^ b) & (a ^ res)) >> 31) else 0
            elif opc == 11:  # CMN
                full = a + b
                res = u32(full); arith = True; write_rd = False
                C = 1 if (full >> 32) else 0
                V = 1 if (((~(a ^ b)) & (a ^ res)) >> 31) else 0
            elif opc == 12: res = a | b
            elif opc == 13: res = b
            elif opc == 14: res = a & u32(~b)
            elif opc == 15: res = u32(~b)

            res = u32(res)
            if S:
                N = (res >> 31) & 1
                Z = 1 if res == 0 else 0
                if not arith:
                    C = sh_carry
            if write_rd:
                r[rd] = res
                if rd == 15:
                    continue
            r[15] = npc
            continue

        raise RuntimeError(f"ARM32 unimplemented 0x{ins:08x} @ 0x{pc:x}")

    raise RuntimeError("ARM32 step limit exceeded")


# ---------------------------------------------------------------------------
# 4. x86-32 (i386 + SSE2) User-Space ISA Emulator
# ---------------------------------------------------------------------------

def run_x86_32(mem, entry, max_steps=5_000_000):
    # EAX=0, ECX=1, EDX=2, EBX=3, ESP=4, EBP=5, ESI=6, EDI=7
    r = [0] * 8
    r[4] = 0x7FFF0000  # ESP
    xmm = [0] * 8      # lower 64 bits of XMM0..7
    eip = entry
    CF = ZF = SF = OF = PF = 0
    out, err = bytearray(), bytearray()

    def fetch8():
        nonlocal eip
        v = mem.r8(eip); eip = u32(eip + 1); return v

    def fetch32():
        nonlocal eip
        v = mem.r32(eip); eip = u32(eip + 4); return v

    def decode_modrm():
        modrm = fetch8()
        mod = (modrm >> 6) & 3
        reg = (modrm >> 3) & 7
        rm = modrm & 7
        if mod == 3:
            return reg, True, rm
        if rm == 4:  # SIB
            sib = fetch8()
            scale = 1 << ((sib >> 6) & 3)
            idx = (sib >> 3) & 7
            base = sib & 7
            if base == 5 and mod == 0:
                addr = fetch32()
            else:
                addr = r[base]
            if idx != 4:
                addr = u32(addr + r[idx] * scale)
            if mod == 1: addr = u32(addr + sext(fetch8(), 8))
            elif mod == 2: addr = u32(addr + s32(fetch32()))
            return reg, False, addr
        if mod == 0 and rm == 5:
            return reg, False, fetch32()
        addr = r[rm]
        if mod == 1: addr = u32(addr + sext(fetch8(), 8))
        elif mod == 2: addr = u32(addr + s32(fetch32()))
        return reg, False, addr

    def set_add_flags(a, b, res, c_in=0):
        nonlocal CF, ZF, SF, OF, PF
        full = a + b + c_in
        CF = 1 if (full >> 32) else 0
        ZF = 1 if res == 0 else 0
        SF = (res >> 31) & 1
        OF = 1 if (((~(a ^ b)) & (a ^ res)) >> 31) else 0
        PF = 1 if (bin(res & 0xFF).count("1") % 2 == 0) else 0

    def set_sub_flags(a, b, res, b_in=0):
        nonlocal CF, ZF, SF, OF, PF
        CF = 1 if a < (b + b_in) else 0
        ZF = 1 if res == 0 else 0
        SF = (res >> 31) & 1
        OF = 1 if (((a ^ b) & (a ^ res)) >> 31) else 0
        PF = 1 if (bin(res & 0xFF).count("1") % 2 == 0) else 0

    def set_logic_flags(res):
        nonlocal CF, ZF, SF, OF, PF
        CF = OF = 0
        ZF = 1 if res == 0 else 0
        SF = (res >> 31) & 1
        PF = 1 if (bin(res & 0xFF).count("1") % 2 == 0) else 0

    def cc_holds(cc):
        if cc == 0x2: return CF == 1
        if cc == 0x3: return CF == 0
        if cc == 0x4: return ZF == 1
        if cc == 0x5: return ZF == 0
        if cc == 0x6: return CF == 1 or ZF == 1
        if cc == 0x7: return CF == 0 and ZF == 0
        if cc == 0x8: return SF == 1
        if cc == 0x9: return SF == 0
        if cc == 0xA: return PF == 1
        if cc == 0xB: return PF == 0
        if cc == 0xC: return SF != OF
        if cc == 0xD: return SF == OF
        if cc == 0xE: return ZF == 1 or SF != OF
        if cc == 0xF: return ZF == 0 and SF == OF
        raise RuntimeError(f"x86 cc=0x{cc:x}")

    for _ in range(max_steps):
        ins_pc = eip
        op = fetch8()

        # INC / DEC reg (0x40..0x4F)
        if 0x40 <= op <= 0x47:
            reg = op - 0x40
            a = r[reg]; res = u32(a + 1); r[reg] = res
            ZF = 1 if res == 0 else 0; SF = (res >> 31) & 1
            OF = 1 if a == 0x7FFFFFFF else 0
            continue
        if 0x48 <= op <= 0x4F:
            reg = op - 0x48
            a = r[reg]; res = u32(a - 1); r[reg] = res
            ZF = 1 if res == 0 else 0; SF = (res >> 31) & 1
            OF = 1 if a == 0x80000000 else 0
            continue

        # PUSH / POP reg
        if 0x50 <= op <= 0x57:
            r[4] = u32(r[4] - 4); mem.w32(r[4], r[op - 0x50]); continue
        if 0x58 <= op <= 0x5F:
            r[op - 0x58] = mem.r32(r[4]); r[4] = u32(r[4] + 4); continue

        # MOV r32, imm32
        if 0xB8 <= op <= 0xBF:
            r[op - 0xB8] = fetch32(); continue

        # MOV r/m32, r32 (0x89) & MOV r32, r/m32 (0x8B)
        if op == 0x89:
            reg, is_reg, loc = decode_modrm()
            if is_reg: r[loc] = r[reg]
            else: mem.w32(loc, r[reg])
            continue
        if op == 0x8B:
            reg, is_reg, loc = decode_modrm()
            r[reg] = r[loc] if is_reg else mem.r32(loc)
            continue
        if op == 0x88:  # MOV r/m8, r8
            reg, is_reg, loc = decode_modrm()
            v = r[reg] & 0xFF
            if is_reg: r[loc] = (r[loc] & ~0xFF) | v
            else: mem.w8(loc, v)
            continue
        if op == 0xC7:  # MOV r/m32, imm32
            reg, is_reg, loc = decode_modrm()
            imm = fetch32()
            if is_reg: r[loc] = imm
            else: mem.w32(loc, imm)
            continue

        # 8-bit AND (0x20) / OR (0x08) r/m8, r8
        if op in (0x08, 0x20):
            reg, is_reg, loc = decode_modrm()
            a = (r[loc] & 0xFF) if is_reg else mem.r8(loc)
            b = r[reg] & 0xFF
            res8 = (a | b) if op == 0x08 else (a & b)
            CF = OF = 0; ZF = 1 if res8 == 0 else 0; SF = (res8 >> 7) & 1
            if is_reg: r[loc] = (r[loc] & ~0xFF) | res8
            else: mem.w8(loc, res8)
            continue

        # SUB/SBB r32, r/m32 (0x2B, 0x1B)
        if op in (0x2B, 0x1B):
            reg, is_reg, loc = decode_modrm()
            a = r[reg]
            b = r[loc] if is_reg else mem.r32(loc)
            c = CF if op == 0x1B else 0
            res = u32(a - b - c)
            set_sub_flags(a, b, res, c)
            r[reg] = res
            continue

        # ADD/ADC/SUB/SBB/AND/OR/XOR/CMP r/m32, r32
        if op in (0x01, 0x11, 0x29, 0x19, 0x21, 0x09, 0x31, 0x39):
            reg, is_reg, loc = decode_modrm()
            a = r[loc] if is_reg else mem.r32(loc)
            b = r[reg]
            if op == 0x01: res = u32(a + b); set_add_flags(a, b, res)
            elif op == 0x11: c = CF; res = u32(a + b + c); set_add_flags(a, b, res, c)
            elif op == 0x29: res = u32(a - b); set_sub_flags(a, b, res)
            elif op == 0x19: c = CF; res = u32(a - b - c); set_sub_flags(a, b, res, c)
            elif op == 0x21: res = a & b; set_logic_flags(res)
            elif op == 0x09: res = a | b; set_logic_flags(res)
            elif op == 0x31: res = a ^ b; set_logic_flags(res)
            elif op == 0x39: res = u32(a - b); set_sub_flags(a, b, res); continue
            if is_reg: r[loc] = res
            else: mem.w32(loc, res)
            continue

        # ADD/OR/ADC/SBB/AND/SUB/XOR/CMP r/m32, imm32 (0x81) / imm8 (0x83)
        if op in (0x81, 0x83):
            subop, is_reg, loc = decode_modrm()
            imm = fetch32() if op == 0x81 else u32(sext(fetch8(), 8))
            a = r[loc] if is_reg else mem.r32(loc)
            if subop == 0: res = u32(a + imm); set_add_flags(a, imm, res)
            elif subop == 1: res = a | imm; set_logic_flags(res)
            elif subop == 2: c = CF; res = u32(a + imm + c); set_add_flags(a, imm, res, c)
            elif subop == 3: c = CF; res = u32(a - imm - c); set_sub_flags(a, imm, res, c)
            elif subop == 4: res = a & imm; set_logic_flags(res)
            elif subop == 5: res = u32(a - imm); set_sub_flags(a, imm, res)
            elif subop == 6: res = a ^ imm; set_logic_flags(res)
            elif subop == 7: res = u32(a - imm); set_sub_flags(a, imm, res); continue
            else: raise RuntimeError(f"x86 0x{op:x} /{subop} @ 0x{ins_pc:x}")
            if is_reg: r[loc] = res
            else: mem.w32(loc, res)
            continue

        # TEST r/m32, r32 (0x85) & TEST r/m8, imm8 (0xF6 /0)
        if op == 0x85:
            reg, is_reg, loc = decode_modrm()
            a = r[loc] if is_reg else mem.r32(loc)
            set_logic_flags(a & r[reg])
            continue
        if op == 0xF6:
            subop, is_reg, loc = decode_modrm()
            if subop == 0:
                imm = fetch8()
                a = (r[loc] & 0xFF) if is_reg else mem.r8(loc)
                res8 = a & imm
                CF = OF = 0; ZF = 1 if res8 == 0 else 0; SF = (res8 >> 7) & 1
                continue
            raise RuntimeError(f"x86 F6 /{subop} @ 0x{ins_pc:x}")

        # Unary F7: NOT (/2), NEG (/3), MUL (/4), IMUL (/5), DIV (/6), IDIV (/7)
        if op == 0xF7:
            subop, is_reg, loc = decode_modrm()
            v = r[loc] if is_reg else mem.r32(loc)
            if subop == 2:
                res = u32(~v)
                if is_reg: r[loc] = res
                else: mem.w32(loc, res)
            elif subop == 3:
                res = u32(-v); set_sub_flags(0, v, res)
                if is_reg: r[loc] = res
                else: mem.w32(loc, res)
            elif subop == 4:  # MUL EDX:EAX = EAX * v
                prod = r[0] * v
                r[0] = u32(prod); r[2] = u32(prod >> 32)
            elif subop == 5:  # IMUL
                prod = s32(r[0]) * s32(v)
                r[0] = u32(prod); r[2] = u32(prod >> 32)
            elif subop == 6:  # DIV
                num = (r[2] << 32) | r[0]
                r[0] = u32(num // v); r[2] = u32(num % v)
            elif subop == 7:  # IDIV
                num = s64((r[2] << 32) | r[0])
                r[0] = u32(trunc_div(num, s32(v))); r[2] = u32(trunc_rem(num, s32(v)))
            else:
                raise RuntimeError(f"x86 F7 /{subop}")
            continue

        # Shifts by CL (0xD3) or imm8 (0xC1)
        if op in (0xD3, 0xC1):
            subop, is_reg, loc = decode_modrm()
            sh = (r[1] if op == 0xD3 else fetch8()) & 31
            a = r[loc] if is_reg else mem.r32(loc)
            if subop == 1:  # ROR
                res = u32((a >> sh) | (a << (32 - sh))) if sh else a
            elif subop == 4: res = u32(a << sh)
            elif subop == 5: res = a >> sh
            elif subop == 7: res = u32(s32(a) >> sh)
            else: raise RuntimeError(f"x86 shift /{subop}")
            if is_reg: r[loc] = res
            else: mem.w32(loc, res)
            continue

        # CDQ (0x99)
        if op == 0x99:
            r[2] = 0xFFFFFFFF if (r[0] & 0x80000000) else 0
            continue

        # CALL rel32 (0xE8), JMP rel32 (0xE9), JMP rel8 (0xEB), RET (0xC3)
        if op == 0xE8:
            rel = s32(fetch32())
            r[4] = u32(r[4] - 4); mem.w32(r[4], eip)
            eip = u32(eip + rel); continue
        if op == 0xE9:
            rel = s32(fetch32())
            eip = u32(eip + rel); continue
        if op == 0xEB:
            rel = sext(fetch8(), 8)
            eip = u32(eip + rel); continue
        if op == 0xC3:
            eip = mem.r32(r[4]); r[4] = u32(r[4] + 4); continue

        # Jcc rel8
        if 0x70 <= op <= 0x7F:
            rel = sext(fetch8(), 8)
            if cc_holds(op - 0x70): eip = u32(eip + rel)
            continue

        # INT imm8 (0xCD 0x80 -> Linux i386 syscall)
        if op == 0xCD:
            vec = fetch8()
            if vec != 0x80: raise RuntimeError(f"x86 INT 0x{vec:x}")
            ret, code = handle_linux_syscall(mem, out, err, r[0], r[3], r[1], r[2], r[6], "i386")
            if code is not None:
                return code, bytes(out), bytes(err)
            r[0] = u32(ret)
            continue

        # 0x0F two-byte opcodes
        if op == 0x0F:
            op2 = fetch8()
            if 0x80 <= op2 <= 0x8F:  # Jcc rel32
                rel = s32(fetch32())
                if cc_holds(op2 - 0x80): eip = u32(eip + rel)
                continue
            if 0x90 <= op2 <= 0x9F:  # SETcc r/m8
                _, is_reg, loc = decode_modrm()
                v = 1 if cc_holds(op2 - 0x90) else 0
                if is_reg: r[loc] = (r[loc] & ~0xFF) | v
                else: mem.w8(loc, v)
                continue
            if op2 == 0xB6:  # MOVZX r32, r/m8
                reg, is_reg, loc = decode_modrm()
                r[reg] = (r[loc] & 0xFF) if is_reg else mem.r8(loc)
                continue
            if op2 == 0xAF:  # IMUL r32, r/m32
                reg, is_reg, loc = decode_modrm()
                b = r[loc] if is_reg else mem.r32(loc)
                r[reg] = u32(s32(r[reg]) * s32(b))
                continue
            if op2 in (0xA5, 0xAD):  # SHLD / SHRD r/m32, r32, CL
                reg, is_reg, loc = decode_modrm()
                sh = r[1] & 31
                a = r[loc] if is_reg else mem.r32(loc)
                b = r[reg]
                if sh == 0: res = a
                elif op2 == 0xA5: res = u32((a << sh) | (b >> (32 - sh)))
                else: res = u32((a >> sh) | (b << (32 - sh)))
                if is_reg: r[loc] = res
                else: mem.w32(loc, res)
                continue
            raise RuntimeError(f"x86 0F {op2:02x} @ 0x{ins_pc:x}")

        # SSE2 (0xF2 / 0x66 prefixes)
        if op == 0xF2:
            if fetch8() != 0x0F: raise RuntimeError(f"x86 F2 !0F @ 0x{ins_pc:x}")
            op2 = fetch8()
            reg, is_reg, loc = decode_modrm()
            if op2 == 0x10:  # MOVSD xmm, m64/xmm
                xmm[reg] = xmm[loc] if is_reg else mem.r64(loc)
            elif op2 == 0x11:  # MOVSD m64/xmm, xmm
                if is_reg: xmm[loc] = xmm[reg]
                else: mem.w64(loc, xmm[reg])
            elif op2 in (0x58, 0x5C, 0x59, 0x5E):  # ADD/SUB/MUL/DIVSD
                a = bits_to_f64(xmm[reg])
                b = bits_to_f64(xmm[loc] if is_reg else mem.r64(loc))
                if op2 == 0x58: res = a + b
                elif op2 == 0x5C: res = a - b
                elif op2 == 0x59: res = a * b
                else: res = (a / b) if b != 0.0 else (math.copysign(math.inf, a * b) if a != 0.0 else math.nan)
                xmm[reg] = f64_to_bits(res)
            elif op2 == 0x51:  # SQRTSD
                b = bits_to_f64(xmm[loc] if is_reg else mem.r64(loc))
                xmm[reg] = f64_to_bits(math.sqrt(b) if b >= 0.0 else math.nan)
            elif op2 == 0x2A:  # CVTSI2SD xmm, r/m32
                iv = s32(r[loc] if is_reg else mem.r32(loc))
                xmm[reg] = f64_to_bits(float(iv))
            elif op2 == 0x2C:  # CVTTSD2SI r32, xmm/m64
                fv = bits_to_f64(xmm[loc] if is_reg else mem.r64(loc))
                r[reg] = u32(max(-0x80000000, min(0x7FFFFFFF, int(fv))) if not math.isnan(fv) else 0)
            else:
                raise RuntimeError(f"x86 F2 0F {op2:02x} @ 0x{ins_pc:x}")
            continue

        if op == 0x66:
            op2 = fetch8()
            if op2 == 0x0F:
                op3 = fetch8()
                reg, is_reg, loc = decode_modrm()
                if op3 == 0x2E:  # UCOMISD xmm, xmm/m64
                    a = bits_to_f64(xmm[reg])
                    b = bits_to_f64(xmm[loc] if is_reg else mem.r64(loc))
                    if math.isnan(a) or math.isnan(b): ZF, PF, CF, OF, SF = 1, 1, 1, 0, 0
                    elif a == b: ZF, PF, CF, OF, SF = 1, 0, 0, 0, 0
                    elif a < b: ZF, PF, CF, OF, SF = 0, 0, 1, 0, 0
                    else: ZF, PF, CF, OF, SF = 0, 0, 0, 0, 0
                    continue
                if op3 == 0x57:  # XORPD
                    xmm[reg] ^= (xmm[loc] if is_reg else mem.r64(loc))
                    continue
            if op2 == 0x89:  # MOV r/m16, r16
                reg, is_reg, loc = decode_modrm()
                v = r[reg] & 0xFFFF
                if is_reg: r[loc] = (r[loc] & ~0xFFFF) | v
                else: mem.w16(loc, v)
                continue
            raise RuntimeError(f"x86 66 {op2:02x} @ 0x{ins_pc:x}")

        raise RuntimeError(f"x86 unimplemented opcode 0x{op:02x} @ 0x{ins_pc:x}")

    raise RuntimeError("x86-32 step limit exceeded")


# ---------------------------------------------------------------------------
# Test runner across all 6 CPU architectures
# ---------------------------------------------------------------------------

ARCHES = [
    "x86_64-linux",
    "aarch64-linux",
    "arm32-linux",
    "riscv64-linux",
    "riscv32-linux",
    "x86-linux",
]

TEST_CASES = [
    "tests/conformance/01_basics.sb",
    "tests/conformance/02_functions.sb",
    "tests/conformance/03_control_flow.sb",
    "tests/conformance/04_recursion.sb",
    "tests/conformance/05_numbers.sb",
    "tests/conformance/06_strings.sb",
    "tests/conformance/08_negatives_and_power.sb",
    "tests/conformance/09_loops_and_control.sb",
    "tests/conformance/12_float_arithmetic.sb",
    "tests/conformance/13_arrays.sb",
    "tests/conformance/15_switch_and_do_while.sb",
    "tests/conformance/16_shadowing.sb",
    "tests/conformance/18_globals.sb",
    "tests/conformance/21_strings.sb",
    "tests/conformance/25_objects_and_classes.sb",
    "tests/test_int64.sb",
    "examples/fibonacci.sb",
    "examples/fizzbuzz.sb",
]

SHA256_TEST = """let h1 = sha256("")
let h2 = sha256("abc")
let h3 = sha256("The quick brown fox jumps over the lazy dog")
print(h1)
print(h2)
print(h3)
"""


def execute_binary(path, target):
    mem, entry = load_and_validate_elf(path, target)
    if target == "x86_64-linux":
        r = subprocess.run([path], capture_output=True, timeout=10)
        return r.returncode, r.stdout, r.stderr
    if target == "aarch64-linux":
        return run_aarch64(mem, entry)
    if target == "riscv64-linux":
        return run_riscv(mem, entry, xlen=64)
    if target == "riscv32-linux":
        return run_riscv(mem, entry, xlen=32)
    if target == "arm32-linux":
        return run_arm32(mem, entry)
    if target == "x86-linux":
        return run_x86_32(mem, entry)
    raise ValueError(target)


def main():
    tmp = tempfile.mkdtemp(prefix="sub_all_arches_")
    try:
        sha_path = os.path.join(tmp, "test_sha256.sb")
        with open(sha_path, "w") as f:
            f.write(SHA256_TEST)

        cases = [(rel, os.path.join(ROOT, rel)) for rel in TEST_CASES]
        cases.append(("sha256_vectors.sb", sha_path))

        # Reference output from subi
        refs = {}
        for label, src in cases:
            r = subprocess.run([SUBI, src], capture_output=True, timeout=15)
            if r.returncode != 0:
                print(f"FAIL subi reference on {label}: {r.stderr.decode(errors='replace')}")
                return 1
            refs[label] = (r.returncode, r.stdout)

        no_gcc_env = {"PATH": "/nonexistent"}
        total = 0
        failures = []

        for arch in ARCHES:
            arch_ok = 0
            for label, src in cases:
                total += 1
                out_bin = os.path.join(tmp, f"{arch}_{os.path.basename(label)}.bin")
                c = subprocess.run(
                    [SUBC, src, "--target", arch, "-o", out_bin],
                    env=no_gcc_env, capture_output=True, timeout=15,
                )
                if c.returncode != 0:
                    msg = (c.stdout + c.stderr).decode(errors="replace").strip()
                    failures.append(f"[{arch}] COMPILE FAIL {label}: {msg}")
                    print(f"  FAIL [{arch:13s}] compile {label}: {msg}")
                    continue
                try:
                    rc, out, err = execute_binary(out_bin, arch)
                except Exception as e:
                    failures.append(f"[{arch}] EXEC FAIL {label}: {e}")
                    print(f"  FAIL [{arch:13s}] exec    {label}: {e}")
                    continue

                exp_rc, exp_out = refs[label]
                if rc != exp_rc or out != exp_out:
                    failures.append(
                        f"[{arch}] OUTPUT MISMATCH {label}: rc={rc} (exp {exp_rc})\n"
                        f"  got: {out[:200]!r}\n  exp: {exp_out[:200]!r}"
                    )
                    print(f"  FAIL [{arch:13s}] output  {label}: got={out[:80]!r} exp={exp_out[:80]!r}")
                    continue
                arch_ok += 1

            print(f"  OK   [{arch:13s}] {arch_ok}/{len(cases)} programs compiled (zero GCC) & verified byte-for-byte")

        print("=" * 68)
        if failures:
            print(f"FAILED {len(failures)}/{total} checks across {len(ARCHES)} CPU architectures.")
            return 1
        print(f"ALL {total}/{total} checks PASSED across all {len(ARCHES)} CPU architectures with ZERO GCC!")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
