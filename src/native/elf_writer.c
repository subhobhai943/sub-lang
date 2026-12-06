/* ========================================
   SUB Language - Unified Static ELF64 / ELF32 Writer
   ======================================== */

#include "elf_writer.h"
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#endif

#define PT_LOAD      1u
#define PT_GNU_STACK 0x6474e551u
#define PF_X         1u
#define PF_W         2u
#define PF_R         4u

/* ELF64 header layout:
   Linux:   64-byte Ehdr + 2 * 56-byte Phdr = 176 bytes (0xB0, 16-byte aligned)
   Android: 64-byte Ehdr + 3 * 56-byte Phdr = 232 bytes -> padded to 240 (0xF0) */
#define EHDR64_SIZE         64u
#define PHDR64_SIZE         56u
#define PHDR_COUNT          2u
#define PHDR_COUNT_ANDROID  3u
#define HDR64_TOTAL         (EHDR64_SIZE + PHDR64_SIZE * PHDR_COUNT)
#define HDR64_ANDROID_TOTAL 240u

/* ELF32 header layout:
   Linux:   52-byte Ehdr + 2 * 32-byte Phdr = 116 bytes -> padded to 128 (0x80)
   Android: 52-byte Ehdr + 3 * 32-byte Phdr = 148 bytes -> padded to 160 (0xA0) */
#define EHDR32_SIZE         52u
#define PHDR32_SIZE         32u
#define HDR32_TOTAL         128u
#define HDR32_ANDROID_TOTAL 160u

size_t elf_text_offset_64(void)         { return HDR64_TOTAL; }
size_t elf_text_offset_32(void)         { return HDR32_TOTAL; }
size_t elf_text_offset_64_android(void) { return HDR64_ANDROID_TOTAL; }
size_t elf_text_offset_32_android(void) { return HDR32_ANDROID_TOTAL; }

static void put_phdr64(Buf *out, uint32_t type, uint32_t flags,
                       uint64_t offset, uint64_t vaddr,
                       uint64_t filesz, uint64_t memsz, uint64_t align) {
    buf_u32(out, type);
    buf_u32(out, flags);
    buf_u64(out, offset);
    buf_u64(out, vaddr);
    buf_u64(out, vaddr);
    buf_u64(out, filesz);
    buf_u64(out, memsz);
    buf_u64(out, align);
}

static void put_phdr32(Buf *out, uint32_t type, uint32_t offset,
                       uint32_t vaddr, uint32_t filesz, uint32_t memsz,
                       uint32_t flags, uint32_t align) {
    buf_u32(out, type);
    buf_u32(out, offset);
    buf_u32(out, vaddr);
    buf_u32(out, vaddr);
    buf_u32(out, filesz);
    buf_u32(out, memsz);
    buf_u32(out, flags);
    buf_u32(out, align);
}

static int flush_exec_file(const char *path, const Buf *out) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t wrote = fwrite(out->data, 1, out->len, f);
    int closed_ok = (fclose(f) == 0);
    if (wrote != out->len || !closed_ok) return -1;
#ifndef _WIN32
    if (chmod(path, 0755) != 0) return -1;
#endif
    return 0;
}

static int elf_write_64_impl(const char *path, const Buf *text, size_t entry_off,
                             uint16_t e_machine, uint32_t e_flags,
                             uint64_t text_base, uint64_t bss_base, uint64_t bss_size,
                             int android) {
    Buf out;
    buf_init(&out);

    uint16_t phnum   = android ? PHDR_COUNT_ANDROID  : PHDR_COUNT;
    size_t   hdr_len = android ? HDR64_ANDROID_TOTAL : HDR64_TOTAL;
    uint64_t align   = android ? 0x4000ULL           : 0x1000ULL;
    uint64_t entry   = text_base + hdr_len + entry_off;
    static const uint8_t ident[16] = {
        0x7F, 'E', 'L', 'F',
        2, /* ELFCLASS64 */
        1, /* ELFDATA2LSB */
        1, /* EV_CURRENT */
        0, /* ELFOSABI_SYSV */
        0, 0, 0, 0, 0, 0, 0, 0
    };
    buf_bytes(&out, ident, 16);
    buf_u16(&out, 2);             /* ET_EXEC */
    buf_u16(&out, e_machine);
    buf_u32(&out, 1);             /* EV_CURRENT */
    buf_u64(&out, entry);
    buf_u64(&out, EHDR64_SIZE);   /* e_phoff */
    buf_u64(&out, 0);             /* e_shoff */
    buf_u32(&out, e_flags);
    buf_u16(&out, EHDR64_SIZE);
    buf_u16(&out, PHDR64_SIZE);
    buf_u16(&out, phnum);
    buf_u16(&out, 64);            /* e_shentsize */
    buf_u16(&out, 0);             /* e_shnum */
    buf_u16(&out, 0);             /* e_shstrndx */

    uint64_t text_filesz = hdr_len + text->len;
    put_phdr64(&out, PT_LOAD, PF_R | PF_X,
               0, text_base, text_filesz, text_filesz, align);
    put_phdr64(&out, PT_LOAD, PF_R | PF_W,
               0, bss_base, 0, bss_size, align);
    if (android) {
        put_phdr64(&out, PT_GNU_STACK, PF_R | PF_W, 0, 0, 0, 0, 16);
        while (out.len < hdr_len) buf_u8(&out, 0);
    }

    buf_bytes(&out, text->data, text->len);

    int rc = flush_exec_file(path, &out);
    buf_free(&out);
    return rc;
}

