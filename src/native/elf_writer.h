/* ========================================
   SUB Language - Unified Static ELF64 / ELF32 Writer
   Supports x86-64, AArch64, ARM32 (EABI5), RISC-V 64, RISC-V 32, and x86-32.
   Produces standalone static executables with zero dynamic dependencies.
   ======================================== */

#ifndef SUB_ELF_WRITER_H
#define SUB_ELF_WRITER_H

#include "x64.h"
#include <stddef.h>
#include <stdint.h>

/* ELF machine constants */
#define SUB_EM_386      3
#define SUB_EM_ARM      40
#define SUB_EM_X86_64   62
#define SUB_EM_AARCH64  183
#define SUB_EM_RISCV    243

/* ELF architecture flags */
#define SUB_EF_ARM_EABI_VER5        0x05000000u
#define SUB_EF_ARM_ABI_FLOAT_HARD   0x00000400u
#define SUB_EF_RISCV_FLOAT_ABI_DBL  0x00000004u

/* Header offsets where emitted code begins */
size_t elf_text_offset_64(void);
size_t elf_text_offset_32(void);
size_t elf_text_offset_64_android(void);
size_t elf_text_offset_32_android(void);

/* Write a static ELF64 executable (two PT_LOAD segments: R|X text, R|W BSS). */
int elf_write_64(const char *path, const Buf *text, size_t entry_off,
                 uint16_t e_machine, uint32_t e_flags,
                 uint64_t text_base, uint64_t bss_base, uint64_t bss_size);

/* Android 15+ 16KB-aligned static ELF64 executable with non-exec PT_GNU_STACK. */
int elf_write_64_android(const char *path, const Buf *text, size_t entry_off,
                         uint16_t e_machine, uint32_t e_flags,
                         uint64_t text_base, uint64_t bss_base, uint64_t bss_size);

/* Write a static ELF32 executable (two PT_LOAD segments: R|X text, R|W BSS). */
int elf_write_32(const char *path, const Buf *text, size_t entry_off,
                 uint16_t e_machine, uint32_t e_flags,
                 uint32_t text_base, uint32_t bss_base, uint32_t bss_size);

/* Android 15+ 16KB-aligned static ELF32 executable with non-exec PT_GNU_STACK. */
int elf_write_32_android(const char *path, const Buf *text, size_t entry_off,
                         uint16_t e_machine, uint32_t e_flags,
                         uint32_t text_base, uint32_t bss_base, uint32_t bss_size);

#endif /* SUB_ELF_WRITER_H */
