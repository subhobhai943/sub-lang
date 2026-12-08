#define _GNU_SOURCE
/* ========================================
   SUB Language - Native Windows x86-64 Runtime (kernel32.dll via PE32+ IAT)
   ----------------------------------------
   Emits the OS-facing runtime routines for x86_64-windows PE32+ executables.
   All pure compute/string/array/object/math/SHA-256 routines are shared with
   x64_runtime.c unchanged.

   Every Win32 API call follows the Microsoft x64 ABI:
     - Arguments in RCX, RDX, R8, R9, then [RSP+32], [RSP+40], [RSP+48]...
     - 32-byte shadow space reserved by caller at [RSP+0..31]
     - RSP is 16-byte aligned immediately before every CALL [RIP + iat]
     - RBX, RBP, RDI, RSI, R12-R15 are callee-saved by Win32 APIs.
   ======================================== */

#include "x64_internal.h"
#include "pe64.h"

#define T (&c->text)

static void here(NCtx *c, size_t site) { e_patch_rel32(T, site, c->text.len); }

/* ----------------------------------------------------------------
   WIN RT_ALLOC - bump allocator backed by VirtualAlloc chunks
   ---------------------------------------------------------------- */
void emit_win_alloc(NCtx *c) {
    /* Fast path: bump pointer inside current VirtualAlloc chunk */
    e_mov_r_r(T, RCX, RDI);
    e_test_r_r(T, RCX, RCX);
    size_t nonzero = e_jcc(T, CC_NE);
    e_mov_r_imm(T, RCX, 16);
    here(c, nonzero);
    e_add_r_imm(T, RCX, 15);
    e_and_r_imm(T, RCX, -16);

    nc_load_bss(c, R11, WIN_BSS_HEAPPTR);
    e_mov_r_mem(T, RAX, R11, 0);          /* ptr = HEAPPTR */
    e_mov_r_r(T, RDX, RAX);
    e_add_r_r(T, RDX, RCX);               /* new_ptr = ptr + aligned_size */
    e_mov_r_mem(T, R10, R11, 8);          /* end = HEAPEND */
    e_cmp_r_r(T, RDX, R10);
    size_t slow = e_jcc(T, CC_A);         /* unsigned > -> allocate new chunk */
    e_mov_mem_r(T, R11, 0, RDX);
    e_ret(T);

    /* Slow path: allocate a new >=64MB chunk via VirtualAlloc */
    here(c, slow);
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_push(T, R12);
    e_push(T, R13);
    e_and_r_imm(T, RSP, -16);             /* guarantee 16-byte alignment */
    e_sub_r_imm(T, RSP, 48);              /* 32B shadow + scratch */

    e_mov_r_r(T, R12, RCX);               /* R12 = aligned_size */
    e_mov_r_imm(T, R13, WIN_HEAP_CHUNK_SIZE);
    e_cmp_r_r(T, R12, R13);
    size_t use_default = e_jcc(T, CC_BE);
    e_mov_r_r(T, R13, R12);
    e_add_r_imm(T, R13, 4095);
    e_and_r_imm(T, R13, -4096);
    here(c, use_default);

    /* VirtualAlloc(NULL, R13, MEM_COMMIT|MEM_RESERVE (0x3000), PAGE_READWRITE (0x04)) */
    e_xor_r_r(T, RCX, RCX);
    e_mov_r_r(T, RDX, R13);
    e_mov_r_imm(T, R8, 0x3000);
    e_mov_r_imm(T, R9, 0x04);
    nc_call_win(c, WIN_VIRTUAL_ALLOC);

    e_test_r_r(T, RAX, RAX);
    size_t alloc_ok = e_jcc(T, CC_NE);
    e_mov_r_imm(T, RCX, 70);
    nc_call_win(c, WIN_EXIT_PROCESS);
    here(c, alloc_ok);

    nc_load_bss(c, R11, WIN_BSS_HEAPPTR);
    e_mov_r_r(T, RDX, RAX);
    e_add_r_r(T, RDX, R12);
    e_mov_mem_r(T, R11, 0, RDX);          /* HEAPPTR = base + aligned_size */
    e_mov_r_r(T, RDX, RAX);
    e_add_r_r(T, RDX, R13);
    e_mov_mem_r(T, R11, 8, RDX);          /* HEAPEND = base + chunk_size */

    e_lea_r_mem(T, RSP, RBP, -16);
    e_pop(T, R13);
    e_pop(T, R12);
    e_pop(T, RBP);
    e_ret(T);
}

