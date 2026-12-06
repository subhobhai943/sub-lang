/* ========================================
   SUB Language - Retargetable Native IR (NIR)
   Architecture-independent 64-bit value IR lowered directly to static ELF
   machine code for AArch64, ARM32, RISC-V 64, RISC-V 32, and x86-32.
   ======================================== */

#ifndef SUB_NIR_H
#define SUB_NIR_H

#include "sub_compiler.h"
#include "x64.h"
#include <stddef.h>
#include <stdint.h>

/* Fixed virtual memory layout shared by all NIR targets (fits in 32-bit too) */
#define NIR_TEXT_BASE     0x00400000u
#define NIR_BSS_BASE      0x00800000u
#define NIR_BSS_SIZE      (64u * 1024u * 1024u)

/* Fixed BSS offsets */
#define NIR_BSS_HEAP_PTR  0u      /* uint64_t current bump pointer */
#define NIR_BSS_ARGC      8u      /* uint64_t argc from kernel stack */
#define NIR_BSS_ARGV      16u     /* uint64_t argv pointer from kernel stack */
#define NIR_BSS_ENVP      24u     /* uint64_t envp pointer from kernel stack */
#define NIR_BSS_SCRATCH   64u     /* 4032-byte scratch buffer (num fmt, stat, etc.) */
#define NIR_BSS_GLOBALS   4096u   /* up to 7680 8-byte global slots */
#define NIR_BSS_HEAP_OFF  65536u  /* start of 63+ MB bump heap */

/* Runtime container field offsets (uniform 64-bit slots across all arches) */
#define NIR_ARR_DATA      0
#define NIR_ARR_COUNT     8
#define NIR_ARR_CAP       16
#define NIR_ARR_HDR_SIZE  24

#define NIR_OBJ_DATA      0
#define NIR_OBJ_COUNT     8
#define NIR_OBJ_CAP       16
#define NIR_OBJ_HDR_SIZE  24
#define NIR_OBJ_ENT_KEY   0
#define NIR_OBJ_ENT_VAL   8
#define NIR_OBJ_ENT_TAG   16
#define NIR_OBJ_ENT_SIZE  24

/* Value tags stored in object entries & runtime type checks */
#define NIR_TAG_NULL      0
#define NIR_TAG_INT       1
#define NIR_TAG_FLOAT     2
#define NIR_TAG_STRING    3
#define NIR_TAG_BOOL      4
#define NIR_TAG_ARRAY     5
#define NIR_TAG_OBJECT    6

/* Sentinel for nullable float64 (distinct quiet NaN) */
#define NIR_NULL_F64      0x7FF8000000000001ULL

/* Virtual registers (8x 64-bit registers per function) */
enum {
    V0 = 0, V1 = 1, V2 = 2, V3 = 3,
    V4 = 4, V5 = 5, V6 = 6, V7 = 7,
    NIR_NUM_VREGS = 8
};

/* Portable Linux syscall IDs translated per target ABI */
typedef enum {
    NIR_SYS_READ = 0,
    NIR_SYS_WRITE,
    NIR_SYS_OPENAT,
    NIR_SYS_CLOSE,
    NIR_SYS_EXIT_GROUP,
    NIR_SYS_MKDIRAT,
    NIR_SYS_UNLINKAT,
    NIR_SYS_RENAMEAT,
    NIR_SYS_FCHMODAT,
    NIR_SYS_FSTATAT,
    NIR_SYS_GETDENTS64,
    NIR_SYS_PIPE2,
    NIR_SYS_CLONE,
    NIR_SYS_DUP3,
    NIR_SYS_EXECVE,
    NIR_SYS_WAIT4,
    NIR_SYS_SOCKET,
    NIR_SYS_CONNECT,
    NIR_SYS_COUNT
} NirSyscallId;

