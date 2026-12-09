/* ========================================
   SUB Language - native backend, shared state
   ----------------------------------------
   The runtime emitter and the code generator both append to one text buffer
   and both need to call things that have not been emitted yet, so every
   cross-reference goes through this context and is patched once the layout
   is final.
   ======================================== */

#ifndef SUB_X64_INTERNAL_H
#define SUB_X64_INTERNAL_H

#include "x64.h"

/* Runtime routines, all emitted into the text buffer ahead of user code.
   The SUB native ABI is: integer, pointer and double arguments alike travel
   in RDI, RSI, RDX, RCX, R8, R9 as raw 64-bit values (a double is passed as
   its bit pattern), the result comes back in RAX, and RBX/R12-R15 are
   callee-saved. Doubles never touch the SSE argument registers, which keeps
   call sites uniform whatever the static types happen to be. */
typedef enum {
    RT_ALLOC,      /* rdi=bytes                  -> rax=ptr        */
    RT_WRITE,      /* rdi=ptr, rsi=len                             */
    RT_EWRITE,     /* rdi=ptr, rsi=len (stderr)                    */
    RT_STRLEN,     /* rdi=ptr                    -> rax=len        */
    RT_PUTSN,      /* rdi=ptr : write, no newline                  */
    RT_PUTS,       /* rdi=ptr : write + '\n'                       */
    RT_EPUTSN,     /* rdi=ptr : write to stderr, no newline        */
    RT_EPUTS,      /* rdi=ptr : write to stderr + '\n'             */
    RT_I2S,        /* rdi=i64                    -> rax=ptr        */
    RT_F2S,        /* rdi=f64 bits               -> rax=ptr        */
    RT_B2S,        /* rdi=0/1                    -> rax=ptr        */
    RT_VAL_STR,    /* rdi=val, rsi=VK_*          -> rax=ptr        */
    RT_CONCAT,     /* rdi=a, rsi=b               -> rax=ptr        */
    RT_STRCMP,     /* rdi=a, rsi=b               -> rax=difference */
    RT_STRCASE,    /* rdi=ptr, rsi=1 upper/0 lower -> rax=ptr      */
    RT_TRIM,       /* rdi=ptr                    -> rax=ptr        */

    /* The character-level string builtins. RT_FIND is the search the other
       three are built on: contains asks whether it found anything, replace
       walks it to the end, and split cuts at each hit. */
    RT_FIND,       /* rdi=hay, rsi=needle, rdx=from -> rax=index or -1 */
    RT_SUBSTR,     /* rdi=ptr, rsi=start, rdx=end   -> rax=ptr         */
    RT_CHARAT,     /* rdi=ptr, rsi=index            -> rax=ptr         */
    RT_CONTAINS,   /* rdi=hay, rsi=needle           -> rax=0/1         */
    RT_REPLACE,    /* rdi=ptr, rsi=old, rdx=new     -> rax=ptr         */
    RT_SPLIT,      /* rdi=ptr, rsi=sep              -> rax=array       */
    RT_JOIN,       /* rdi=array, rsi=sep            -> rax=ptr         */
    RT_ORD,        /* rdi=str                       -> rax=byte 0..255 */
    RT_CHR,        /* rdi=byte 0..255               -> rax=1-char str  */
    RT_DIE,        /* rdi=message : print "RuntimeError: ..." and exit 70 */
    RT_IDIV,       /* rdi, rsi                   -> rax            */
    RT_IMOD,       /* rdi, rsi                   -> rax            */
    RT_IPOW,       /* rdi=base, rsi=exp          -> rax            */
    RT_FPOW,       /* rdi=a bits, rsi=b bits     -> rax=bits       */
    RT_FMOD,       /* rdi=a bits, rsi=b bits     -> rax=bits       */
    RT_FDIV,       /* rdi=a bits, rsi=b bits     -> rax=bits       */

    /* Arrays. The header is fixed-size and the elements live in a separate
       block, so growing an array never moves the header - a variable holding
       one keeps working after a push, and so does a second variable that was
       handed the same array. */
    RT_ARR_NEW,    /* rdi=capacity, rsi=elem kind -> rax=array      */
    RT_ARR_GET,    /* rdi=array, rsi=index        -> rax=element    */
    RT_ARR_SET,    /* rdi=array, rsi=index, rdx=value, rcx=VK_*     */
    RT_ARR_PUSH,   /* rdi=array, rsi=value, rdx=VK_*                */
    RT_ARR_POP,    /* rdi=array                   -> rax=element    */
    RT_ARR_FORMAT, /* rdi=array, rsi=sep, rdx=brackets -> rax=ptr   */
    RT_ARR_STR,    /* rdi=array                   -> rax=ptr        */
    RT_ARR_COPY,   /* rdi=array                   -> rax=new array  */

    /* Performance-critical additions. RT_MEMCPY copies n bytes without the
       per-byte loop overhead of the C backend's memcpy; RT_STRTOL parses a
       decimal integer from a NUL-terminated string (used by int()); and
       RT_ARR_CONTAINS linearly scans an array for a value. */
    RT_MEMCPY,     /* rdi=dst, rsi=src, rdx=n                    */
    RT_STRTOL,     /* rdi=ptr                    -> rax=i64      */
    RT_ARR_CONTAINS, /* rdi=array, rsi=value        -> rax=0/1    */

    /* Objects: the same shape the C backend emits - a fixed header with
       count/capacity and a separate block of {key, val, kind} slots.
       Values are tagged 64-bit slots with unified VK_* kinds. */
    RT_OBJ_NEW,    /* rdi=capacity                -> rax=object      */
    RT_OBJ_FIND,   /* rdi=obj, rsi=key            -> rax=slot or 0   */
    RT_OBJ_SET,    /* rdi=obj, rsi=key, rdx=val, rcx=kind            */
    RT_OBJ_ADD_INT,/* rdi=obj, rsi=key, rdx=delta -> rax=new val     */
    RT_OBJ_GET,    /* rdi=obj, rsi=key            -> rax=val (dies if unset) */
    RT_OBJ_GETS,   /* rdi=obj, rsi=key            -> rax=string rendering of val */
    RT_OBJ_GET_KIND, /* rdi=obj, rsi=key          -> rax=VK_* (dies if unset) */
    RT_OBJ_HAS,    /* rdi=obj, rsi=key            -> rax=0/1         */
    RT_OBJ_KEYS,   /* rdi=obj                     -> rax=string[]    */
    RT_OBJ_LEN,    /* rdi=obj                     -> rax=count       */
    RT_OBJ_STR,    /* rdi=obj                     -> rax="{k: v, ...}" */

    /* System / File / Process / Binary I/O via raw Linux x86-64 syscalls */
    RT_ARGS,       /* -> rax=string[] (argv excluding prog name)     */
    RT_ENV,        /* rdi=name                    -> rax=string      */
    RT_READ_FILE,  /* rdi=path                    -> rax=string      */
    RT_WRITE_FILE, /* rdi=path, rsi=str, rdx=append -> rax=bytes     */
    RT_READ_BYTES, /* rdi=path                    -> rax=int[]       */
    RT_WRITE_BYTES,/* rdi=path, rsi=int[]         -> rax=bytes       */
    RT_FILE_EXISTS,/* rdi=path, rsi=is_dir_flag   -> rax=0/1         */
    RT_MKDIR,      /* rdi=path                    -> rax=1           */
    RT_LIST_DIR,   /* rdi=path                    -> rax=string[]    */
    RT_REMOVE,     /* rdi=path                    -> rax=0/1         */
    RT_RENAME,     /* rdi=from, rsi=to            -> rax=1           */
    RT_CHMOD,      /* rdi=path, rsi=mode          -> rax=1           */
    RT_STRTOD,     /* rdi=ptr                     -> rax=f64 bits    */
    RT_EXEC,       /* rdi=cmd                     -> rax=obj{code,out} */
    RT_SHA256,     /* rdi=str                     -> rax=hex64 str   */
    RT_NET_HTTP,   /* rdi=url, rsi=post_body(or 0)-> rax=body, rdx=len */
    RT_TCP_LISTEN, /* rdi=host, rsi=port          -> rax=fd or -1    */
    RT_TCP_ACCEPT, /* rdi=server_fd               -> rax=fd or -1    */
    RT_TCP_CONNECT,/* rdi=host, rsi=port          -> rax=fd or -1    */
    RT_TCP_READ,   /* rdi=fd, rsi=max_bytes       -> rax=str         */
    RT_TCP_WRITE,  /* rdi=fd, rsi=str             -> rax=bytes or -1 */
    RT_TCP_CLOSE,  /* rdi=fd                      -> rax=0/1         */
    RT_TCP_PEER,   /* rdi=fd                      -> rax="ip:port"   */
    RT_TCP_PORT,   /* rdi=fd                      -> rax=port or -1  */
    RT_HTTP_READ_REQ,  /* rdi=fd                  -> rax=obj or 0    */
    RT_HTTP_SEND_RESP, /* rdi=fd, rsi=st, rdx=ct, rcx=body -> rax=n  */
    RT_HTTP_RESPOND,   /* rdi=fd, rsi=st, rdx=hdrs, rcx=body -> rax=n*/
    RT_TIME_MS,    /*                             -> rax=epoch_ms    */
    RT_SLEEP_MS,   /* rdi=ms                      -> rax=0           */
    RT_COUNT
} RtId;

