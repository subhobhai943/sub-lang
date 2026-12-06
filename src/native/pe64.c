/* ========================================
   SUB Language - Standalone PE32+ (Windows x86-64 .exe) Writer
   ======================================== */

#include "pe64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PE_IMAGE_BASE        0x0000000140000000ULL
#define PE_SECTION_ALIGN     0x1000u
#define PE_FILE_ALIGN        0x200u
#define PE_HEADERS_SIZE      0x400u
#define PE_TEXT_RVA          0x1000u

/* Section characteristics */
#define SCN_CNT_CODE         0x00000020u
#define SCN_CNT_INIT_DATA    0x00000040u
#define SCN_CNT_UNINIT_DATA  0x00000080u
#define SCN_MEM_DISCARDABLE  0x02000000u
#define SCN_MEM_EXECUTE      0x20000000u
#define SCN_MEM_READ         0x40000000u
#define SCN_MEM_WRITE        0x80000000u

static const char *WIN_API_NAMES[WIN_API_COUNT] = {
    "ExitProcess",
    "GetStdHandle",
    "WriteFile",
    "ReadFile",
    "VirtualAlloc",
    "CreateFileA",
    "CloseHandle",
    "GetFileSizeEx",
    "GetFileAttributesA",
    "CreateDirectoryA",
    "DeleteFileA",
    "MoveFileExA",
    "GetCommandLineA",
    "GetEnvironmentVariableA",
    "SetConsoleOutputCP",
};