int elf_write_64(const char *path, const Buf *text, size_t entry_off,
                 uint16_t e_machine, uint32_t e_flags,
                 uint64_t text_base, uint64_t bss_base, uint64_t bss_size) {
    return elf_write_64_impl(path, text, entry_off, e_machine, e_flags,
                             text_base, bss_base, bss_size, 0);
}

int elf_write_64_android(const char *path, const Buf *text, size_t entry_off,
                         uint16_t e_machine, uint32_t e_flags,
                         uint64_t text_base, uint64_t bss_base, uint64_t bss_size) {
    return elf_write_64_impl(path, text, entry_off, e_machine, e_flags,
                             text_base, bss_base, bss_size, 1);
}

static int elf_write_32_impl(const char *path, const Buf *text, size_t entry_off,
                             uint16_t e_machine, uint32_t e_flags,
                             uint32_t text_base, uint32_t bss_base, uint32_t bss_size,
                             int android) {
    Buf out;
    buf_init(&out);

    uint16_t phnum   = android ? PHDR_COUNT_ANDROID  : PHDR_COUNT;
    uint32_t hdr_len = android ? HDR32_ANDROID_TOTAL : HDR32_TOTAL;
    uint32_t align   = android ? 0x4000u             : 0x1000u;
    uint32_t entry   = text_base + hdr_len + (uint32_t)entry_off;
    static const uint8_t ident[16] = {
        0x7F, 'E', 'L', 'F',
        1, /* ELFCLASS32 */
        1, /* ELFDATA2LSB */
        1, /* EV_CURRENT */
        0, /* ELFOSABI_SYSV */
        0, 0, 0, 0, 0, 0, 0, 0
    };
    buf_bytes(&out, ident, 16);
    buf_u16(&out, 2);             /* ET_EXEC */
    buf_u16(&out, e_machine);
    buf_u32(&out, 1);             /* EV_CURRENT */
    buf_u32(&out, entry);
    buf_u32(&out, EHDR32_SIZE);   /* e_phoff */
    buf_u32(&out, 0);             /* e_shoff */
    buf_u32(&out, e_flags);
    buf_u16(&out, EHDR32_SIZE);
    buf_u16(&out, PHDR32_SIZE);
    buf_u16(&out, phnum);
    buf_u16(&out, 40);            /* e_shentsize */
    buf_u16(&out, 0);             /* e_shnum */
    buf_u16(&out, 0);             /* e_shstrndx */

    uint32_t text_filesz = hdr_len + (uint32_t)text->len;
    put_phdr32(&out, PT_LOAD, 0, text_base, text_filesz, text_filesz,
               PF_R | PF_X, align);
    put_phdr32(&out, PT_LOAD, 0, bss_base, 0, bss_size,
               PF_R | PF_W, align);
    if (android) {
        put_phdr32(&out, PT_GNU_STACK, 0, 0, 0, 0, PF_R | PF_W, 16);
    }

    while (out.len < hdr_len) buf_u8(&out, 0);
    buf_bytes(&out, text->data, text->len);

    int rc = flush_exec_file(path, &out);
    buf_free(&out);
    return rc;
}

int elf_write_32(const char *path, const Buf *text, size_t entry_off,
                 uint16_t e_machine, uint32_t e_flags,
                 uint32_t text_base, uint32_t bss_base, uint32_t bss_size) {
    return elf_write_32_impl(path, text, entry_off, e_machine, e_flags,
                             text_base, bss_base, bss_size, 0);
}

int elf_write_32_android(const char *path, const Buf *text, size_t entry_off,
                         uint16_t e_machine, uint32_t e_flags,
                         uint32_t text_base, uint32_t bss_base, uint32_t bss_size) {
    return elf_write_32_impl(path, text, entry_off, e_machine, e_flags,
                             text_base, bss_base, bss_size, 1);
}
