/* ============================================================
   SUB Universal Polyglot Bridge & Foreign Library Engine
   ------------------------------------------------------------
   Lets SUB programs import and call libraries from ANY other
   language ecosystem directly and naturally:
     - Python  ("python:torch", "python:tensorflow", "python:numpy", ...)
     - Node/JS ("js:lodash", "js:crypto", "js:path", ...)
     - Rust    ("rust:candle_core", or compiled Cargo cdylib crates)
     - C / C++ ("c:libm.so.6", "./libfast.so", .dylib, .dll)

   Architecture:
     - Python & Node.js use persistent bidirectional JSON-RPC
       worker processes with live opaque remote object handles
       (so PyTorch/TF tensors, models, and JS instances stay
       alive in their native runtimes with automatic GC when
       SUB drops the last reference).
     - C / C++ / Rust shared libraries load directly in-process
       via dlopen / LoadLibraryA with zero external FFI deps.
   ============================================================ */

#ifndef SUB_FOREIGN_H
#define SUB_FOREIGN_H

#include "interpreter.h"

typedef enum {
    FOREIGN_PYTHON = 1,
    FOREIGN_JS     = 2,
    FOREIGN_C      = 3,
    FOREIGN_RUST   = 4
} ForeignLang;

/* Typed C-ABI parameter/return descriptor for native dlopen/LoadLibrary FFI */
typedef enum {
    FFI_VOID = 0,
    FFI_I64  = 1,
    FFI_F64  = 2,
    FFI_STR  = 3,
    FFI_PTR  = 4
} ForeignCAbiType;

typedef struct ForeignCBinding {
    char                    *name;
    void                    *sym;
    ForeignCAbiType          ret_type;
    ForeignCAbiType          arg_types[6];
    int                      arg_count;
    struct ForeignCBinding  *next;
} ForeignCBinding;

typedef struct SubForeign {
    ForeignLang       lang;
    int               refcount;
    long long         handle_id;     /* worker handle table ID (Python/JS) */
    char             *type_desc;     /* e.g. "python:torch.Tensor", "js:Hash", "c:library" */
    char             *repr_str;      /* human-readable summary */
    void             *dl_handle;     /* dlopen / HMODULE for C/Rust libraries */
    void             *bridge_sym;    /* optional char*(*)(const char*) JSON-RPC symbol */
    void             *free_sym;      /* optional void(*)(char*) free symbol for bridge_sym */
    ForeignCBinding  *bindings;      /* bound typed C symbols on this library */
} SubForeign;

/* Lifecycle */
void   foreign_retain(SubForeign *f);
void   foreign_release(SubForeign *f);
void   foreign_shutdown(void);

/* Core Operations */
SubVal foreign_import(const char *lang_name, const char *spec);
SubVal foreign_getattr(SubForeign *f, const char *attr);
int    foreign_setattr(SubForeign *f, const char *attr, SubVal val);
SubVal foreign_call_method(SubForeign *f, const char *method, SubVal *args, int argc);
SubVal foreign_call_direct(SubForeign *f, SubVal *args, int argc);
SubVal foreign_new_instance(SubForeign *f, SubVal *args, int argc);
SubVal foreign_getitem(SubForeign *f, SubVal key);
int    foreign_setitem(SubForeign *f, SubVal key, SubVal val);
long long foreign_len(SubForeign *f);
SubVal foreign_eval_code(const char *lang_name, const char *code);

/* Native C / Rust FFI Binding & Inline Crate Builder */
int    foreign_bind_c(SubForeign *f, const char *sym_name, const char *ret_t,
                      const char **arg_ts, int argc);
SubVal foreign_call_c_oneshot(SubForeign *f, const char *sym_name, const char *ret_t,
                              const char **arg_ts, SubVal *args, int argc);
SubVal foreign_build_rust_crate(const char *crate_name, SubVal deps_obj, const char *rust_src);

/* Package Installation (used by both `foreign_install()` builtin and `sub install` CLI) */
int         foreign_global_pkgs_dir(char *buf, size_t sz);
int         foreign_install_pkg(const char *lang_name, const char *pkg_spec);
int         foreign_install_pkg_ex(const char *lang_name, const char *pkg_spec, int is_global);
int         foreign_update_pkg(const char *lang_name, const char *pkg_spec, int is_global);
int         foreign_uninstall_pkg(const char *lang_name, const char *pkg_spec, int is_global);
int         foreign_list_pkgs(void);
int         foreign_list_pkgs_ex(int scope_mode, int as_json);
const char *foreign_python_installer_name(void);

/* Helper: wrap a SUB object as a keyword-argument bag for Python calls */
SubVal foreign_make_kwargs(SubVal obj);

/* Bridge error reporter (defined in interpreter.c so errors obey try/tx) */
void   interp_foreign_error(const char *msg);

#endif /* SUB_FOREIGN_H */