/* ----------------------------------------------------------------
   WIN RT_WRITE / RT_EWRITE
   ---------------------------------------------------------------- */
static void emit_win_write_handle(NCtx *c, size_t bss_handle_off) {
    /* rdi = ptr, rsi = len */
    e_test_r_r(T, RSI, RSI);
    size_t non_empty = e_jcc(T, CC_G);
    e_ret(T);
    here(c, non_empty);

    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_push(T, R12);
    e_push(T, R13);
    e_and_r_imm(T, RSP, -16);
    e_sub_r_imm(T, RSP, 64);              /* 16B aligned; [rsp+32]=5th arg, [rsp+48]=written */

    e_mov_r_r(T, R12, RDI);               /* ptr */
    e_mov_r_r(T, R13, RSI);               /* remaining */

    size_t loop = T->len;
    e_test_r_r(T, R13, R13);
    size_t done = e_jcc(T, CC_LE);

    nc_load_bss(c, R11, bss_handle_off);
    e_mov_r_mem(T, RCX, R11, 0);          /* hFile */
    e_mov_r_r(T, RDX, R12);               /* lpBuffer */
    e_mov_r_r(T, R8, R13);                /* nNumberOfBytesToWrite */
    e_lea_r_mem(T, R9, RSP, 48);          /* lpNumberOfBytesWritten */
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RSP, 32, RAX);         /* lpOverlapped = NULL */
    e_mov_mem32_r(T, RSP, 48, RAX);       /* written = 0 */
    nc_call_win(c, WIN_WRITE_FILE);

    e_test_r_r(T, RAX, RAX);
    size_t fail = e_jcc(T, CC_E);
    e_mov_r32_mem(T, RAX, RSP, 48);       /* zero-extended DWORD written */
    e_test_r_r(T, RAX, RAX);
    size_t zero_w = e_jcc(T, CC_E);
    e_add_r_r(T, R12, RAX);
    e_sub_r_r(T, R13, RAX);
    size_t again = e_jmp(T);
    e_patch_rel32(T, again, loop);

    here(c, fail);
    here(c, zero_w);
    here(c, done);
    e_lea_r_mem(T, RSP, RBP, -16);
    e_pop(T, R13);
    e_pop(T, R12);
    e_pop(T, RBP);
    e_ret(T);
}

void emit_win_write(NCtx *c)  { emit_win_write_handle(c, WIN_BSS_STDOUT); }
void emit_win_ewrite(NCtx *c) { emit_win_write_handle(c, WIN_BSS_STDERR); }

/* ----------------------------------------------------------------
   WIN RT_DIE - print "RuntimeError: <msg>\n" to stderr and ExitProcess(70)
   ---------------------------------------------------------------- */
void emit_win_die(NCtx *c) {
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_push(T, R12);
    e_push(T, R13);
    e_and_r_imm(T, RSP, -16);
    e_sub_r_imm(T, RSP, 48);

    e_mov_r_r(T, R12, RDI);

    nc_load_cstr(c, RDI, "RuntimeError: ");
    e_mov_r_imm(T, RSI, 14);
    nc_call_rt(c, RT_EWRITE);

    e_mov_r_r(T, RDI, R12);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, RSI, RAX);
    e_mov_r_r(T, RDI, R12);
    nc_call_rt(c, RT_EWRITE);

    nc_load_cstr(c, RDI, "\n");
    e_mov_r_imm(T, RSI, 1);
    nc_call_rt(c, RT_EWRITE);

    e_mov_r_imm(T, RCX, 70);
    nc_call_win(c, WIN_EXIT_PROCESS);

    e_lea_r_mem(T, RSP, RBP, -16);
    e_pop(T, R13);
    e_pop(T, R12);
    e_pop(T, RBP);
    e_ret(T);
}

/* ----------------------------------------------------------------
   WIN RT_ARGS - parse GetCommandLineA() into string[] (excluding argv[0])
   ---------------------------------------------------------------- */