/* Array header layout, in bytes from the array pointer. */
#define ARR_COUNT  0
#define ARR_CAP    8
#define ARR_KIND   16
#define ARR_DATA   24
#define ARR_KINDS  32
#define ARR_HEADER 40

/* Object header layout. A slot is three quads: key ptr, value, kind. */
#define OBJ_COUNT   0
#define OBJ_CAP     8
#define OBJ_SLOTS   16
#define OBJ_HEADER  24
#define SLOT_KEY    0
#define SLOT_VAL    8
#define SLOT_KIND   16
#define SLOT_SIZE   24

/* Unified runtime value / array-element kinds shared across arrays & objects. */
enum {
    VK_INT     = 0,
    VK_FLOAT   = 1,
    VK_STRING  = 2,
    VK_BOOL    = 3,
    VK_NULL    = 4,
    VK_ARRAY   = 5,
    VK_OBJECT  = 6,
    VK_DYNAMIC = 7,

    AK_INT     = VK_INT,
    AK_FLOAT   = VK_FLOAT,
    AK_STRING  = VK_STRING,
    AK_BOOL    = VK_BOOL,
    AK_NULL    = VK_NULL,
    AK_ARRAY   = VK_ARRAY,
    AK_OBJECT  = VK_OBJECT,
    AK_DYNAMIC = VK_DYNAMIC
};