static uint32_t align_up(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static void put_sec_hdr(Buf *out, const char *name,
                        uint32_t vsize, uint32_t rva,
                        uint32_t raw_size, uint32_t raw_ptr,
                        uint32_t chars) {
    uint8_t nm[8] = {0};
    for (int i = 0; i < 8 && name[i]; i++) nm[i] = (uint8_t)name[i];
    buf_bytes(out, nm, 8);
    buf_u32(out, vsize);
    buf_u32(out, rva);
    buf_u32(out, raw_size);
    buf_u32(out, raw_ptr);
    buf_u32(out, 0); /* PointerToRelocations */
    buf_u32(out, 0); /* PointerToLinenumbers */
    buf_u16(out, 0); /* NumberOfRelocations */
    buf_u16(out, 0); /* NumberOfLinenumbers */
    buf_u32(out, chars);
}

/* Build .idata section (Import Directory Table + ILT + IAT + Hint/Name Table)
   targeting kernel32.dll. Returns IAT byte offset within idata. */
static uint32_t build_idata(Buf *idata, uint32_t idata_rva) {
    const uint32_t idt_size = 40u; /* 1 descriptor + 1 null descriptor */
    const uint32_t tbl_entries = (uint32_t)(WIN_API_COUNT + 1);
    const uint32_t ilt_off = idt_size;
    const uint32_t iat_off = ilt_off + tbl_entries * 8u;
    const uint32_t strings_off = iat_off + tbl_entries * 8u;

    /* Reserve header + ILT + IAT */
    buf_zero(idata, strings_off);

    /* DLL name */
    uint32_t dll_name_off = (uint32_t)idata->len;
    const char *dll = "kernel32.dll";
    buf_bytes(idata, dll, strlen(dll) + 1);
    if (idata->len & 1u) buf_u8(idata, 0);

    /* Hint/Name table entries */
    uint32_t hn_off[WIN_API_COUNT];
    for (int i = 0; i < WIN_API_COUNT; i++) {
        hn_off[i] = (uint32_t)idata->len;
        buf_u16(idata, 0); /* Hint */
        buf_bytes(idata, WIN_API_NAMES[i], strlen(WIN_API_NAMES[i]) + 1);
        if (idata->len & 1u) buf_u8(idata, 0);
    }

    /* Fill Import Directory Entry 0 (20 bytes at offset 0) */
    uint32_t ilt_rva = idata_rva + ilt_off;
    uint32_t iat_rva = idata_rva + iat_off;
    uint32_t dll_rva = idata_rva + dll_name_off;
    memcpy(idata->data + 0,  &ilt_rva, 4); /* OriginalFirstThunk */
    /* TimeDateStamp (4) = 0, ForwarderChain (8) = 0 */
    memcpy(idata->data + 12, &dll_rva, 4); /* Name */
    memcpy(idata->data + 16, &iat_rva, 4); /* FirstThunk */

    /* Fill both ILT and IAT with 64-bit RVAs to Hint/Name entries */
    for (int i = 0; i < WIN_API_COUNT; i++) {
        uint64_t rva = (uint64_t)(idata_rva + hn_off[i]);
        memcpy(idata->data + ilt_off + (size_t)i * 8u, &rva, 8);
        memcpy(idata->data + iat_off + (size_t)i * 8u, &rva, 8);
    }
    return iat_off;
}

/* Build .reloc section containing IMAGE_REL_BASED_DIR64 entries for all
   64-bit absolute immediates in .text. */
static void build_reloc(Buf *reloc,
                        const PeAddrFix *dfix, int dfix_n,
                        const PeAddrFix *bfix, int bfix_n) {
    int total = dfix_n + bfix_n;
    if (total <= 0) {
        /* Emit one empty 8-byte relocation block so the section is non-empty */
        buf_u32(reloc, PE_TEXT_RVA);
        buf_u32(reloc, 8u);
        return;
    }

    uint32_t *rvas = malloc((size_t)total * sizeof(uint32_t));
    if (!rvas) abort();
    int k = 0;
    for (int i = 0; i < dfix_n; i++)
        rvas[k++] = PE_TEXT_RVA + (uint32_t)dfix[i].site;
    for (int i = 0; i < bfix_n; i++)
        rvas[k++] = PE_TEXT_RVA + (uint32_t)bfix[i].site;

    qsort(rvas, (size_t)total, sizeof(uint32_t), cmp_u32);

    /* Deduplicate (defensive) and group into 4 KB page blocks */
    int i = 0;
    while (i < total) {
        uint32_t page = rvas[i] & ~0xFFFu;
        int j = i;
        while (j < total && (rvas[j] & ~0xFFFu) == page) j++;

        int count = 0;
        for (int m = i; m < j; m++) {
            if (m > i && rvas[m] == rvas[m - 1]) continue;
            count++;
        }
        int padded = (count & 1) ? (count + 1) : count;
        uint32_t block_size = 8u + (uint32_t)padded * 2u;

        buf_u32(reloc, page);
        buf_u32(reloc, block_size);
        for (int m = i; m < j; m++) {
            if (m > i && rvas[m] == rvas[m - 1]) continue;
            /* IMAGE_REL_BASED_DIR64 = 10 */
            uint16_t entry = (uint16_t)((10u << 12) | (rvas[m] & 0xFFFu));
            buf_u16(reloc, entry);
        }
        if (count & 1) buf_u16(reloc, 0); /* IMAGE_REL_BASED_ABSOLUTE pad */
        i = j;
    }
    free(rvas);
}

int pe64_write(const char *path, Buf *text, size_t entry_off,
               size_t rodata_off,
               const PeAddrFix *dfix, int dfix_n,
               const PeAddrFix *bfix, int bfix_n,
               const PeIatFix *winfix, int winfix_n) {
    /* 1. Compute contiguous virtual section layout */
    uint32_t text_vsize  = (uint32_t)text->len;
    uint32_t text_rsize  = align_up(text_vsize ? text_vsize : 1u, PE_FILE_ALIGN);
    uint32_t text_rva    = PE_TEXT_RVA;
    uint32_t text_raw    = PE_HEADERS_SIZE;

    uint32_t idata_rva   = align_up(text_rva + (text_vsize ? text_vsize : 1u), PE_SECTION_ALIGN);
    Buf idata;
    buf_init(&idata);
    uint32_t iat_off     = build_idata(&idata, idata_rva);
    uint32_t idata_vsize = (uint32_t)idata.len;
    uint32_t idata_rsize = align_up(idata_vsize, PE_FILE_ALIGN);
    uint32_t idata_raw   = text_raw + text_rsize;

    uint32_t bss_rva     = align_up(idata_rva + idata_vsize, PE_SECTION_ALIGN);
    uint32_t bss_vsize   = WIN_BSS_SIZE;

    uint32_t reloc_rva   = align_up(bss_rva + bss_vsize, PE_SECTION_ALIGN);
    Buf reloc;
    buf_init(&reloc);
    build_reloc(&reloc, dfix, dfix_n, bfix, bfix_n);
    uint32_t reloc_vsize = (uint32_t)reloc.len;
    uint32_t reloc_rsize = align_up(reloc_vsize, PE_FILE_ALIGN);
    uint32_t reloc_raw   = idata_raw + idata_rsize;

    uint32_t size_of_image = align_up(reloc_rva + reloc_vsize, PE_SECTION_ALIGN);

    /* 2. Patch .text fixups (rodata addresses, .bss addresses, and IAT RIP-rel32 calls) */
    uint64_t rodata_va = PE_IMAGE_BASE + (uint64_t)text_rva + (uint64_t)rodata_off;
    for (int i = 0; i < dfix_n; i++) {
        uint64_t addr = rodata_va + (uint64_t)dfix[i].off;
        memcpy(text->data + dfix[i].site, &addr, 8);
    }

    uint64_t bss_va = PE_IMAGE_BASE + (uint64_t)bss_rva;
    for (int i = 0; i < bfix_n; i++) {
        uint64_t addr = bss_va + (uint64_t)bfix[i].off;
        memcpy(text->data + bfix[i].site, &addr, 8);
    }

    uint32_t iat_rva = idata_rva + iat_off;
    for (int i = 0; i < winfix_n; i++) {
        uint32_t target_rva = iat_rva + (uint32_t)winfix[i].id * 8u;
        uint32_t next_rip   = text_rva + (uint32_t)winfix[i].site + 4u;
        int32_t  disp       = (int32_t)(target_rva - next_rip);
        memcpy(text->data + winfix[i].site, &disp, 4);
    }

    /* 3. Emit complete PE32+ file */
    Buf out;
    buf_init(&out);

    /* DOS Header (64 bytes) + 64-byte DOS stub -> PE signature at 0x80 */
    buf_u8(&out, 'M'); buf_u8(&out, 'Z');
    buf_u16(&out, 0x0090); /* e_cblp */
    buf_u16(&out, 0x0003); /* e_cp */
    buf_zero(&out, 54);    /* offset 6..59 */
    buf_u32(&out, 0x80u);  /* e_lfanew = 0x80 */
    buf_zero(&out, 64);    /* 0x40..0x7F */

    /* PE Signature (0x80) */
    buf_u8(&out, 'P'); buf_u8(&out, 'E'); buf_u8(&out, 0); buf_u8(&out, 0);

    /* COFF File Header (20 bytes, 0x84..0x97) */
    buf_u16(&out, 0x8664); /* Machine = IMAGE_FILE_MACHINE_AMD64 */
    buf_u16(&out, 4);      /* NumberOfSections (.text, .idata, .bss, .reloc) */
    buf_u32(&out, 0);      /* TimeDateStamp */
    buf_u32(&out, 0);      /* PointerToSymbolTable */
    buf_u32(&out, 0);      /* NumberOfSymbols */
    buf_u16(&out, 240);    /* SizeOfOptionalHeader (PE32+ with 16 dirs) */
    buf_u16(&out, 0x0022); /* EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE */

    /* Optional Header PE32+ (240 bytes, 0x98..0x187) */
    buf_u16(&out, 0x020B); /* Magic = PE32+ */
    buf_u8(&out, 1);       /* MajorLinkerVersion */
    buf_u8(&out, 0);       /* MinorLinkerVersion */
    buf_u32(&out, text_rsize);
    buf_u32(&out, idata_rsize + reloc_rsize);
    buf_u32(&out, bss_vsize);
    buf_u32(&out, text_rva + (uint32_t)entry_off); /* AddressOfEntryPoint */
    buf_u32(&out, text_rva);                       /* BaseOfCode */
    buf_u64(&out, PE_IMAGE_BASE);                  /* ImageBase */
    buf_u32(&out, PE_SECTION_ALIGN);               /* SectionAlignment */
    buf_u32(&out, PE_FILE_ALIGN);                  /* FileAlignment */
    buf_u16(&out, 6); buf_u16(&out, 0);            /* OS Version 6.0 */
    buf_u16(&out, 1); buf_u16(&out, 0);            /* Image Version 1.0 */
    buf_u16(&out, 6); buf_u16(&out, 0);            /* Subsystem Version 6.0 */
    buf_u32(&out, 0);                              /* Win32VersionValue */
    buf_u32(&out, size_of_image);                  /* SizeOfImage */
    buf_u32(&out, PE_HEADERS_SIZE);                /* SizeOfHeaders */
    buf_u32(&out, 0);                              /* CheckSum */
    buf_u16(&out, 3);                              /* IMAGE_SUBSYSTEM_WINDOWS_CUI */
    buf_u16(&out, 0x8160);                         /* HIGH_ENTROPY_VA|DYNAMIC_BASE|NX_COMPAT|TSA */
    buf_u64(&out, 0x00800000ULL);                  /* SizeOfStackReserve (8 MB) */
    buf_u64(&out, 0x00010000ULL);                  /* SizeOfStackCommit (64 KB) */
    buf_u64(&out, 0x00100000ULL);                  /* SizeOfHeapReserve (1 MB) */
    buf_u64(&out, 0x00010000ULL);                  /* SizeOfHeapCommit (64 KB) */
    buf_u32(&out, 0);                              /* LoaderFlags */
    buf_u32(&out, 16);                             /* NumberOfRvaAndSizes */

    /* 16 Data Directories (128 bytes) */
    for (int d = 0; d < 16; d++) {
        if (d == 1) { /* Import Table */
            buf_u32(&out, idata_rva);
            buf_u32(&out, 40u);
        } else if (d == 5) { /* Base Relocation Table */
            buf_u32(&out, reloc_rva);
            buf_u32(&out, reloc_vsize);
        } else if (d == 12) { /* IAT */
            buf_u32(&out, iat_rva);
            buf_u32(&out, (uint32_t)(WIN_API_COUNT + 1) * 8u);
        } else {
            buf_u32(&out, 0);
            buf_u32(&out, 0);
        }
    }

    /* Section Table (4 * 40 = 160 bytes) */
    put_sec_hdr(&out, ".text",  text_vsize,  text_rva,  text_rsize,  text_raw,
                SCN_CNT_CODE | SCN_MEM_EXECUTE | SCN_MEM_READ);
    put_sec_hdr(&out, ".idata", idata_vsize, idata_rva, idata_rsize, idata_raw,
                SCN_CNT_INIT_DATA | SCN_MEM_READ | SCN_MEM_WRITE);
    put_sec_hdr(&out, ".bss",   bss_vsize,   bss_rva,   0,           0,
                SCN_CNT_UNINIT_DATA | SCN_MEM_READ | SCN_MEM_WRITE);
    put_sec_hdr(&out, ".reloc", reloc_vsize, reloc_rva, reloc_rsize, reloc_raw,
                SCN_CNT_INIT_DATA | SCN_MEM_DISCARDABLE | SCN_MEM_READ);

    /* Pad headers to PE_HEADERS_SIZE */
    if (out.len < PE_HEADERS_SIZE) buf_zero(&out, PE_HEADERS_SIZE - out.len);

    /* .text raw data */
    buf_bytes(&out, text->data, text->len);
    if (text->len < text_rsize) buf_zero(&out, text_rsize - text->len);

    /* .idata raw data */
    buf_bytes(&out, idata.data, idata.len);
    if (idata.len < idata_rsize) buf_zero(&out, idata_rsize - idata.len);

    /* .bss has SizeOfRawData = 0 (not present on disk) */

    /* .reloc raw data */
    buf_bytes(&out, reloc.data, reloc.len);
    if (reloc.len < reloc_rsize) buf_zero(&out, reloc_rsize - reloc.len);

    buf_free(&idata);
    buf_free(&reloc);

    FILE *f = fopen(path, "wb");
    if (!f) { buf_free(&out); return -1; }
    size_t wrote = fwrite(out.data, 1, out.len, f);
    int closed_ok = (fclose(f) == 0);
    size_t total = out.len;
    buf_free(&out);
    return (wrote == total && closed_ok) ? 0 : -1;
}