void emit_win_args(NCtx *c) {
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_push(T, RBX);
    e_push(T, R12);
    e_push(T, R13);
    e_push(T, R14);
    e_and_r_imm(T, RSP, -16);
    e_sub_r_imm(T, RSP, 48);              /* guaranteed 16B aligned + 32B shadow */

    e_mov_r_imm(T, RDI, 8);
    e_mov_r_imm(T, RSI, AK_STRING);
    nc_call_rt(c, RT_ARR_NEW);
    e_mov_r_r(T, R12, RAX);               /* R12 = result array */

    nc_call_win(c, WIN_GET_COMMAND_LINE_A);
    e_test_r_r(T, RAX, RAX);
    size_t null_cmd = e_jcc(T, CC_E);
    e_mov_r_r(T, R13, RAX);               /* R13 = cursor */
    e_xor_r_r(T, R14, R14);               /* R14 = token index (skip 0) */

    size_t tok_loop = T->len;
    /* Skip leading spaces/tabs */
    size_t ws_loop = T->len;
    e_movzx_r_mem8(T, RAX, R13, 0);
    e_test_r_r(T, RAX, RAX);
    size_t end_cmd = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, ' ');
    size_t ws_sp = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, '\t');
    size_t ws_not = e_jcc(T, CC_NE);
    here(c, ws_sp);
    e_add_r_imm(T, R13, 1);
    size_t ws_back = e_jmp(T);
    e_patch_rel32(T, ws_back, ws_loop);
    here(c, ws_not);

    /* Quoted or unquoted token */
    e_cmp_r_imm(T, RAX, '"');
    size_t is_quoted = e_jcc(T, CC_E);

    /* Unquoted: scan until NUL, space, or tab */
    e_mov_r_r(T, RBX, R13);               /* RBX = start */
    size_t uq_loop = T->len;
    e_movzx_r_mem8(T, RAX, R13, 0);
    e_test_r_r(T, RAX, RAX);
    size_t uq_end = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, ' ');
    size_t uq_sp = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, '\t');
    size_t uq_tab = e_jcc(T, CC_E);
    e_add_r_imm(T, R13, 1);
    size_t uq_back = e_jmp(T);
    e_patch_rel32(T, uq_back, uq_loop);
    here(c, uq_end); here(c, uq_sp); here(c, uq_tab);
    e_mov_r_r(T, RCX, R13);
    e_sub_r_r(T, RCX, RBX);               /* RCX = len */
    size_t have_tok = e_jmp(T);

    /* Quoted: skip opening ", scan until " or NUL */
    here(c, is_quoted);
    e_add_r_imm(T, R13, 1);
    e_mov_r_r(T, RBX, R13);               /* RBX = start */
    size_t q_loop = T->len;
    e_movzx_r_mem8(T, RAX, R13, 0);
    e_test_r_r(T, RAX, RAX);
    size_t q_nul = e_jcc(T, CC_E);
    e_cmp_r_imm(T, RAX, '"');
    size_t q_end = e_jcc(T, CC_E);
    e_add_r_imm(T, R13, 1);
    size_t q_back = e_jmp(T);
    e_patch_rel32(T, q_back, q_loop);
    here(c, q_end);
    e_mov_r_r(T, RCX, R13);
    e_sub_r_r(T, RCX, RBX);               /* RCX = len */
    e_add_r_imm(T, R13, 1);               /* skip closing " */
    size_t have_tok2 = e_jmp(T);
    here(c, q_nul);
    e_mov_r_r(T, RCX, R13);
    e_sub_r_r(T, RCX, RBX);

    here(c, have_tok);
    here(c, have_tok2);

    /* Skip token 0 (program name) */
    e_test_r_r(T, R14, R14);
    size_t do_push = e_jcc(T, CC_NE);
    e_add_r_imm(T, R14, 1);
    size_t next0 = e_jmp(T);
    e_patch_rel32(T, next0, tok_loop);

    here(c, do_push);
    e_add_r_imm(T, R14, 1);
    /* Copy RCX bytes from RBX into fresh NUL-terminated buffer */
    e_mov_mem_r(T, RSP, 32, RCX);         /* save len */
    e_mov_r_r(T, RDI, RCX);
    e_add_r_imm(T, RDI, 1);
    nc_call_rt(c, RT_ALLOC);
    e_mov_mem_r(T, RSP, 40, RAX);         /* save buf */
    e_mov_r_mem(T, RDX, RSP, 32);         /* len */
    e_mov_r_r(T, RDI, RAX);               /* dst */
    e_mov_r_r(T, RSI, RBX);               /* src */
    nc_call_rt(c, RT_MEMCPY);
    e_mov_r_mem(T, RAX, RSP, 40);         /* buf */
    e_mov_r_mem(T, RDX, RSP, 32);         /* len */
    e_add_r_r(T, RDX, RAX);
    e_xor_r_r(T, RCX, RCX);
    e_mov_mem8_r(T, RDX, 0, RCX);         /* NUL */

    e_mov_r_r(T, RDI, R12);
    e_mov_r_r(T, RSI, RAX);
    e_mov_r_imm(T, RDX, AK_STRING);
    nc_call_rt(c, RT_ARR_PUSH);

    size_t next_tok = e_jmp(T);
    e_patch_rel32(T, next_tok, tok_loop);

    here(c, end_cmd);
    here(c, null_cmd);
    e_mov_r_r(T, RAX, R12);
    e_lea_r_mem(T, RSP, RBP, -32);
    e_pop(T, R14);
    e_pop(T, R13);
    e_pop(T, R12);
    e_pop(T, RBX);
    e_pop(T, RBP);
    e_ret(T);
}