typedef enum {
    X64_OS_LINUX   = 0,
    X64_OS_WINDOWS = 1,
    X64_OS_ANDROID = 2
} X64Os;

typedef struct { size_t site; int id; }      RtFix;
typedef struct { size_t site; char *name; }  FnFix;
typedef struct { char *name; size_t off; }   FnDef;
typedef struct { size_t site; size_t off; }  DataFix;

typedef struct {
    int     os;                   /* X64_OS_LINUX, X64_OS_WINDOWS, or X64_OS_ANDROID */
    Buf     text;                 /* entry stub + runtime + user code */
    Buf     rodata;               /* string literals, appended to text at the end */
    size_t  rt_off[RT_COUNT];

    RtFix   *rtfix;   int rtfix_n,   rtfix_cap;
    FnFix   *fnfix;   int fnfix_n,   fnfix_cap;
    FnDef   *fns;     int fns_n,     fns_cap;
    DataFix *dfix;    int dfix_n,    dfix_cap;
    DataFix *bfix;    int bfix_n,    bfix_cap;
    RtFix   *winfix;  int winfix_n,  winfix_cap;

    char    err[256];             /* first unsupported construct, if any */
    int     failed;
} NCtx;

/* Emit `call <runtime routine>`, recording a fixup. */
void nc_call_rt(NCtx *c, RtId id);

/* Emit `call <user function>` by name, recording a fixup. */
void nc_call_fn(NCtx *c, const char *name);

/* Emit `call [rip + iat_slot]` for a Windows kernel32.dll WinApiId. */
void nc_call_win(NCtx *c, int win_api_id);

/* Record that a user function starts at the current end of the text. */
void nc_define_fn(NCtx *c, const char *name);

/* Add bytes to the literal pool, returning their offset within it.
   Identical literals are shared. */
size_t nc_intern(NCtx *c, const void *bytes, size_t n);
size_t nc_intern_str(NCtx *c, const char *s);   /* interns s including its NUL */

/* Emit `mov reg, <absolute address of literal-pool offset>`, recording a
   fixup for when the pool's final address is known. */
void nc_load_data(NCtx *c, int reg, size_t rodata_off);

/* Emit `mov reg, <absolute address of BSS offset>`, recording a fixup
   resolved to X64_BSS_BASE + off on Linux/Android or .bss VA + off on Windows. */
void nc_load_bss(NCtx *c, int reg, size_t bss_off);

/* Convenience: intern `s` and load its address into `reg`. */
void nc_load_cstr(NCtx *c, int reg, const char *s);

/* Record the first construct the backend cannot compile. Codegen keeps going
   afterwards so the caller gets one clear reason rather than a cascade. */
void nc_fail(NCtx *c, const char *fmt, ...);

/* Emit every runtime routine into c->text and fill in c->rt_off. */
void nc_emit_runtime(NCtx *c);

/* Resolve all recorded fixups. Call once, after the literal pool has been
   appended to the text buffer at `rodata_off`. On Windows, rodata/bss/IAT
   fixups are patched by pe64_write instead. */
void nc_resolve(NCtx *c, size_t rodata_off);

/* Windows PE32+ OS-facing runtime emitters (x64_win_runtime.c) */
void emit_win_alloc(NCtx *c);
void emit_win_write(NCtx *c);
void emit_win_ewrite(NCtx *c);
void emit_win_die(NCtx *c);
void emit_win_args(NCtx *c);
void emit_win_env(NCtx *c);
void emit_win_read_file(NCtx *c);
void emit_win_read_bytes(NCtx *c);
void emit_win_write_file(NCtx *c);
void emit_win_write_bytes(NCtx *c);
void emit_win_file_exists(NCtx *c);
void emit_win_mkdir(NCtx *c);
void emit_win_remove(NCtx *c);
void emit_win_rename(NCtx *c);
void emit_win_chmod(NCtx *c);
void emit_win_list_dir(NCtx *c);
void emit_win_exec(NCtx *c);
void emit_win_net_http(NCtx *c);
void emit_win_tcp_stub(NCtx *c);
void emit_win_time_ms(NCtx *c);
void emit_win_sleep_ms(NCtx *c);

#endif /* SUB_X64_INTERNAL_H */