/* NIR Opcodes */
typedef enum {
    NIR_NOP = 0,
    /* Control flow & calls */
    NIR_LABEL,        /* imm32 = label_id */
    NIR_JMP,          /* imm32 = label_id */
    NIR_JZ,           /* a = reg, imm32 = label_id */
    NIR_JNZ,          /* a = reg, imm32 = label_id */
    NIR_ARG,          /* imm32 = arg_idx (0..15), a = src reg */
    NIR_CALL,         /* dst = ret reg, imm32 = func_id, sz = nargs */
    NIR_RET,          /* a = ret val reg */
    /* Moves & addresses */
    NIR_MOV,          /* dst = a */
    NIR_IMM64,        /* dst = imm64 */
    NIR_RODATA_ADDR,  /* dst = &rodata[imm32] */
    NIR_BSS_ADDR,     /* dst = BSS_BASE + imm32 */
    NIR_LOAD_LOCAL,   /* dst = local[imm32] */
    NIR_STORE_LOCAL,  /* local[imm32] = a */
    NIR_LOAD_GLOBAL,  /* dst = global[imm32] */
    NIR_STORE_GLOBAL, /* global[imm32] = a */
    /* Memory loads / stores: address = reg a + imm32 */
    NIR_LOAD8U,       /* dst = *(uint8_t*)(a + imm32) */
    NIR_LOAD32U,      /* dst = *(uint32_t*)(a + imm32) */
    NIR_LOAD64,       /* dst = *(uint64_t*)(a + imm32) */
    NIR_STORE8,       /* *(uint8_t*)(a + imm32) = (uint8_t)b */
    NIR_STORE16,      /* *(uint16_t*)(a + imm32) = (uint16_t)b */
    NIR_STORE32,      /* *(uint32_t*)(a + imm32) = (uint32_t)b */
    NIR_STORE64,      /* *(uint64_t*)(a + imm32) = b */
    /* 64-bit integer arithmetic & bitwise */
    NIR_ADD,          /* dst = a + b */
    NIR_SUB,          /* dst = a - b */
    NIR_MUL,          /* dst = a * b */
    NIR_SDIV,         /* dst = (int64)a / (int64)b */
    NIR_SMOD,         /* dst = (int64)a % (int64)b */
    NIR_UDIV,         /* dst = (uint64)a / (uint64)b */
    NIR_UMOD,         /* dst = (uint64)a % (uint64)b */
    NIR_NEG,          /* dst = -a */
    NIR_AND,          /* dst = a & b */
    NIR_OR,           /* dst = a | b */
    NIR_XOR,          /* dst = a ^ b */
    NIR_NOT,          /* dst = ~a */
    NIR_SHL,          /* dst = a << (b & 63) */
    NIR_SHR,          /* dst = (uint64)a >> (b & 63) */
    NIR_SAR,          /* dst = (int64)a >> (b & 63) */
    NIR_ROR32,        /* dst = ror32((uint32)a, b & 31) */
    /* 64-bit integer comparisons (dst = 0 or 1) */
    NIR_EQ,
    NIR_NE,
    NIR_LT,
    NIR_LE,
    NIR_GT,
    NIR_GE,
    NIR_ULT,
    /* IEEE-754 float64 ops (stored as 64-bit bit patterns in vregs) */
    NIR_FADD,
    NIR_FSUB,
    NIR_FMUL,
    NIR_FDIV,
    NIR_FNEG,
    NIR_FSQRT,
    NIR_I2F,          /* dst = bits((double)(int64)a) */
    NIR_F2I,          /* dst = (int64)(double)bits(a) */
    NIR_FEQ,
    NIR_FNE,
    NIR_FLT,
    NIR_FLE,
    NIR_FGT,
    NIR_FGE,
    /* Linux syscall: args previously placed via NIR_ARG(0..sz-1) */
    NIR_SYSCALL       /* dst = retval, imm32 = NirSyscallId, sz = nargs */
} NirOp;

typedef struct {
    uint16_t op;
    uint8_t  dst;
    uint8_t  a;
    uint8_t  b;
    uint8_t  sz;
    int32_t  imm32;
    int64_t  imm64;
} NirInst;

typedef struct {
    char    *name;
    int      nparams;
    int      nlocals;        /* includes params 0..nparams-1 */
    int      max_call_args;  /* max args passed to any CALL or SYSCALL */
    int      nlabels;
    int      used;           /* marked 1 by nir_optimize reachability pass */
    NirInst *code;
    size_t   len;
    size_t   cap;
} NirFunc;

/* Built-in NIR runtime function indices (always allocated first in NirModule) */
typedef enum {
    NRT_ALLOC = 0,
    NRT_MEMCPY,
    NRT_WRITE_FD,
    NRT_STRLEN,
    NRT_PUTS,
    NRT_PUTSN,
    NRT_DIE,
    NRT_I2S,
    NRT_F2S,
    NRT_B2S,
    NRT_CONCAT,
    NRT_STRCMP,
    NRT_STRCASE,
    NRT_TRIM,
    NRT_FIND,
    NRT_SUBSTR,
    NRT_CHARAT,
    NRT_CONTAINS,
    NRT_REPLACE,
    NRT_ORD,
    NRT_CHR,
    NRT_IDIV,
    NRT_IMOD,
    NRT_IPOW,
    NRT_FDIV,
    NRT_FMOD,
    NRT_FPOW,
    NRT_STRTOL,
    NRT_STRTOD,
    NRT_ARR_NEW,
    NRT_ARR_PUSH,
    NRT_ARR_POP,
    NRT_ARR_GET,
    NRT_ARR_SET,
    NRT_ARR_SLICE,
    NRT_ARR_REMOVE,
    NRT_ARR_CLEAR,
    NRT_SPLIT,
    NRT_JOIN,
    NRT_OBJ_NEW,
    NRT_OBJ_SET,
    NRT_OBJ_GET,
    NRT_OBJ_HAS,
    NRT_OBJ_KEYS,
    NRT_OBJ_DELETE,
    NRT_READ_FILE,
    NRT_WRITE_FILE,
    NRT_FILE_EXISTS,
    NRT_MKDIR,
    NRT_REMOVE,
    NRT_RENAME,
    NRT_CHMOD,
    NRT_SHA256,
    NRT_VAL_STR,
    NRT_ARR_STR,
    NRT_OBJ_STR,
    NRT_COUNT
} NirRtId;