/* ----------------------------------------------------------------
   WIN RT_ENV - GetEnvironmentVariableA(name, buf, 4096) -> string
   ---------------------------------------------------------------- */
void emit_win_env(NCtx *c) {
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_push(T, R12);
    e_push(T, R13);
    e_and_r_imm(T, RSP, -16);
    e_sub_r_imm(T, RSP, 48);

    e_mov_r_r(T, R12, RDI);               /* name */
    e_mov_r_imm(T, RDI, 4096);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R13, RAX);               /* buf */

    e_mov_r_r(T, RCX, R12);
    e_mov_r_r(T, RDX, R13);
    e_mov_r_imm(T, R8, 4096);
    nc_call_win(c, WIN_GET_ENVIRONMENT_VARIABLE_A);

    e_test_r_r(T, RAX, RAX);
    size_t found = e_jcc(T, CC_NE);
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem8_r(T, R13, 0, RAX);
    here(c, found);

    e_mov_r_r(T, RAX, R13);
    e_lea_r_mem(T, RSP, RBP, -16);
    e_pop(T, R13);
    e_pop(T, R12);
    e_pop(T, RBP);
    e_ret(T);
}

/* ----------------------------------------------------------------
   WIN RT_READ_FILE / RT_READ_BYTES
   ---------------------------------------------------------------- */
