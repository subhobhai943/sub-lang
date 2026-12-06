/* ========================================
   SUB Language - Standalone PE32+ (Windows x86-64 .exe) Writer
   ----------------------------------------
   Emits a self-contained, ASLR + DEP compliant 64-bit Windows Console
   Executable (.exe) directly from machine code with ZERO external linker,
   assembler, MinGW, MSVC, or GCC dependency.

   Links exclusively against kernel32.dll (guaranteed present on every
   Windows x64 installation).

   Sections:
     .text   (RVA 0x1000)       R|X   entry stub + runtime + user code + rodata
     .idata  (page-aligned)     R|W   Import Directory + ILT + IAT (kernel32.dll)
     .bss    (page-aligned)     R|W   heap pointers, handles, scratch, 4096 globals
     .reloc  (page-aligned)     R|D   IMAGE_REL_BASED_DIR64 base relocations (ASLR)
   ======================================== */

#ifndef SUB_PE64_H
#define SUB_PE64_H

#include "x64.h"
#include <stddef.h>
#include <stdint.h>

/* Fixed virtual addresses relative to .bss base on Windows PE32+.
   Must stay consistent with X64_G_* offsets on Linux. */
#define WIN_BSS_HEAPPTR   0x0000u   /* current bump pointer (from VirtualAlloc) */
#define WIN_BSS_HEAPEND   0x0008u   /* end of current VirtualAlloc region       */
#define WIN_BSS_STDOUT    0x0010u   /* HANDLE from GetStdHandle(-11)            */
#define WIN_BSS_STDERR    0x0018u   /* HANDLE from GetStdHandle(-12)            */
#define WIN_BSS_STDIN     0x0020u   /* HANDLE from GetStdHandle(-10)            */
#define WIN_BSS_SCRATCH   0x0040u   /* 256-byte scratch buffer                  */
#define WIN_BSS_GLOBALS   0x0400u   /* 4096 * 8 = 32 KB SUB globals             */
#define WIN_BSS_SIZE      0x10000u  /* 64 KB static BSS section                 */

/* Initial VirtualAlloc heap chunk size (64 MB; grows on demand in RT_ALLOC). */
#define WIN_HEAP_CHUNK_SIZE (64u * 1024u * 1024u)

/* Imported kernel32.dll Win32 API indices */
typedef enum {
    WIN_EXIT_PROCESS = 0,
    WIN_GET_STD_HANDLE,
    WIN_WRITE_FILE,
    WIN_READ_FILE,
    WIN_VIRTUAL_ALLOC,
    WIN_CREATE_FILE_A,
    WIN_CLOSE_HANDLE,
    WIN_GET_FILE_SIZE_EX,
    WIN_GET_FILE_ATTRIBUTES_A,
    WIN_CREATE_DIRECTORY_A,
    WIN_DELETE_FILE_A,
    WIN_MOVE_FILE_EX_A,
    WIN_GET_COMMAND_LINE_A,
    WIN_GET_ENVIRONMENT_VARIABLE_A,
    WIN_SET_CONSOLE_OUTPUT_CP,
    WIN_API_COUNT
} WinApiId;

typedef struct {
    size_t site;   /* offset in text of the 8-byte imm64 to patch */
    size_t off;    /* offset within rodata (for dfix) or .bss (for bfix) */
} PeAddrFix;

typedef struct {
    size_t site;   /* offset in text of the 4-byte RIP-relative disp32 in FF 15 */
    int    id;     /* WinApiId */
} PeIatFix;

/* Patch dfix, bfix, and winfix directly inside `text`, build .idata and .reloc,
   and write a complete PE32+ x86-64 executable to `path`.
   Returns 0 on success, -1 on I/O error. */
int pe64_write(const char *path, Buf *text, size_t entry_off,
               size_t rodata_off,
               const PeAddrFix *dfix, int dfix_n,
               const PeAddrFix *bfix, int bfix_n,
               const PeIatFix *winfix, int winfix_n);

#endif /* SUB_PE64_H */