typedef struct {
    NirFunc *funcs;
    int      nfuncs;
    int      cfuncs;
    int      entry_func;     /* index of main/start user function */
    int      nglobals;
    int      rt_id[NRT_COUNT];
    Buf      rodata;         /* read-only string & constant pool */
    /* String interning hash table for rodata */
    int     *str_ht_off;
    int     *str_ht_len;
    int      str_ht_cap;
    int      str_ht_cnt;
    /* Error state */
    int      failed;
    char     err[256];
} NirModule;

/* Module & function builder API */
void     nir_module_init(NirModule *m);
void     nir_module_free(NirModule *m);
int      nir_add_func(NirModule *m, const char *name, int nparams);
int      nir_new_label(NirFunc *f);
int      nir_new_local(NirFunc *f);
int      nir_intern_bytes(NirModule *m, const void *data, size_t len);
int      nir_intern_str(NirModule *m, const char *s);
void     nir_emit(NirFunc *f, NirInst ins);

/* Convenience emitters */
static inline void nir_label(NirFunc *f, int lbl) {
    nir_emit(f, (NirInst){ NIR_LABEL, 0, 0, 0, 0, lbl, 0 });
}
static inline void nir_jmp(NirFunc *f, int lbl) {
    nir_emit(f, (NirInst){ NIR_JMP, 0, 0, 0, 0, lbl, 0 });
}
static inline void nir_jz(NirFunc *f, uint8_t r, int lbl) {
    nir_emit(f, (NirInst){ NIR_JZ, 0, r, 0, 0, lbl, 0 });
}
static inline void nir_jnz(NirFunc *f, uint8_t r, int lbl) {
    nir_emit(f, (NirInst){ NIR_JNZ, 0, r, 0, 0, lbl, 0 });
}
static inline void nir_arg(NirFunc *f, int idx, uint8_t r) {
    if (idx + 1 > f->max_call_args) f->max_call_args = idx + 1;
    nir_emit(f, (NirInst){ NIR_ARG, 0, r, 0, 0, idx, 0 });
}
static inline void nir_call(NirFunc *f, uint8_t dst, int fn_id, int nargs) {
    if (nargs > f->max_call_args) f->max_call_args = nargs;
    nir_emit(f, (NirInst){ NIR_CALL, dst, 0, 0, (uint8_t)nargs, fn_id, 0 });
}
static inline void nir_ret(NirFunc *f, uint8_t r) {
    nir_emit(f, (NirInst){ NIR_RET, 0, r, 0, 0, 0, 0 });
}
static inline void nir_mov(NirFunc *f, uint8_t dst, uint8_t a) {
    if (dst != a) nir_emit(f, (NirInst){ NIR_MOV, dst, a, 0, 0, 0, 0 });
}
static inline void nir_imm(NirFunc *f, uint8_t dst, int64_t val) {
    nir_emit(f, (NirInst){ NIR_IMM64, dst, 0, 0, 0, 0, val });
}
static inline void nir_rodata(NirFunc *f, uint8_t dst, int off) {
    nir_emit(f, (NirInst){ NIR_RODATA_ADDR, dst, 0, 0, 0, off, 0 });
}
static inline void nir_bss(NirFunc *f, uint8_t dst, int off) {
    nir_emit(f, (NirInst){ NIR_BSS_ADDR, dst, 0, 0, 0, off, 0 });
}
static inline void nir_ld_loc(NirFunc *f, uint8_t dst, int slot) {
    nir_emit(f, (NirInst){ NIR_LOAD_LOCAL, dst, 0, 0, 0, slot, 0 });
}
static inline void nir_st_loc(NirFunc *f, int slot, uint8_t r) {
    nir_emit(f, (NirInst){ NIR_STORE_LOCAL, 0, r, 0, 0, slot, 0 });
}
static inline void nir_ld_glb(NirFunc *f, uint8_t dst, int idx) {
    nir_emit(f, (NirInst){ NIR_LOAD_GLOBAL, dst, 0, 0, 0, idx, 0 });
}
static inline void nir_st_glb(NirFunc *f, int idx, uint8_t r) {
    nir_emit(f, (NirInst){ NIR_STORE_GLOBAL, 0, r, 0, 0, idx, 0 });
}
static inline void nir_ld8u(NirFunc *f, uint8_t dst, uint8_t addr, int off) {
    nir_emit(f, (NirInst){ NIR_LOAD8U, dst, addr, 0, 0, off, 0 });
}
static inline void nir_ld32u(NirFunc *f, uint8_t dst, uint8_t addr, int off) {
    nir_emit(f, (NirInst){ NIR_LOAD32U, dst, addr, 0, 0, off, 0 });
}
static inline void nir_ld64(NirFunc *f, uint8_t dst, uint8_t addr, int off) {
    nir_emit(f, (NirInst){ NIR_LOAD64, dst, addr, 0, 0, off, 0 });
}
static inline void nir_st8(NirFunc *f, uint8_t addr, int off, uint8_t val) {
    nir_emit(f, (NirInst){ NIR_STORE8, 0, addr, val, 0, off, 0 });
}
static inline void nir_st16(NirFunc *f, uint8_t addr, int off, uint8_t val) {
    nir_emit(f, (NirInst){ NIR_STORE16, 0, addr, val, 0, off, 0 });
}
static inline void nir_st32(NirFunc *f, uint8_t addr, int off, uint8_t val) {
    nir_emit(f, (NirInst){ NIR_STORE32, 0, addr, val, 0, off, 0 });
}
static inline void nir_st64(NirFunc *f, uint8_t addr, int off, uint8_t val) {
    nir_emit(f, (NirInst){ NIR_STORE64, 0, addr, val, 0, off, 0 });
}
static inline void nir_bin(NirFunc *f, NirOp op, uint8_t dst, uint8_t a, uint8_t b) {
    nir_emit(f, (NirInst){ (uint16_t)op, dst, a, b, 0, 0, 0 });
}
static inline void nir_un(NirFunc *f, NirOp op, uint8_t dst, uint8_t a) {
    nir_emit(f, (NirInst){ (uint16_t)op, dst, a, 0, 0, 0, 0 });
}
static inline void nir_sys(NirFunc *f, uint8_t dst, NirSyscallId id, int nargs) {
    if (nargs > f->max_call_args) f->max_call_args = nargs;
    nir_emit(f, (NirInst){ NIR_SYSCALL, dst, 0, 0, (uint8_t)nargs, (int32_t)id, 0 });
}