static void emit_win_read_common(NCtx *c, int as_bytes) {
    /* rdi = path */
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_push(T, RBX);
    e_push(T, R12);
    e_push(T, R13);
    e_push(T, R14);
    e_and_r_imm(T, RSP, -16);
    e_sub_r_imm(T, RSP, 80);              /* [rsp+32..48]=stack args, [rsp+56]=size/read */

    /* CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, NORMAL, NULL) */
    e_mov_r_r(T, RCX, RDI);
    e_mov_r_imm(T, RDX, 0x80000000ULL);   /* GENERIC_READ */
    e_mov_r_imm(T, R8, 1);                /* FILE_SHARE_READ */
    e_xor_r_r(T, R9, R9);
    e_mov_r_imm(T, RAX, 3);               /* OPEN_EXISTING */
    e_mov_mem_r(T, RSP, 32, RAX);
    e_mov_r_imm(T, RAX, 0x80);            /* FILE_ATTRIBUTE_NORMAL */
    e_mov_mem_r(T, RSP, 40, RAX);
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RSP, 48, RAX);
    nc_call_win(c, WIN_CREATE_FILE_A);

    e_cmp_r_imm(T, RAX, -1);
    size_t open_ok = e_jcc(T, CC_NE);
    e_xor_r_r(T, RAX, RAX);
    e_xor_r_r(T, RDX, RDX);
    e_lea_r_mem(T, RSP, RBP, -32);
    e_pop(T, R14);
    e_pop(T, R13);
    e_pop(T, R12);
    e_pop(T, RBX);
    e_pop(T, RBP);
    e_ret(T);
    here(c, open_ok);
    e_mov_r_r(T, R12, RAX);               /* R12 = HANDLE */

    /* GetFileSizeEx(R12, &size) */
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RSP, 56, RAX);
    e_mov_r_r(T, RCX, R12);
    e_lea_r_mem(T, RDX, RSP, 56);
    nc_call_win(c, WIN_GET_FILE_SIZE_EX);
    e_mov_r_mem(T, R13, RSP, 56);         /* R13 = file size */

    e_mov_r_r(T, RDI, R13);
    e_add_r_imm(T, RDI, 1);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R14, RAX);               /* R14 = buffer */

    /* Read loop */
    e_xor_r_r(T, RBX, RBX);               /* RBX = offset read so far */
    size_t rloop = T->len;
    e_cmp_r_r(T, RBX, R13);
    size_t rdone = e_jcc(T, CC_GE);

    e_mov_r_r(T, RCX, R12);               /* hFile */
    e_mov_r_r(T, RDX, R14);
    e_add_r_r(T, RDX, RBX);               /* lpBuffer */
    e_mov_r_r(T, R8, R13);
    e_sub_r_r(T, R8, RBX);                /* nNumberOfBytesToRead */
    e_lea_r_mem(T, R9, RSP, 64);          /* lpNumberOfBytesRead */
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RSP, 32, RAX);         /* lpOverlapped = NULL */
    e_mov_mem32_r(T, RSP, 64, RAX);
    nc_call_win(c, WIN_READ_FILE);
    e_test_r_r(T, RAX, RAX);
    size_t rfail = e_jcc(T, CC_E);
    e_mov_r32_mem(T, RAX, RSP, 64);
    e_test_r_r(T, RAX, RAX);
    size_t reof = e_jcc(T, CC_E);
    e_add_r_r(T, RBX, RAX);
    size_t rback = e_jmp(T);
    e_patch_rel32(T, rback, rloop);

    here(c, rfail); here(c, reof); here(c, rdone);
    /* CloseHandle(R12) */
    e_mov_r_r(T, RCX, R12);
    nc_call_win(c, WIN_CLOSE_HANDLE);

    if (!as_bytes) {
        /* NUL-terminate string at R14 + RBX */
        e_mov_r_r(T, RDX, R14);
        e_add_r_r(T, RDX, RBX);
        e_xor_r_r(T, RAX, RAX);
        e_mov_mem8_r(T, RDX, 0, RAX);
        e_mov_r_r(T, RAX, R14);
        e_mov_r_r(T, RDX, RBX);
    } else {
        /* Build int[] of length RBX */
        e_mov_r_r(T, RDI, RBX);
        e_mov_r_imm(T, RSI, AK_INT);
        nc_call_rt(c, RT_ARR_NEW);
        e_mov_r_r(T, R12, RAX);           /* array */
        e_xor_r_r(T, R13, R13);           /* index = 0 */
        size_t bloop = T->len;
        e_cmp_r_r(T, R13, RBX);
        size_t bdone = e_jcc(T, CC_GE);
        e_mov_r_r(T, RDX, R14);
        e_add_r_r(T, RDX, R13);
        e_movzx_r_mem8(T, RSI, RDX, 0);
        e_mov_r_r(T, RDI, R12);
        e_mov_r_imm(T, RDX, AK_INT);
        nc_call_rt(c, RT_ARR_PUSH);
        e_add_r_imm(T, R13, 1);
        size_t bback = e_jmp(T);
        e_patch_rel32(T, bback, bloop);
        here(c, bdone);
        e_mov_r_r(T, RAX, R12);
    }

    e_lea_r_mem(T, RSP, RBP, -32);
    e_pop(T, R14);
    e_pop(T, R13);
    e_pop(T, R12);
    e_pop(T, RBX);
    e_pop(T, RBP);
    e_ret(T);
}

void emit_win_read_file(NCtx *c)  { emit_win_read_common(c, 0); }
void emit_win_read_bytes(NCtx *c) { emit_win_read_common(c, 1); }

/* ----------------------------------------------------------------
   WIN RT_WRITE_FILE (rdi=path, rsi=str, rdx=append -> rax=bytes)
   ---------------------------------------------------------------- */
void emit_win_write_file(NCtx *c) {
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_push(T, RBX);
    e_push(T, R12);
    e_push(T, R13);
    e_push(T, R14);
    e_and_r_imm(T, RSP, -16);
    e_sub_r_imm(T, RSP, 80);

    e_mov_r_r(T, R12, RDI);               /* path */
    e_mov_r_r(T, R13, RSI);               /* str */
    e_mov_r_r(T, R14, RDX);               /* append flag */

    e_mov_r_r(T, RDI, R13);
    nc_call_rt(c, RT_STRLEN);
    e_mov_r_r(T, RBX, RAX);               /* RBX = len */

    /* CreateFileA(path, access, 0, NULL, disp, NORMAL, NULL) */
    e_mov_r_r(T, RCX, R12);
    e_mov_r_imm(T, RDX, 0x40000000ULL);   /* GENERIC_WRITE */
    e_mov_r_imm(T, RAX, 2);               /* CREATE_ALWAYS */
    e_test_r_r(T, R14, R14);
    size_t not_app = e_jcc(T, CC_E);
    e_mov_r_imm(T, RDX, 0x00000004ULL);   /* FILE_APPEND_DATA */
    e_mov_r_imm(T, RAX, 4);               /* OPEN_ALWAYS */
    here(c, not_app);
    e_xor_r_r(T, R8, R8);
    e_xor_r_r(T, R9, R9);
    e_mov_mem_r(T, RSP, 32, RAX);
    e_mov_r_imm(T, RAX, 0x80);
    e_mov_mem_r(T, RSP, 40, RAX);
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RSP, 48, RAX);
    nc_call_win(c, WIN_CREATE_FILE_A);

    e_cmp_r_imm(T, RAX, -1);
    size_t open_ok = e_jcc(T, CC_NE);
    nc_load_cstr(c, RDI, "write_file: cannot open file");
    nc_call_rt(c, RT_DIE);
    here(c, open_ok);
    e_mov_r_r(T, R12, RAX);               /* R12 = HANDLE */

    e_xor_r_r(T, R14, R14);               /* R14 = total written */
    size_t wloop = T->len;
    e_cmp_r_r(T, R14, RBX);
    size_t wdone = e_jcc(T, CC_GE);
    e_mov_r_r(T, RCX, R12);
    e_mov_r_r(T, RDX, R13);
    e_add_r_r(T, RDX, R14);
    e_mov_r_r(T, R8, RBX);
    e_sub_r_r(T, R8, R14);
    e_lea_r_mem(T, R9, RSP, 64);
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RSP, 32, RAX);
    e_mov_mem32_r(T, RSP, 64, RAX);
    nc_call_win(c, WIN_WRITE_FILE);
    e_test_r_r(T, RAX, RAX);
    size_t wfail = e_jcc(T, CC_E);
    e_mov_r32_mem(T, RAX, RSP, 64);
    e_test_r_r(T, RAX, RAX);
    size_t wzero = e_jcc(T, CC_E);
    e_add_r_r(T, R14, RAX);
    size_t wback = e_jmp(T);
    e_patch_rel32(T, wback, wloop);

    here(c, wfail); here(c, wzero); here(c, wdone);
    e_mov_r_r(T, RCX, R12);
    nc_call_win(c, WIN_CLOSE_HANDLE);

    e_mov_r_r(T, RAX, R14);
    e_lea_r_mem(T, RSP, RBP, -32);
    e_pop(T, R14);
    e_pop(T, R13);
    e_pop(T, R12);
    e_pop(T, RBX);
    e_pop(T, RBP);
    e_ret(T);
}

/* ----------------------------------------------------------------
   WIN RT_WRITE_BYTES (rdi=path, rsi=int[] -> rax=bytes)
   ---------------------------------------------------------------- */