/* Emit all freestanding runtime routines into module `m` */
void nir_emit_runtime(NirModule *m);

/* Lower a parsed & type-inferred SUB AST to a complete NIR module */
int  nir_lower_program(ASTNode *program, NirModule *m);

/* Run target-independent NIR optimizations (tree-shaking, constant folding,
   store-load forwarding, algebraic simplification, DCE). */
void nir_optimize(NirModule *m);

/* Machine-code backends taking a NIR module and writing a static ELF */
int  nir_emit_aarch64(const NirModule *m, const char *out_path, char *err, size_t err_size);
int  nir_emit_arm32  (const NirModule *m, const char *out_path, char *err, size_t err_size);
int  nir_emit_riscv64(const NirModule *m, const char *out_path, char *err, size_t err_size);
int  nir_emit_riscv32(const NirModule *m, const char *out_path, char *err, size_t err_size);
int  nir_emit_x86    (const NirModule *m, const char *out_path, char *err, size_t err_size);

/* Top-level architecture entry points */
int  a64_native_compile          (ASTNode *program, const char *out_path, char *err, size_t err_size);
int  a64_native_compile_android  (ASTNode *program, const char *out_path, char *err, size_t err_size);
int  arm32_native_compile        (ASTNode *program, const char *out_path, char *err, size_t err_size);
int  arm32_native_compile_android(ASTNode *program, const char *out_path, char *err, size_t err_size);
int  rv64_native_compile         (ASTNode *program, const char *out_path, char *err, size_t err_size);
int  rv32_native_compile         (ASTNode *program, const char *out_path, char *err, size_t err_size);
int  x86_native_compile          (ASTNode *program, const char *out_path, char *err, size_t err_size);
int  x86_native_compile_android  (ASTNode *program, const char *out_path, char *err, size_t err_size);

#endif /* SUB_NIR_H */