void emit_win_write_bytes(NCtx *c) {
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_push(T, RBX);
    e_push(T, R12);
    e_push(T, R13);
    e_push(T, R14);
    e_and_r_imm(T, RSP, -16);
    e_sub_r_imm(T, RSP, 80);

    e_mov_r_r(T, R12, RDI);               /* path */
    e_mov_r_r(T, R13, RSI);               /* array */
    e_mov_r_mem(T, RBX, R13, ARR_COUNT);  /* RBX = len */

    e_mov_r_r(T, RDI, RBX);
    nc_call_rt(c, RT_ALLOC);
    e_mov_r_r(T, R14, RAX);               /* R14 = raw byte buffer */

    e_mov_r_mem(T, R8, R13, ARR_DATA);    /* R8 = int64[] data */
    e_xor_r_r(T, RCX, RCX);               /* i = 0 */
    size_t pack_loop = T->len;
    e_cmp_r_r(T, RCX, RBX);
    size_t pack_done = e_jcc(T, CC_GE);
    e_mov_r_r(T, RDX, RCX);
    e_shl_r_imm8(T, RDX, 3);
    e_add_r_r(T, RDX, R8);
    e_mov_r_mem(T, RAX, RDX, 0);
    e_mov_r_r(T, RDX, R14);
    e_add_r_r(T, RDX, RCX);
    e_mov_mem8_r(T, RDX, 0, RAX);
    e_add_r_imm(T, RCX, 1);
    size_t pack_back = e_jmp(T);
    e_patch_rel32(T, pack_back, pack_loop);
    here(c, pack_done);

    /* CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, NORMAL, NULL) */
    e_mov_r_r(T, RCX, R12);
    e_mov_r_imm(T, RDX, 0x40000000ULL);
    e_xor_r_r(T, R8, R8);
    e_xor_r_r(T, R9, R9);
    e_mov_r_imm(T, RAX, 2);               /* CREATE_ALWAYS */
    e_mov_mem_r(T, RSP, 32, RAX);
    e_mov_r_imm(T, RAX, 0x80);
    e_mov_mem_r(T, RSP, 40, RAX);
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RSP, 48, RAX);
    nc_call_win(c, WIN_CREATE_FILE_A);

    e_cmp_r_imm(T, RAX, -1);
    size_t open_ok = e_jcc(T, CC_NE);
    nc_load_cstr(c, RDI, "write_bytes: cannot open file");
    nc_call_rt(c, RT_DIE);
    here(c, open_ok);
    e_mov_r_r(T, R12, RAX);               /* HANDLE */

    e_xor_r_r(T, R13, R13);               /* total written */
    size_t wloop = T->len;
    e_cmp_r_r(T, R13, RBX);
    size_t wdone = e_jcc(T, CC_GE);
    e_mov_r_r(T, RCX, R12);
    e_mov_r_r(T, RDX, R14);
    e_add_r_r(T, RDX, R13);
    e_mov_r_r(T, R8, RBX);
    e_sub_r_r(T, R8, R13);
    e_lea_r_mem(T, R9, RSP, 64);
    e_xor_r_r(T, RAX, RAX);
    e_mov_mem_r(T, RSP, 32, RAX);
    e_mov_mem32_r(T, RSP, 64, RAX);
    nc_call_win(c, WIN_WRITE_FILE);
    e_test_r_r(T, RAX, RAX);
    size_t wfail = e_jcc(T, CC_E);
    e_mov_r32_mem(T, RAX, RSP, 64);
    e_test_r_r(T, RAX, RAX);
    size_t wzero = e_jcc(T, CC_E);
    e_add_r_r(T, R13, RAX);
    size_t wback = e_jmp(T);
    e_patch_rel32(T, wback, wloop);

    here(c, wfail); here(c, wzero); here(c, wdone);
    e_mov_r_r(T, RCX, R12);
    nc_call_win(c, WIN_CLOSE_HANDLE);

    e_mov_r_r(T, RAX, R13);
    e_lea_r_mem(T, RSP, RBP, -32);
    e_pop(T, R14);
    e_pop(T, R13);
    e_pop(T, R12);
    e_pop(T, RBX);
    e_pop(T, RBP);
    e_ret(T);
}

/* ----------------------------------------------------------------
   WIN RT_FILE_EXISTS / RT_MKDIR / RT_REMOVE / RT_RENAME / RT_CHMOD
   ---------------------------------------------------------------- */
void emit_win_file_exists(NCtx *c) {
    /* rdi=path, rsi=is_dir_flag -> rax=0/1 */
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_push(T, R12);
    e_push(T, R13);
    e_and_r_imm(T, RSP, -16);
    e_sub_r_imm(T, RSP, 48);

    e_mov_r_r(T, R12, RSI);               /* is_dir_flag */
    e_mov_r_r(T, RCX, RDI);
    nc_call_win(c, WIN_GET_FILE_ATTRIBUTES_A);

    e_mov_r_imm(T, RCX, 0xFFFFFFFFULL);
    e_cmp_r_r(T, RAX, RCX);
    size_t missing = e_jcc(T, CC_E);

    e_test_r_r(T, R12, R12);
    size_t check_dir = e_jcc(T, CC_NE);
    e_mov_r_imm(T, RAX, 1);
    size_t done1 = e_jmp(T);

    here(c, check_dir);
    e_and_r_imm(T, RAX, 0x10);            /* FILE_ATTRIBUTE_DIRECTORY */
    e_test_r_r(T, RAX, RAX);
    e_setcc(T, CC_NE, RAX);
    e_movzx_r_r8(T, RAX, RAX);
    size_t done2 = e_jmp(T);

    here(c, missing);
    e_xor_r_r(T, RAX, RAX);

    here(c, done1); here(c, done2);
    e_lea_r_mem(T, RSP, RBP, -16);
    e_pop(T, R13);
    e_pop(T, R12);
    e_pop(T, RBP);
    e_ret(T);
}

void emit_win_mkdir(NCtx *c) {
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_and_r_imm(T, RSP, -16);
    e_sub_r_imm(T, RSP, 32);
    e_mov_r_r(T, RCX, RDI);
    e_xor_r_r(T, RDX, RDX);
    nc_call_win(c, WIN_CREATE_DIRECTORY_A);
    e_mov_r_imm(T, RAX, 1);
    e_mov_r_r(T, RSP, RBP);
    e_pop(T, RBP);
    e_ret(T);
}

void emit_win_remove(NCtx *c) {
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_and_r_imm(T, RSP, -16);
    e_sub_r_imm(T, RSP, 32);
    e_mov_r_r(T, RCX, RDI);
    nc_call_win(c, WIN_DELETE_FILE_A);
    e_test_r_r(T, RAX, RAX);
    e_setcc(T, CC_NE, RAX);
    e_movzx_r_r8(T, RAX, RAX);
    e_mov_r_r(T, RSP, RBP);
    e_pop(T, RBP);
    e_ret(T);
}

void emit_win_rename(NCtx *c) {
    e_push(T, RBP);
    e_mov_r_r(T, RBP, RSP);
    e_and_r_imm(T, RSP, -16);
    e_sub_r_imm(T, RSP, 32);
    e_mov_r_r(T, RCX, RDI);
    e_mov_r_r(T, RDX, RSI);
    e_mov_r_imm(T, R8, 1);                /* MOVEFILE_REPLACE_EXISTING */
    nc_call_win(c, WIN_MOVE_FILE_EX_A);
    e_mov_r_imm(T, RAX, 1);
    e_mov_r_r(T, RSP, RBP);
    e_pop(T, RBP);
    e_ret(T);
}

void emit_win_chmod(NCtx *c) {
    e_mov_r_imm(T, RAX, 1);
    e_ret(T);
}

void emit_win_list_dir(NCtx *c) {
    nc_load_cstr(c, RDI, "list_dir is not yet supported in native Windows PE mode");
    nc_call_rt(c, RT_DIE);
    e_ret(T);
}

void emit_win_exec(NCtx *c) {
    nc_load_cstr(c, RDI, "exec is not yet supported in native Windows PE mode");
    nc_call_rt(c, RT_DIE);
    e_ret(T);
}

void emit_win_net_http(NCtx *c) {
    nc_load_cstr(c, RDI, "net_fetch/net_post are not supported on Windows");
    nc_call_rt(c, RT_DIE);
    e_ret(T);
}

void emit_win_tcp_stub(NCtx *c) {
    nc_load_cstr(c, RDI, "TCP/HTTP server sockets are not supported in native Windows PE mode");
    nc_call_rt(c, RT_DIE);
    e_ret(T);
}

void emit_win_time_ms(NCtx *c) {
    e_xor_r_r(T, RAX, RAX);
    e_ret(T);
}

void emit_win_sleep_ms(NCtx *c) {
    e_xor_r_r(T, RAX, RAX);
    e_ret(T);
}
