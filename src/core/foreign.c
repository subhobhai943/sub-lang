/* ============================================================
   SUB Universal Polyglot Bridge & Foreign Library Engine
   Supports Python, Node.js/npm, Rust crates, and native C/C++
   shared libraries (.so / .dylib / .dll).
   ============================================================ */

#define _GNU_SOURCE
#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  define TokenType SubWin32TokenType
#  include <windows.h>
#  undef TokenType
#  undef ERROR
#  undef CONST
#  undef IN
#  undef OUT
#  undef DELETE
#  undef VOID
#  undef interface
#  include <direct.h>
#  include <io.h>
#  include <process.h>
#  define sub_mkdir(p) _mkdir(p)
#  define SUB_DYLIB_EXT ".dll"
#  ifdef _MSC_VER
#    define strdup _strdup
#  endif
#endif

#include "foreign.h"
#include "module.h"
#include "sub_fast.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <sys/stat.h>

#ifndef _WIN32
#  include <unistd.h>
#  include <fcntl.h>
#  include <signal.h>
#  include <dlfcn.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <dirent.h>
#  define sub_mkdir(p) mkdir((p), 0755)
#  ifdef __APPLE__
#    define SUB_DYLIB_EXT ".dylib"
#  else
#    define SUB_DYLIB_EXT ".so"
#  endif
#endif

/* Runtime bridge helpers provided by interpreter.c */
extern SubVal interp_make_array(void);
extern SubVal interp_make_object(void);
extern void   interp_array_push(SubArray *arr, SubVal item);
extern void   interp_object_set(SubObject *obj, const char *k, SubVal v);
extern void   interp_val_free(SubVal v);
extern SubVal interp_val_copy(SubVal v);

static SubVal make_null_v(void) { SubVal v; memset(&v, 0, sizeof(v)); v.type = VAL_NULL; return v; }
static SubVal make_bool_v(int b) { SubVal v = make_null_v(); v.type = VAL_BOOL; v.bv = b ? 1 : 0; return v; }
static SubVal make_int_v(long long i) { SubVal v = make_null_v(); v.type = VAL_INT; v.iv = i; return v; }
static SubVal make_float_v(double d) { SubVal v = make_null_v(); v.type = VAL_FLOAT; v.fv = d; return v; }
static SubVal make_str_v(const char *s) {
    SubVal v = make_null_v();
    v.type = VAL_STRING;
    v.sv = strdup(s ? s : "");
    return v;
}
static SubVal make_foreign_v(SubForeign *f) {
    SubVal v = make_null_v();
    v.type = VAL_FOREIGN;
    v.foreign = f;
    return v;
}

static int file_exists_path(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0;
}

static int is_dir_path(const char *path) {
    struct stat st;
    if (!path || stat(path, &st) != 0) return 0;
#ifdef _WIN32
    return (st.st_mode & _S_IFDIR) != 0;
#else
    return S_ISDIR(st.st_mode);
#endif
}

static int is_reg_path(const char *path) {
    struct stat st;
    if (!path || stat(path, &st) != 0) return 0;
#ifdef _WIN32
    return (st.st_mode & _S_IFREG) != 0;
#else
    return S_ISREG(st.st_mode);
#endif
}

int foreign_global_pkgs_dir(char *buf, size_t sz) {
    return module_global_pkgs_dir(buf, sz);
}

static void ensure_dir(const char *path) {
    if (!path || !*path) return;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
#ifdef _WIN32
            if (p == tmp + 2 && tmp[1] == ':') continue;
#endif
            char c = *p;
            *p = '\0';
            sub_mkdir(tmp);
            *p = c;
        }
    }
    sub_mkdir(tmp);
}

static int copy_file_simple(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return 0;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return 0; }
    char buf[8192];
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    }
    if (ferror(in)) ok = 0;
    fclose(in);
    if (fclose(out) != 0) ok = 0;
    return ok;
}

static int copy_dir_recursive(const char *src, const char *dst) {
    ensure_dir(dst);
#ifdef _WIN32
    char pattern[2048];
    int wp = snprintf(pattern, sizeof(pattern), "%s\\*", src);
    if (wp <= 0 || (size_t)wp >= sizeof(pattern)) return 0;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ok = 1;
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        if (strcmp(fd.cFileName, ".git") == 0) continue;
        char ssub[2048], dsub[2048];
        int ws = snprintf(ssub, sizeof(ssub), "%s\\%s", src, fd.cFileName);
        int wd = snprintf(dsub, sizeof(dsub), "%s\\%s", dst, fd.cFileName);
        if (ws <= 0 || (size_t)ws >= sizeof(ssub) || wd <= 0 || (size_t)wd >= sizeof(dsub)) { ok = 0; continue; }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!copy_dir_recursive(ssub, dsub)) ok = 0;
        } else {
            if (!copy_file_simple(ssub, dsub)) ok = 0;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return ok;
#else
    DIR *d = opendir(src);
    if (!d) return 0;
    int ok = 1;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (strcmp(ent->d_name, ".git") == 0) continue;
        char ssub[2048], dsub[2048];
        int ws = snprintf(ssub, sizeof(ssub), "%s/%s", src, ent->d_name);
        int wd = snprintf(dsub, sizeof(dsub), "%s/%s", dst, ent->d_name);
        if (ws <= 0 || (size_t)ws >= sizeof(ssub) || wd <= 0 || (size_t)wd >= sizeof(dsub)) { ok = 0; continue; }
        if (is_dir_path(ssub)) {
            if (!copy_dir_recursive(ssub, dsub)) ok = 0;
        } else if (is_reg_path(ssub)) {
            if (!copy_file_simple(ssub, dsub)) ok = 0;
        }
    }
    closedir(d);
    return ok;
#endif
}

static int remove_path_recursive(const char *path) {
    if (!path || !*path || !file_exists_path(path)) return 0;
    if (!is_dir_path(path)) {
        return remove(path) == 0;
    }
#ifdef _WIN32
    char pattern[2048];
    int wp = snprintf(pattern, sizeof(pattern), "%s\\*", path);
    if (wp > 0 && (size_t)wp < sizeof(pattern)) {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pattern, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
                char sub[2048];
                int ws = snprintf(sub, sizeof(sub), "%s\\%s", path, fd.cFileName);
                if (ws > 0 && (size_t)ws < sizeof(sub)) remove_path_recursive(sub);
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
    }
    return _rmdir(path) == 0;
#else
    DIR *d = opendir(path);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char sub[2048];
            int ws = snprintf(sub, sizeof(sub), "%s/%s", path, ent->d_name);
            if (ws > 0 && (size_t)ws < sizeof(sub)) remove_path_recursive(sub);
        }
        closedir(d);
    }
    return rmdir(path) == 0;
#endif
}

/* ================================================================
   Dynamic String Buffer & RFC 8259 JSON Serializer / Parser
   ================================================================ */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} JBuf;

static void jbuf_init(JBuf *b) {
    b->cap = 256;
    b->len = 0;
    b->data = malloc(b->cap);
    if (b->data) b->data[0] = '\0';
}

static void jbuf_append_n(JBuf *b, const char *s, size_t n) {
    if (!b->data) return;
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap * 2;
        while (nc < b->len + n + 1) nc *= 2;
        char *grown = realloc(b->data, nc);
        if (!grown) return;
        b->data = grown;
        b->cap = nc;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void jbuf_append(JBuf *b, const char *s) {
    jbuf_append_n(b, s, strlen(s));
}

static void jbuf_append_json_str(JBuf *b, const char *s) {
    jbuf_append_n(b, "\"", 1);
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            unsigned char c = *p;
            if (c == '"')       jbuf_append_n(b, "\\\"", 2);
            else if (c == '\\') jbuf_append_n(b, "\\\\", 2);
            else if (c == '\b') jbuf_append_n(b, "\\b", 2);
            else if (c == '\f') jbuf_append_n(b, "\\f", 2);
            else if (c == '\n') jbuf_append_n(b, "\\n", 2);
            else if (c == '\r') jbuf_append_n(b, "\\r", 2);
            else if (c == '\t') jbuf_append_n(b, "\\t", 2);
            else if (c < 0x20) {
                char esc[8];
                snprintf(esc, sizeof(esc), "\\u%04x", c);
                jbuf_append_n(b, esc, 6);
            } else {
                char ch = (char)c;
                jbuf_append_n(b, &ch, 1);
            }
        }
    }
    jbuf_append_n(b, "\"", 1);
}

static void jbuf_append_val_rec(JBuf *b, SubVal v, int depth) {
    char num[64];
    if (depth > 64) {
        jbuf_append(b, "null");
        return;
    }
    switch (v.type) {
    case VAL_NULL:
        jbuf_append(b, "null");
        break;
    case VAL_BOOL:
        jbuf_append(b, v.bv ? "true" : "false");
        break;
    case VAL_INT:
        snprintf(num, sizeof(num), "%lld", v.iv);
        jbuf_append(b, num);
        break;
    case VAL_FLOAT:
        if (isnan(v.fv) || isinf(v.fv)) jbuf_append(b, "null");
        else {
            snprintf(num, sizeof(num), "%.17g", v.fv);
            jbuf_append(b, num);
        }
        break;
    case VAL_STRING:
        jbuf_append_json_str(b, v.sv ? v.sv : "");
        break;
    case VAL_ARRAY:
        jbuf_append_n(b, "[", 1);
        if (v.arr) {
            for (int i = 0; i < v.arr->count; i++) {
                if (i > 0) jbuf_append_n(b, ",", 1);
                jbuf_append_val_rec(b, v.arr->items[i], depth + 1);
            }
        }
        jbuf_append_n(b, "]", 1);
        break;
    case VAL_OBJECT:
        jbuf_append_n(b, "{", 1);
        if (v.obj) {
            for (int i = 0; i < v.obj->count; i++) {
                if (i > 0) jbuf_append_n(b, ",", 1);
                jbuf_append_json_str(b, v.obj->keys[i]);
                jbuf_append_n(b, ":", 1);
                jbuf_append_val_rec(b, v.obj->values[i], depth + 1);
            }
        }
        jbuf_append_n(b, "}", 1);
        break;
    case VAL_FOREIGN:
        if (v.foreign) {
            snprintf(num, sizeof(num), "{\"__sub_handle\":%lld}", v.foreign->handle_id);
            jbuf_append(b, num);
        } else {
            jbuf_append(b, "null");
        }
        break;
    default:
        jbuf_append(b, "null");
        break;
    }
}

/* ---- Minimal Recursive-Descent JSON Parser -> SubVal ---- */

typedef struct {
    const char *p;
    ForeignLang lang;
} JParser;

static void jp_skip_ws(JParser *jp) {
    while (*jp->p && (*jp->p == ' ' || *jp->p == '\t' || *jp->p == '\r' || *jp->p == '\n'))
        jp->p++;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *jp_parse_string_raw(JParser *jp) {
    if (*jp->p != '"') return NULL;
    jp->p++;
    JBuf b;
    jbuf_init(&b);
    while (*jp->p && *jp->p != '"') {
        if (*jp->p == '\\') {
            jp->p++;
            char c = *jp->p;
            if (!c) break;
            jp->p++;
            switch (c) {
            case '"':  jbuf_append_n(&b, "\"", 1); break;
            case '\\': jbuf_append_n(&b, "\\", 1); break;
            case '/':  jbuf_append_n(&b, "/", 1);  break;
            case 'b':  jbuf_append_n(&b, "\b", 1); break;
            case 'f':  jbuf_append_n(&b, "\f", 1); break;
            case 'n':  jbuf_append_n(&b, "\n", 1); break;
            case 'r':  jbuf_append_n(&b, "\r", 1); break;
            case 't':  jbuf_append_n(&b, "\t", 1); break;
            case 'u': {
                int h0 = jp->p[0] ? hex_val(jp->p[0]) : -1;
                int h1 = (h0 >= 0 && jp->p[1]) ? hex_val(jp->p[1]) : -1;
                int h2 = (h1 >= 0 && jp->p[2]) ? hex_val(jp->p[2]) : -1;
                int h3 = (h2 >= 0 && jp->p[3]) ? hex_val(jp->p[3]) : -1;
                if (h3 >= 0) {
                    unsigned int cp = (unsigned int)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    jp->p += 4;
                    char u8[4];
                    if (cp < 0x80) {
                        u8[0] = (char)cp;
                        jbuf_append_n(&b, u8, 1);
                    } else if (cp < 0x800) {
                        u8[0] = (char)(0xC0 | (cp >> 6));
                        u8[1] = (char)(0x80 | (cp & 0x3F));
                        jbuf_append_n(&b, u8, 2);
                    } else {
                        u8[0] = (char)(0xE0 | (cp >> 12));
                        u8[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        u8[2] = (char)(0x80 | (cp & 0x3F));
                        jbuf_append_n(&b, u8, 3);
                    }
                }
                break;
            }
            default:
                jbuf_append_n(&b, &c, 1);
                break;
            }
        } else {
            const char *start = jp->p;
            while (*jp->p && *jp->p != '"' && *jp->p != '\\') jp->p++;
            jbuf_append_n(&b, start, (size_t)(jp->p - start));
        }
    }
    if (*jp->p == '"') jp->p++;
    return b.data;
}

static SubForeign *foreign_new_handle(ForeignLang lang, long long id,
                                      const char *type_desc, const char *repr_str) {
    SubForeign *f = calloc(1, sizeof(SubForeign));
    if (!f) return NULL;
    f->lang      = lang;
    f->refcount  = 1;
    f->handle_id = id;
    f->type_desc = strdup(type_desc ? type_desc : "foreign");
    f->repr_str  = strdup(repr_str ? repr_str : "<foreign>");
    return f;
}

static SubVal jp_parse_value(JParser *jp);

static SubVal jp_parse_object(JParser *jp) {
    jp->p++; /* '{' */
    jp_skip_ws(jp);
    SubVal obj = interp_make_object();
    if (*jp->p == '}') { jp->p++; return obj; }
    while (*jp->p) {
        jp_skip_ws(jp);
        if (*jp->p != '"') break;
        char *key = jp_parse_string_raw(jp);
        jp_skip_ws(jp);
        if (*jp->p == ':') jp->p++;
        SubVal val = jp_parse_value(jp);
        interp_object_set(obj.obj, key ? key : "", val);
        free(key);
        jp_skip_ws(jp);
        if (*jp->p == ',') { jp->p++; continue; }
        if (*jp->p == '}') { jp->p++; break; }
        break;
    }

    /* Check if this JSON object encodes a live remote foreign handle */
    if (obj.obj) {
        int hi = -1, ti = -1, ri = -1;
        for (int i = 0; i < obj.obj->count; i++) {
            if (strcmp(obj.obj->keys[i], "__sub_handle") == 0) hi = i;
            else if (strcmp(obj.obj->keys[i], "__sub_type") == 0) ti = i;
            else if (strcmp(obj.obj->keys[i], "__sub_repr") == 0) ri = i;
        }
        if (hi >= 0 && obj.obj->values[hi].type == VAL_INT) {
            long long hid = obj.obj->values[hi].iv;
            const char *td = (ti >= 0 && obj.obj->values[ti].type == VAL_STRING)
                                 ? obj.obj->values[ti].sv : "foreign";
            const char *rp = (ri >= 0 && obj.obj->values[ri].type == VAL_STRING)
                                 ? obj.obj->values[ri].sv : "<foreign>";
            SubForeign *fh = foreign_new_handle(jp->lang, hid, td, rp);
            interp_val_free(obj);
            return make_foreign_v(fh);
        }
    }
    return obj;
}

static SubVal jp_parse_array(JParser *jp) {
    jp->p++; /* '[' */
    jp_skip_ws(jp);
    SubVal arr = interp_make_array();
    if (*jp->p == ']') { jp->p++; return arr; }
    while (*jp->p) {
        SubVal item = jp_parse_value(jp);
        interp_array_push(arr.arr, item);
        jp_skip_ws(jp);
        if (*jp->p == ',') { jp->p++; continue; }
        if (*jp->p == ']') { jp->p++; break; }
        break;
    }
    return arr;
}

static SubVal jp_parse_value(JParser *jp) {
    jp_skip_ws(jp);
    char c = *jp->p;
    if (c == '"') {
        char *s = jp_parse_string_raw(jp);
        SubVal v = make_null_v();
        v.type = VAL_STRING;
        v.sv = s ? s : strdup("");
        return v;
    }
    if (c == '{') return jp_parse_object(jp);
    if (c == '[') return jp_parse_array(jp);
    if (strncmp(jp->p, "true", 4) == 0)  { jp->p += 4; return make_bool_v(1); }
    if (strncmp(jp->p, "false", 5) == 0) { jp->p += 5; return make_bool_v(0); }
    if (strncmp(jp->p, "null", 4) == 0)  { jp->p += 4; return make_null_v(); }
    if (c == '-' || isdigit((unsigned char)c)) {
        const char *start = jp->p;
        if (*jp->p == '-') jp->p++;
        while (isdigit((unsigned char)*jp->p)) jp->p++;
        int is_float = 0;
        if (*jp->p == '.') {
            is_float = 1;
            jp->p++;
            while (isdigit((unsigned char)*jp->p)) jp->p++;
        }
        if (*jp->p == 'e' || *jp->p == 'E') {
            is_float = 1;
            jp->p++;
            if (*jp->p == '+' || *jp->p == '-') jp->p++;
            while (isdigit((unsigned char)*jp->p)) jp->p++;
        }
        if (is_float) return make_float_v(strtod(start, NULL));
        return make_int_v(strtoll(start, NULL, 10));
    }
    return make_null_v();
}

static SubVal json_to_subval(const char *json, ForeignLang lang) {
    if (!json) return make_null_v();
    JParser jp = {json, lang};
    return jp_parse_value(&jp);
}

/* ================================================================
   Embedded Zero-Dependency Worker Scripts (Python & Node.js)
   ================================================================ */

static const char *PYTHON_WORKER_SCRIPT =
"import sys, os, glob, site, json, importlib, traceback\n"
"_groot = os.environ.get('SUB_HOME') or os.path.expanduser('~/.sub_pkgs')\n"
"_extra_paths = [\n"
"    '.sub_pkgs/python_site',\n"
"    '.sub_pkgs/python/Lib/site-packages',\n"
"] + sorted(glob.glob('.sub_pkgs/python/lib/python*/site-packages')) + [\n"
"    os.path.join(_groot, 'python_site'),\n"
"    os.path.join(_groot, 'python', 'Lib', 'site-packages'),\n"
"] + sorted(glob.glob(os.path.join(_groot, 'python', 'lib', 'python*', 'site-packages')))\n"
"_before = list(sys.path)\n"
"_added = []\n"
"for _p in _extra_paths:\n"
"    if os.path.isdir(_p):\n"
"        _ap = os.path.abspath(_p)\n"
"        _prev = len(sys.path)\n"
"        site.addsitedir(_ap)\n"
"        for _item in sys.path[_prev:]:\n"
"            if _item not in _added:\n"
"                _added.append(_item)\n"
"        if _ap not in _added:\n"
"            _added.append(_ap)\n"
"sys.path[:] = _added + [_p for _p in _before if _p not in _added]\n"
"HANDLES = {}\n"
"NEXT_ID = 1\n"
"def box(v):\n"
"    global NEXT_ID\n"
"    hid = NEXT_ID\n"
"    NEXT_ID += 1\n"
"    HANDLES[hid] = v\n"
"    t = type(v)\n"
"    tm = getattr(t, '__module__', None)\n"
"    tn = (tm + '.' if tm not in ('builtins', None) else '') + getattr(t, '__qualname__', t.__name__)\n"
"    try:\n"
"        rp = repr(v)\n"
"        if len(rp) > 160: rp = rp[:157] + '...'\n"
"    except Exception:\n"
"        rp = '<python:' + tn + '>'\n"
"    return {'__sub_handle': hid, '__sub_type': 'python:' + tn, '__sub_repr': rp}\n"
"def to_wire(v, depth=0):\n"
"    if depth > 24: return box(v)\n"
"    if v is None or isinstance(v, bool): return v\n"
"    if isinstance(v, int): return v\n"
"    if isinstance(v, float):\n"
"        return None if (v != v or v == float('inf') or v == float('-inf')) else v\n"
"    if isinstance(v, str): return v\n"
"    if type(v) is list or isinstance(v, tuple):\n"
"        return [to_wire(x, depth + 1) for x in v]\n"
"    if type(v) is dict and all(isinstance(k, str) for k in v.keys()):\n"
"        return {k: to_wire(val, depth + 1) for k, val in v.items()}\n"
"    return box(v)\n"
"def from_wire(v):\n"
"    if isinstance(v, dict):\n"
"        if '__sub_handle' in v and len(v) == 1:\n"
"            return HANDLES[v['__sub_handle']]\n"
"        return {k: from_wire(val) for k, val in v.items()}\n"
"    if isinstance(v, list):\n"
"        return [from_wire(x) for x in v]\n"
"    return v\n"
"def split_args(raw_args):\n"
"    pos = []\n"
"    kw = {}\n"
"    for a in raw_args:\n"
"        if isinstance(a, dict) and a.get('__sub_kwargs') is True and isinstance(a.get('map'), dict):\n"
"            for k, val in a['map'].items():\n"
"                kw[str(k)] = from_wire(val)\n"
"        else:\n"
"            pos.append(from_wire(a))\n"
"    return pos, kw\n"
"EVAL_NS = {'__name__': '__main__'}\n"
"for raw in sys.stdin:\n"
"    raw = raw.strip()\n"
"    if not raw: continue\n"
"    try:\n"
"        req = json.loads(raw)\n"
"        op = req.get('op')\n"
"        if op == 'shutdown':\n"
"            sys.stdout.write(json.dumps({'ok': True, 'val': None}) + '\\n')\n"
"            sys.stdout.flush()\n"
"            break\n"
"        elif op == 'release':\n"
"            HANDLES.pop(req.get('id'), None)\n"
"            continue\n"
"        elif op == 'import':\n"
"            mod = importlib.import_module(req['spec'])\n"
"            res = box(mod)\n"
"        elif op == 'getattr':\n"
"            obj = HANDLES[req['id']]\n"
"            res = to_wire(getattr(obj, req['attr']))\n"
"        elif op == 'setattr':\n"
"            obj = HANDLES[req['id']]\n"
"            setattr(obj, req['attr'], from_wire(req['val']))\n"
"            res = None\n"
"        elif op == 'call_method':\n"
"            obj = HANDLES[req['id']]\n"
"            fn = getattr(obj, req['method'])\n"
"            pos, kw = split_args(req.get('args', []))\n"
"            res = to_wire(fn(*pos, **kw))\n"
"        elif op == 'call_handle':\n"
"            fn = HANDLES[req['id']]\n"
"            pos, kw = split_args(req.get('args', []))\n"
"            res = to_wire(fn(*pos, **kw))\n"
"        elif op == 'getitem':\n"
"            obj = HANDLES[req['id']]\n"
"            res = to_wire(obj[from_wire(req['key'])])\n"
"        elif op == 'setitem':\n"
"            obj = HANDLES[req['id']]\n"
"            obj[from_wire(req['key'])] = from_wire(req['val'])\n"
"            res = None\n"
"        elif op == 'len':\n"
"            obj = HANDLES[req['id']]\n"
"            res = len(obj)\n"
"        elif op == 'eval':\n"
"            code = req['code']\n"
"            try:\n"
"                res = to_wire(eval(code, EVAL_NS, EVAL_NS))\n"
"            except SyntaxError:\n"
"                exec(code, EVAL_NS, EVAL_NS)\n"
"                res = to_wire(EVAL_NS.get('_sub_result', None))\n"
"        else:\n"
"            raise ValueError('unknown bridge op: ' + str(op))\n"
"        sys.stdout.write(json.dumps({'ok': True, 'val': res}) + '\\n')\n"
"        sys.stdout.flush()\n"
"    except Exception as e:\n"
"        msg = type(e).__name__ + ': ' + str(e)\n"
"        sys.stdout.write(json.dumps({'ok': False, 'err': msg}) + '\\n')\n"
"        sys.stdout.flush()\n";

static const char *NODE_WORKER_SCRIPT =
"const readline = require('readline');\n"
"const path = require('path');\n"
"const fs = require('fs');\n"
"const os = require('os');\n"
"const { pathToFileURL } = require('url');\n"
"const _groot = process.env.SUB_HOME || path.join(os.homedir(), '.sub_pkgs');\n"
"const _nmDirs = [path.resolve('.sub_pkgs/js/node_modules'), path.resolve(_groot, 'js', 'node_modules')];\n"
"for (let i = _nmDirs.length - 1; i >= 0; i--) {\n"
"  if (fs.existsSync(_nmDirs[i]) && !module.paths.includes(_nmDirs[i])) module.paths.unshift(_nmDirs[i]);\n"
"}\n"
"async function _loadModule(spec) {\n"
"  try { return require(spec); } catch (_) {}\n"
"  try { return await import(spec); } catch (_) {}\n"
"  for (const nm of _nmDirs) {\n"
"    const pkgDir = path.join(nm, spec);\n"
"    if (!fs.existsSync(pkgDir)) continue;\n"
"    try { return require(pkgDir); } catch (_) {}\n"
"    try {\n"
"      const pj = JSON.parse(fs.readFileSync(path.join(pkgDir, 'package.json'), 'utf8'));\n"
"      let rel = pj.module || pj.main || 'index.js';\n"
"      if (pj.exports) {\n"
"        const rootExp = typeof pj.exports === 'string' ? pj.exports : (pj.exports['.'] || null);\n"
"        if (typeof rootExp === 'string') rel = rootExp;\n"
"        else if (rootExp && typeof rootExp === 'object') rel = rootExp.import || rootExp.default || rootExp.require || rel;\n"
"      }\n"
"      const full = path.resolve(pkgDir, rel);\n"
"      if (fs.existsSync(full)) return await import(pathToFileURL(full).href);\n"
"    } catch (_) {}\n"
"    for (const f of ['index.mjs', 'index.js']) {\n"
"      const full = path.join(pkgDir, f);\n"
"      if (fs.existsSync(full)) return await import(pathToFileURL(full).href);\n"
"    }\n"
"  }\n"
"  return require(spec);\n"
"}\n"
"const HANDLES = new Map();\n"
"let NEXT_ID = 1;\n"
"function box(v) {\n"
"  const id = NEXT_ID++;\n"
"  HANDLES.set(id, v);\n"
"  const ctor = (v && v.constructor && v.constructor.name) ? v.constructor.name : typeof v;\n"
"  let rp = '<js:' + ctor + '>';\n"
"  try { const s = String(v); if (s && s !== '[object Object]') rp = s.slice(0, 160); } catch (_) {}\n"
"  return { __sub_handle: id, __sub_type: 'js:' + ctor, __sub_repr: rp };\n"
"}\n"
"function isPlainObj(v) {\n"
"  if (!v || typeof v !== 'object') return false;\n"
"  const p = Object.getPrototypeOf(v);\n"
"  return p === Object.prototype || p === null;\n"
"}\n"
"function toWire(v, depth = 0) {\n"
"  if (depth > 24) return box(v);\n"
"  if (v === null || v === undefined) return null;\n"
"  const t = typeof v;\n"
"  if (t === 'boolean' || t === 'string') return v;\n"
"  if (t === 'number') return Number.isFinite(v) ? v : null;\n"
"  if (t === 'bigint') return Number(v);\n"
"  if (Array.isArray(v)) return v.map(x => toWire(x, depth + 1));\n"
"  if (isPlainObj(v)) {\n"
"    const keys = Object.keys(v);\n"
"    const hasFn = keys.some(k => typeof v[k] === 'function');\n"
"    if (!hasFn) {\n"
"      const out = {};\n"
"      for (const k of keys) out[k] = toWire(v[k], depth + 1);\n"
"      return out;\n"
"    }\n"
"  }\n"
"  return box(v);\n"
"}\n"
"function fromWire(v) {\n"
"  if (Array.isArray(v)) return v.map(fromWire);\n"
"  if (v && typeof v === 'object') {\n"
"    if ('__sub_handle' in v && Object.keys(v).length === 1) return HANDLES.get(v.__sub_handle);\n"
"    if (v.__sub_kwargs === true && v.map) return fromWire(v.map);\n"
"    const out = {};\n"
"    for (const [k, val] of Object.entries(v)) out[k] = fromWire(val);\n"
"    return out;\n"
"  }\n"
"  return v;\n"
"}\n"
"const rl = readline.createInterface({ input: process.stdin, crlfDelay: Infinity });\n"
"(async () => {\n"
"  for await (const raw of rl) {\n"
"    const line = raw.trim();\n"
"    if (!line) continue;\n"
"    try {\n"
"      const req = JSON.parse(line);\n"
"      const op = req.op;\n"
"      if (op === 'shutdown') {\n"
"        process.stdout.write(JSON.stringify({ ok: true, val: null }) + '\\n');\n"
"        process.exit(0);\n"
"      }\n"
"      if (op === 'release') { HANDLES.delete(req.id); continue; }\n"
"      let res = null;\n"
"      if (op === 'import') {\n"
"        const mod = await _loadModule(req.spec);\n"
"        res = box(mod);\n"
"      } else if (op === 'getattr') {\n"
"        const obj = HANDLES.get(req.id);\n"
"        res = toWire(await obj[req.attr]);\n"
"      } else if (op === 'setattr') {\n"
"        const obj = HANDLES.get(req.id);\n"
"        obj[req.attr] = fromWire(req.val);\n"
"      } else if (op === 'call_method') {\n"
"        const obj = HANDLES.get(req.id);\n"
"        const fn = obj[req.method];\n"
"        if (typeof fn !== 'function') throw new TypeError(req.method + ' is not a function');\n"
"        const args = (req.args || []).map(fromWire);\n"
"        res = toWire(await fn.apply(obj, args));\n"
"      } else if (op === 'call_handle') {\n"
"        const fn = HANDLES.get(req.id);\n"
"        if (typeof fn !== 'function') throw new TypeError('handle is not callable');\n"
"        const args = (req.args || []).map(fromWire);\n"
"        res = toWire(await fn(...args));\n"
"      } else if (op === 'new') {\n"
"        const Ctor = HANDLES.get(req.id);\n"
"        const args = (req.args || []).map(fromWire);\n"
"        res = box(new Ctor(...args));\n"
"      } else if (op === 'getitem') {\n"
"        const obj = HANDLES.get(req.id);\n"
"        res = toWire(obj[fromWire(req.key)]);\n"
"      } else if (op === 'setitem') {\n"
"        const obj = HANDLES.get(req.id);\n"
"        obj[fromWire(req.key)] = fromWire(req.val);\n"
"      } else if (op === 'len') {\n"
"        const obj = HANDLES.get(req.id);\n"
"        res = (obj && typeof obj.length === 'number') ? obj.length : (obj && typeof obj.size === 'number' ? obj.size : Object.keys(obj || {}).length);\n"
"      } else if (op === 'eval') {\n"
"        const fn = new Function('return (async () => { return (' + req.code + '); })()');\n"
"        res = toWire(await fn());\n"
"      } else {\n"
"        throw new Error('unknown bridge op: ' + op);\n"
"      }\n"
"      process.stdout.write(JSON.stringify({ ok: true, val: res }) + '\\n');\n"
"    } catch (e) {\n"
"      const msg = (e && e.message) ? (e.name + ': ' + e.message) : String(e);\n"
"      process.stdout.write(JSON.stringify({ ok: false, err: msg }) + '\\n');\n"
"    }\n"
"  }\n"
"})();\n";

/* ================================================================
   Persistent Worker Process Manager (POSIX + Windows)
   ================================================================ */

typedef struct {
    int   active;
#ifdef _WIN32
    HANDLE h_proc;
    HANDLE h_write;
    HANDLE h_read;
#else
    pid_t pid;
    FILE *to_worker;
    FILE *from_worker;
#endif
} ForeignWorker;

static ForeignWorker g_py_worker   = {0};
static ForeignWorker g_node_worker = {0};
static int           g_shutting_down = 0;

static ForeignWorker *worker_for_lang(ForeignLang lang) {
    if (lang == FOREIGN_PYTHON) return &g_py_worker;
    if (lang == FOREIGN_JS)     return &g_node_worker;
    return NULL;
}

static const char *detect_python_exe(void) {
    static char gpy[1200];
    char gdir[1024];
#ifdef _WIN32
    if (file_exists_path(".sub_pkgs\\python\\Scripts\\python.exe"))
        return ".sub_pkgs\\python\\Scripts\\python.exe";
    if (foreign_global_pkgs_dir(gdir, sizeof(gdir))) {
        snprintf(gpy, sizeof(gpy), "%s\\python\\Scripts\\python.exe", gdir);
        if (file_exists_path(gpy)) return gpy;
    }
    return "python";
#else
    if (file_exists_path(".sub_pkgs/python/bin/python3"))
        return ".sub_pkgs/python/bin/python3";
    if (file_exists_path(".sub_pkgs/python/bin/python"))
        return ".sub_pkgs/python/bin/python";
    const char *venv = getenv("VIRTUAL_ENV");
    if (venv && *venv) {
        static char vbuf[1024];
        snprintf(vbuf, sizeof(vbuf), "%s/bin/python3", venv);
        if (file_exists_path(vbuf)) return vbuf;
        snprintf(vbuf, sizeof(vbuf), "%s/bin/python", venv);
        if (file_exists_path(vbuf)) return vbuf;
    }
    if (foreign_global_pkgs_dir(gdir, sizeof(gdir))) {
        snprintf(gpy, sizeof(gpy), "%s/python/bin/python3", gdir);
        if (file_exists_path(gpy)) return gpy;
        snprintf(gpy, sizeof(gpy), "%s/python/bin/python", gdir);
        if (file_exists_path(gpy)) return gpy;
    }
    return "python3";
#endif
}

static int worker_start(ForeignLang lang) {
    ForeignWorker *w = worker_for_lang(lang);
    if (!w) return 0;
    if (w->active) return 1;

#ifdef _WIN32
    SECURITY_ATTRIBUTES sa = { sizeof(SECURITY_ATTRIBUTES), NULL, TRUE };
    HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL;
    if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0)) {
        interp_foreign_error("failed to create pipes for foreign runtime worker");
        return 0;
    }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);

    /* Write worker script to a temp file to avoid Windows 32K cmdline escaping issues */
    char tmp_dir[MAX_PATH], script_path[MAX_PATH + 128];
    GetTempPathA(MAX_PATH, tmp_dir);
    snprintf(script_path, sizeof(script_path), "%ssub_bridge_%s_%lu.%s",
             tmp_dir, lang == FOREIGN_PYTHON ? "py" : "js",
             (unsigned long)GetCurrentProcessId(),
             lang == FOREIGN_PYTHON ? "py" : "js");
    FILE *sf = fopen(script_path, "wb");
    if (!sf) {
        CloseHandle(in_r); CloseHandle(in_w); CloseHandle(out_r); CloseHandle(out_w);
        interp_foreign_error("failed to write temporary bridge worker script");
        return 0;
    }
    fputs(lang == FOREIGN_PYTHON ? PYTHON_WORKER_SCRIPT : NODE_WORKER_SCRIPT, sf);
    fclose(sf);

    char cmd[2048];
    if (lang == FOREIGN_PYTHON)
        snprintf(cmd, sizeof(cmd), "\"%s\" -u \"%s\"", detect_python_exe(), script_path);
    else
        snprintf(cmd, sizeof(cmd), "node \"%s\"", script_path);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput  = in_r;
    si.hStdOutput = out_w;
    si.hStdError  = GetStdHandle(STD_ERROR_HANDLE);

    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (!ok) {
        CloseHandle(in_w);
        CloseHandle(out_r);
        interp_foreign_error(lang == FOREIGN_PYTHON
            ? "failed to launch Python bridge worker (is python installed?)"
            : "failed to launch Node.js bridge worker (is node installed?)");
        return 0;
    }
    CloseHandle(pi.hThread);
    w->h_proc  = pi.hProcess;
    w->h_write = in_w;
    w->h_read  = out_r;
    w->active  = 1;
    return 1;
#else
    signal(SIGPIPE, SIG_IGN);
    int in_pipe[2], out_pipe[2];
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
        interp_foreign_error("failed to create pipes for foreign runtime worker");
        return 0;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        interp_foreign_error("failed to fork foreign runtime worker");
        return 0;
    }
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        if (lang == FOREIGN_PYTHON) {
            const char *py = detect_python_exe();
            execlp(py, py, "-u", "-c", PYTHON_WORKER_SCRIPT, (char *)NULL);
            execlp("python", "python", "-u", "-c", PYTHON_WORKER_SCRIPT, (char *)NULL);
        } else {
            execlp("node", "node", "-e", NODE_WORKER_SCRIPT, (char *)NULL);
        }
        _exit(127);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);
    w->pid         = pid;
    w->to_worker   = fdopen(in_pipe[1], "w");
    w->from_worker = fdopen(out_pipe[0], "r");
    if (!w->to_worker || !w->from_worker) {
        if (w->to_worker) fclose(w->to_worker);
        if (w->from_worker) fclose(w->from_worker);
        waitpid(pid, NULL, 0);
        interp_foreign_error("failed to attach stdio streams to foreign worker");
        return 0;
    }
    w->active = 1;
    return 1;
#endif
}

static char *worker_readline(ForeignWorker *w) {
    size_t cap = 512, len = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;
#ifdef _WIN32
    char ch;
    DWORD rd = 0;
    while (ReadFile(w->h_read, &ch, 1, &rd, NULL) && rd == 1) {
        if (len + 2 > cap) {
            cap *= 2;
            char *g = realloc(buf, cap);
            if (!g) { free(buf); return NULL; }
            buf = g;
        }
        buf[len++] = ch;
        if (ch == '\n') break;
    }
    if (len == 0) { free(buf); return NULL; }
    buf[len] = '\0';
    return buf;
#else
    int ch;
    while ((ch = fgetc(w->from_worker)) != EOF) {
        if (len + 2 > cap) {
            cap *= 2;
            char *g = realloc(buf, cap);
            if (!g) { free(buf); return NULL; }
            buf = g;
        }
        buf[len++] = (char)ch;
        if (ch == '\n') break;
    }
    if (len == 0) { free(buf); return NULL; }
    buf[len] = '\0';
    return buf;
#endif
}

static int worker_send_line(ForeignWorker *w, const char *line) {
    size_t n = strlen(line);
#ifdef _WIN32
    DWORD written = 0;
    if (!WriteFile(w->h_write, line, (DWORD)n, &written, NULL)) return 0;
    const char nl = '\n';
    return WriteFile(w->h_write, &nl, 1, &written, NULL) != 0;
#else
    if (fwrite(line, 1, n, w->to_worker) != n) return 0;
    if (fputc('\n', w->to_worker) == EOF) return 0;
    return fflush(w->to_worker) == 0;
#endif
}

static SubVal worker_rpc(ForeignLang lang, const char *req_json) {
    if (!worker_start(lang)) return make_null_v();
    ForeignWorker *w = worker_for_lang(lang);
    if (!worker_send_line(w, req_json)) {
        interp_foreign_error("lost connection to foreign runtime worker");
        return make_null_v();
    }
    char *resp = worker_readline(w);
    if (!resp) {
        interp_foreign_error(lang == FOREIGN_PYTHON
            ? "Python bridge worker exited unexpectedly (is python3 installed?)"
            : "Node.js bridge worker exited unexpectedly (is node installed?)");
        return make_null_v();
    }
    SubVal parsed = json_to_subval(resp, lang);
    free(resp);
    if (parsed.type != VAL_OBJECT || !parsed.obj) {
        interp_val_free(parsed);
        interp_foreign_error("malformed response from foreign runtime worker");
        return make_null_v();
    }
    int ok = 0;
    SubVal val_out = make_null_v();
    char *err_msg = NULL;
    for (int i = 0; i < parsed.obj->count; i++) {
        if (strcmp(parsed.obj->keys[i], "ok") == 0) {
            ok = (parsed.obj->values[i].type == VAL_BOOL && parsed.obj->values[i].bv);
        } else if (strcmp(parsed.obj->keys[i], "val") == 0) {
            val_out = interp_val_copy(parsed.obj->values[i]);
        } else if (strcmp(parsed.obj->keys[i], "err") == 0 &&
                   parsed.obj->values[i].type == VAL_STRING) {
            err_msg = strdup(parsed.obj->values[i].sv ? parsed.obj->values[i].sv : "foreign error");
        }
    }
    interp_val_free(parsed);
    if (!ok) {
        interp_val_free(val_out);
        interp_foreign_error(err_msg ? err_msg : "foreign runtime error");
        free(err_msg);
        return make_null_v();
    }
    free(err_msg);
    return val_out;
}

static void worker_send_release(ForeignLang lang, long long hid) {
    if (g_shutting_down) return;
    ForeignWorker *w = worker_for_lang(lang);
    if (!w || !w->active) return;
    char msg[96];
    snprintf(msg, sizeof(msg), "{\"op\":\"release\",\"id\":%lld}", hid);
    worker_send_line(w, msg);
}

static void worker_stop(ForeignWorker *w) {
    if (!w || !w->active) return;
    worker_send_line(w, "{\"op\":\"shutdown\"}");
    char *ack = worker_readline(w);
    free(ack);
#ifdef _WIN32
    CloseHandle(w->h_write);
    CloseHandle(w->h_read);
    WaitForSingleObject(w->h_proc, 1000);
    CloseHandle(w->h_proc);
#else
    fclose(w->to_worker);
    fclose(w->from_worker);
    waitpid(w->pid, NULL, 0);
#endif
    memset(w, 0, sizeof(*w));
}

void foreign_shutdown(void) {
    g_shutting_down = 1;
    worker_stop(&g_py_worker);
    worker_stop(&g_node_worker);
    g_shutting_down = 0;
}

/* ================================================================
   Lifecycle (Refcounting + Remote Handle GC + dlclose)
   ================================================================ */

void foreign_retain(SubForeign *f) {
    if (f) f->refcount++;
}

void foreign_release(SubForeign *f) {
    if (!f || --f->refcount > 0) return;
    if ((f->lang == FOREIGN_PYTHON || f->lang == FOREIGN_JS) && f->handle_id > 0) {
        worker_send_release(f->lang, f->handle_id);
    }
    if (f->dl_handle) {
#ifdef _WIN32
        FreeLibrary((HMODULE)f->dl_handle);
#else
        dlclose(f->dl_handle);
#endif
    }
    ForeignCBinding *b = f->bindings;
    while (b) {
        ForeignCBinding *nx = b->next;
        free(b->name);
        free(b);
        b = nx;
    }
    free(f->type_desc);
    free(f->repr_str);
    free(f);
}

/* ================================================================
   Native C / C++ / Rust Shared Library FFI (dlopen / LoadLibrary)
   ================================================================ */

static ForeignCAbiType parse_c_type(const char *s) {
    if (!s) return FFI_VOID;
    if (strcmp(s, "void") == 0) return FFI_VOID;
    if (strcmp(s, "i64") == 0 || strcmp(s, "int") == 0 || strcmp(s, "long") == 0 ||
        strcmp(s, "i32") == 0 || strcmp(s, "bool") == 0) return FFI_I64;
    if (strcmp(s, "f64") == 0 || strcmp(s, "double") == 0 || strcmp(s, "float") == 0) return FFI_F64;
    if (strcmp(s, "str") == 0 || strcmp(s, "string") == 0 || strcmp(s, "cstr") == 0) return FFI_STR;
    if (strcmp(s, "ptr") == 0 || strcmp(s, "pointer") == 0) return FFI_PTR;
    return FFI_I64;
}

static long long val_to_i64(SubVal v) {
    if (v.type == VAL_INT)   return v.iv;
    if (v.type == VAL_FLOAT) return (long long)v.fv;
    if (v.type == VAL_BOOL)  return v.bv ? 1 : 0;
    return 0;
}

static double val_to_f64(SubVal v) {
    if (v.type == VAL_FLOAT) return v.fv;
    if (v.type == VAL_INT)   return (double)v.iv;
    if (v.type == VAL_BOOL)  return v.bv ? 1.0 : 0.0;
    return 0.0;
}

static const char *val_to_cstr(SubVal v) {
    if (v.type == VAL_STRING && v.sv) return v.sv;
    return "";
}

/* Typed C-ABI trampoline supporting combinations of i64/ptr/str (gp regs) and f64 (fp regs) */
static SubVal invoke_c_symbol(void *sym, ForeignCAbiType ret_t,
                              const ForeignCAbiType *arg_ts, SubVal *args, int argc) {
    if (!sym) {
        interp_foreign_error("null native symbol pointer");
        return make_null_v();
    }
    if (argc < 0 || argc > 6) {
        interp_foreign_error("native C FFI supports 0..6 arguments");
        return make_null_v();
    }

    int all_gp = 1, all_fp = 1;
    intptr_t gp[6] = {0};
    double   fp[6] = {0.0};
    for (int i = 0; i < argc; i++) {
        if (arg_ts[i] == FFI_F64) {
            all_gp = 0;
            fp[i] = val_to_f64(args[i]);
        } else {
            all_fp = 0;
            if (arg_ts[i] == FFI_STR) gp[i] = (intptr_t)val_to_cstr(args[i]);
            else                      gp[i] = (intptr_t)val_to_i64(args[i]);
        }
    }

#define SUB_SYM_CALL(OUT, RET, PARAMS, ARGS) do { RET (*_fn) PARAMS; memcpy(&_fn, &sym, sizeof(_fn)); (OUT) = _fn ARGS; } while (0)

    /* All integer/pointer/string arguments */
    if (all_gp) {
        if (ret_t == FFI_F64) {
            double r = 0.0;
            switch (argc) {
            case 0: SUB_SYM_CALL(r, double, (void), ()); break;
            case 1: SUB_SYM_CALL(r, double, (intptr_t), (gp[0])); break;
            case 2: SUB_SYM_CALL(r, double, (intptr_t,intptr_t), (gp[0],gp[1])); break;
            case 3: SUB_SYM_CALL(r, double, (intptr_t,intptr_t,intptr_t), (gp[0],gp[1],gp[2])); break;
            case 4: SUB_SYM_CALL(r, double, (intptr_t,intptr_t,intptr_t,intptr_t), (gp[0],gp[1],gp[2],gp[3])); break;
            case 5: SUB_SYM_CALL(r, double, (intptr_t,intptr_t,intptr_t,intptr_t,intptr_t), (gp[0],gp[1],gp[2],gp[3],gp[4])); break;
            case 6: SUB_SYM_CALL(r, double, (intptr_t,intptr_t,intptr_t,intptr_t,intptr_t,intptr_t), (gp[0],gp[1],gp[2],gp[3],gp[4],gp[5])); break;
            }
            return make_float_v(r);
        }
        intptr_t r = 0;
        switch (argc) {
        case 0: SUB_SYM_CALL(r, intptr_t, (void), ()); break;
        case 1: SUB_SYM_CALL(r, intptr_t, (intptr_t), (gp[0])); break;
        case 2: SUB_SYM_CALL(r, intptr_t, (intptr_t,intptr_t), (gp[0],gp[1])); break;
        case 3: SUB_SYM_CALL(r, intptr_t, (intptr_t,intptr_t,intptr_t), (gp[0],gp[1],gp[2])); break;
        case 4: SUB_SYM_CALL(r, intptr_t, (intptr_t,intptr_t,intptr_t,intptr_t), (gp[0],gp[1],gp[2],gp[3])); break;
        case 5: SUB_SYM_CALL(r, intptr_t, (intptr_t,intptr_t,intptr_t,intptr_t,intptr_t), (gp[0],gp[1],gp[2],gp[3],gp[4])); break;
        case 6: SUB_SYM_CALL(r, intptr_t, (intptr_t,intptr_t,intptr_t,intptr_t,intptr_t,intptr_t), (gp[0],gp[1],gp[2],gp[3],gp[4],gp[5])); break;
        }
        if (ret_t == FFI_VOID) return make_null_v();
        if (ret_t == FFI_STR)  return make_str_v((const char *)r);
        return make_int_v((long long)r);
    }

    /* All floating-point arguments (e.g. libm: sin, cos, pow, fma, atan2, etc.) */
    if (all_fp) {
        if (ret_t == FFI_F64) {
            double r = 0.0;
            switch (argc) {
            case 1: SUB_SYM_CALL(r, double, (double), (fp[0])); break;
            case 2: SUB_SYM_CALL(r, double, (double,double), (fp[0],fp[1])); break;
            case 3: SUB_SYM_CALL(r, double, (double,double,double), (fp[0],fp[1],fp[2])); break;
            case 4: SUB_SYM_CALL(r, double, (double,double,double,double), (fp[0],fp[1],fp[2],fp[3])); break;
            case 5: SUB_SYM_CALL(r, double, (double,double,double,double,double), (fp[0],fp[1],fp[2],fp[3],fp[4])); break;
            case 6: SUB_SYM_CALL(r, double, (double,double,double,double,double,double), (fp[0],fp[1],fp[2],fp[3],fp[4],fp[5])); break;
            }
            return make_float_v(r);
        }
        intptr_t r = 0;
        switch (argc) {
        case 1: SUB_SYM_CALL(r, intptr_t, (double), (fp[0])); break;
        case 2: SUB_SYM_CALL(r, intptr_t, (double,double), (fp[0],fp[1])); break;
        case 3: SUB_SYM_CALL(r, intptr_t, (double,double,double), (fp[0],fp[1],fp[2])); break;
        case 4: SUB_SYM_CALL(r, intptr_t, (double,double,double,double), (fp[0],fp[1],fp[2],fp[3])); break;
        case 5: SUB_SYM_CALL(r, intptr_t, (double,double,double,double,double), (fp[0],fp[1],fp[2],fp[3],fp[4])); break;
        case 6: SUB_SYM_CALL(r, intptr_t, (double,double,double,double,double,double), (fp[0],fp[1],fp[2],fp[3],fp[4],fp[5])); break;
        }
        if (ret_t == FFI_VOID) return make_null_v();
        if (ret_t == FFI_STR)  return make_str_v((const char *)r);
        return make_int_v((long long)r);
    }

    /* Mixed gp + fp (common 2-arg patterns: (gp, fp) and (fp, gp)) */
    if (argc == 2 && arg_ts[0] != FFI_F64 && arg_ts[1] == FFI_F64) {
        if (ret_t == FFI_F64) { double r = 0.0; SUB_SYM_CALL(r, double, (intptr_t,double), (gp[0], fp[1])); return make_float_v(r); }
        intptr_t r = 0; SUB_SYM_CALL(r, intptr_t, (intptr_t,double), (gp[0], fp[1]));
        return ret_t == FFI_VOID ? make_null_v() : (ret_t == FFI_STR ? make_str_v((const char *)r) : make_int_v((long long)r));
    }
    if (argc == 2 && arg_ts[0] == FFI_F64 && arg_ts[1] != FFI_F64) {
        if (ret_t == FFI_F64) { double r = 0.0; SUB_SYM_CALL(r, double, (double,intptr_t), (fp[0], gp[1])); return make_float_v(r); }
        intptr_t r = 0; SUB_SYM_CALL(r, intptr_t, (double,intptr_t), (fp[0], gp[1]));
        return ret_t == FFI_VOID ? make_null_v() : (ret_t == FFI_STR ? make_str_v((const char *)r) : make_int_v((long long)r));
    }
#undef SUB_SYM_CALL

    interp_foreign_error("unsupported mixed integer/float C-ABI signature (use sub_bridge_call JSON ABI for complex native signatures)");
    return make_null_v();
}

static void *native_open_lib(const char *path, char *err_buf, size_t err_sz) {
#ifdef _WIN32
    HMODULE h = LoadLibraryA(path);
    if (!h && err_buf) snprintf(err_buf, err_sz, "LoadLibrary failed for '%.200s' (err %lu)", path, (unsigned long)GetLastError());
    return (void *)h;
#else
    void *h = dlopen(path, RTLD_LAZY | RTLD_LOCAL);
    if (!h && err_buf) {
        const char *e = dlerror();
        snprintf(err_buf, err_sz, "%s", e ? e : "dlopen failed");
    }
    return h;
#endif
}

static void *native_get_sym(void *dl, const char *sym) {
    if (!dl || !sym) return NULL;
#ifdef _WIN32
    return (void *)(intptr_t)GetProcAddress((HMODULE)dl, sym);
#else
    return dlsym(dl, sym);
#endif
}

static SubVal open_native_foreign(ForeignLang lang, const char *spec) {
    char candidates[12][1024];
    int ncand = 0;
    char gdir[1024];
    int has_global = foreign_global_pkgs_dir(gdir, sizeof(gdir));

    if (lang == FOREIGN_RUST) {
        /* Sanitize crate-name -> crate_name for Cargo cdylib filename */
        char mod[200];
        snprintf(mod, sizeof(mod), "%.199s", spec);
        for (char *p = mod; *p; p++) if (*p == '-') *p = '_';
#ifdef _WIN32
        snprintf(candidates[ncand++], sizeof(candidates[0]), ".sub_pkgs\\rust\\%s\\target\\release\\%s.dll", mod, mod);
        snprintf(candidates[ncand++], sizeof(candidates[0]), ".sub_pkgs\\rust\\%s\\%s.dll", mod, mod);
        if (has_global) {
            snprintf(candidates[ncand++], sizeof(candidates[0]), "%.512s\\rust\\%s\\target\\release\\%s.dll", gdir, mod, mod);
            snprintf(candidates[ncand++], sizeof(candidates[0]), "%.512s\\rust\\%s\\%s.dll", gdir, mod, mod);
        }
        snprintf(candidates[ncand++], sizeof(candidates[0]), "target\\release\\%s.dll", mod);
        snprintf(candidates[ncand++], sizeof(candidates[0]), "%.1023s", spec);
#else
        snprintf(candidates[ncand++], sizeof(candidates[0]), ".sub_pkgs/rust/%s/target/release/lib%s%s", mod, mod, SUB_DYLIB_EXT);
        snprintf(candidates[ncand++], sizeof(candidates[0]), ".sub_pkgs/rust/%s/lib%s%s", mod, mod, SUB_DYLIB_EXT);
        if (has_global) {
            snprintf(candidates[ncand++], sizeof(candidates[0]), "%.512s/rust/%s/target/release/lib%s%s", gdir, mod, mod, SUB_DYLIB_EXT);
            snprintf(candidates[ncand++], sizeof(candidates[0]), "%.512s/rust/%s/lib%s%s", gdir, mod, mod, SUB_DYLIB_EXT);
        }
        snprintf(candidates[ncand++], sizeof(candidates[0]), "target/release/lib%s%s", mod, SUB_DYLIB_EXT);
        snprintf(candidates[ncand++], sizeof(candidates[0]), "./lib%s%s", mod, SUB_DYLIB_EXT);
        snprintf(candidates[ncand++], sizeof(candidates[0]), "%.1023s", spec);
#endif
    } else {
        int has_sep = (strchr(spec, '/') != NULL || strchr(spec, '\\') != NULL);
        if (has_sep) {
            snprintf(candidates[ncand++], sizeof(candidates[0]), "%.1023s", spec);
        } else {
#ifdef _WIN32
            snprintf(candidates[ncand++], sizeof(candidates[0]), ".sub_pkgs\\c\\%.500s", spec);
            if (!strstr(spec, ".dll"))
                snprintf(candidates[ncand++], sizeof(candidates[0]), ".sub_pkgs\\c\\%.500s.dll", spec);
            if (has_global) {
                snprintf(candidates[ncand++], sizeof(candidates[0]), "%.512s\\c\\%.300s", gdir, spec);
                if (!strstr(spec, ".dll"))
                    snprintf(candidates[ncand++], sizeof(candidates[0]), "%.512s\\c\\%.300s.dll", gdir, spec);
            }
            snprintf(candidates[ncand++], sizeof(candidates[0]), "%.1023s", spec);
#else
            snprintf(candidates[ncand++], sizeof(candidates[0]), ".sub_pkgs/c/%.500s", spec);
            if (!strstr(spec, ".so") && !strstr(spec, ".dylib"))
                snprintf(candidates[ncand++], sizeof(candidates[0]), ".sub_pkgs/c/lib%.500s%s", spec, SUB_DYLIB_EXT);
            if (has_global) {
                snprintf(candidates[ncand++], sizeof(candidates[0]), "%.512s/c/%.300s", gdir, spec);
                if (!strstr(spec, ".so") && !strstr(spec, ".dylib"))
                    snprintf(candidates[ncand++], sizeof(candidates[0]), "%.512s/c/lib%.300s%s", gdir, spec, SUB_DYLIB_EXT);
            }
            snprintf(candidates[ncand++], sizeof(candidates[0]), "%.1023s", spec);
            if (!strstr(spec, ".so") && !strstr(spec, ".dylib")) {
                snprintf(candidates[ncand++], sizeof(candidates[0]), "lib%.500s%s", spec, SUB_DYLIB_EXT);
                snprintf(candidates[ncand++], sizeof(candidates[0]), "./lib%.500s%s", spec, SUB_DYLIB_EXT);
            }
#endif
        }
    }

    void *dl = NULL;
    char last_err[256] = "library not found";
    const char *loaded_path = spec;
    for (int i = 0; i < ncand; i++) {
        dl = native_open_lib(candidates[i], last_err, sizeof(last_err));
        if (dl) { loaded_path = candidates[i]; break; }
    }
    if (!dl) {
        char msg[512];
        if (lang == FOREIGN_RUST) {
            snprintf(msg, sizeof(msg),
                     "cannot load Rust crate library '%.120s' (%.160s). Run `sub install rust:%.120s` or build with `foreign_rust_crate(...)`",
                     spec, last_err, spec);
        } else {
            snprintf(msg, sizeof(msg), "cannot load native shared library '%.200s': %.200s", spec, last_err);
        }
        interp_foreign_error(msg);
        return make_null_v();
    }

    char td[64], rp[320];
    snprintf(td, sizeof(td), "%s:library", lang == FOREIGN_RUST ? "rust" : "c");
    snprintf(rp, sizeof(rp), "<%s:%.280s>", lang == FOREIGN_RUST ? "rust" : "c", loaded_path);
    SubForeign *f = foreign_new_handle(lang, 0, td, rp);
    f->dl_handle  = dl;
    f->bridge_sym = native_get_sym(dl, "sub_bridge_call");
    f->free_sym   = native_get_sym(dl, "sub_bridge_free");
    return make_foreign_v(f);
}

static SubVal invoke_native_bridge_json(SubForeign *f, const char *method, SubVal *args, int argc) {
    JBuf req;
    jbuf_init(&req);
    jbuf_append(&req, "{\"op\":\"call\",\"fn\":");
    jbuf_append_json_str(&req, method);
    jbuf_append(&req, ",\"args\":[");
    for (int i = 0; i < argc; i++) {
        if (i > 0) jbuf_append_n(&req, ",", 1);
        jbuf_append_val_rec(&req, args[i], 0);
    }
    jbuf_append(&req, "]}");

    typedef char *(*BridgeCallFn)(const char *);
    typedef void  (*BridgeFreeFn)(char *);
    BridgeCallFn call_fn = NULL;
    memcpy(&call_fn, &f->bridge_sym, sizeof(call_fn));
    char *resp = call_fn(req.data);
    free(req.data);
    if (!resp) {
        interp_foreign_error("native bridge returned null response");
        return make_null_v();
    }

    SubVal parsed = json_to_subval(resp, f->lang);
    if (f->free_sym) {
        BridgeFreeFn free_fn = NULL;
        memcpy(&free_fn, &f->free_sym, sizeof(free_fn));
        free_fn(resp);
    } else {
        free(resp);
    }

    if (parsed.type == VAL_OBJECT && parsed.obj) {
        int has_ok = 0, ok = 0;
        SubVal val_out = make_null_v();
        char *err_msg = NULL;
        for (int i = 0; i < parsed.obj->count; i++) {
            if (strcmp(parsed.obj->keys[i], "ok") == 0) {
                has_ok = 1;
                ok = (parsed.obj->values[i].type == VAL_BOOL && parsed.obj->values[i].bv);
            } else if (strcmp(parsed.obj->keys[i], "val") == 0) {
                val_out = interp_val_copy(parsed.obj->values[i]);
            } else if (strcmp(parsed.obj->keys[i], "err") == 0 &&
                       parsed.obj->values[i].type == VAL_STRING) {
                err_msg = strdup(parsed.obj->values[i].sv ? parsed.obj->values[i].sv : "native error");
            }
        }
        if (has_ok) {
            interp_val_free(parsed);
            if (!ok) {
                interp_val_free(val_out);
                interp_foreign_error(err_msg ? err_msg : "native bridge error");
                free(err_msg);
                return make_null_v();
            }
            free(err_msg);
            return val_out;
        }
        free(err_msg);
        interp_val_free(val_out);
    }
    return parsed;
}

int foreign_bind_c(SubForeign *f, const char *sym_name, const char *ret_t,
                   const char **arg_ts, int argc) {
    if (!f || !f->dl_handle || !sym_name) {
        interp_foreign_error("foreign_bind() requires a loaded C/Rust library handle");
        return 0;
    }
    if (argc < 0 || argc > 6) {
        interp_foreign_error("foreign_bind() supports 0..6 arguments");
        return 0;
    }
    void *sym = native_get_sym(f->dl_handle, sym_name);
    if (!sym) {
        char msg[256];
        snprintf(msg, sizeof(msg), "symbol '%s' not found in native library", sym_name);
        interp_foreign_error(msg);
        return 0;
    }
    ForeignCBinding *b = calloc(1, sizeof(ForeignCBinding));
    b->name      = strdup(sym_name);
    b->sym       = sym;
    b->ret_type  = parse_c_type(ret_t);
    b->arg_count = argc;
    for (int i = 0; i < argc; i++) b->arg_types[i] = parse_c_type(arg_ts[i]);
    b->next      = f->bindings;
    f->bindings  = b;
    return 1;
}

SubVal foreign_call_c_oneshot(SubForeign *f, const char *sym_name, const char *ret_t,
                              const char **arg_ts, SubVal *args, int argc) {
    if (!f || !f->dl_handle || !sym_name) {
        interp_foreign_error("foreign_call_c() requires a loaded C/Rust library handle");
        return make_null_v();
    }
    void *sym = native_get_sym(f->dl_handle, sym_name);
    if (!sym) {
        char msg[256];
        snprintf(msg, sizeof(msg), "symbol '%s' not found in native library", sym_name);
        interp_foreign_error(msg);
        return make_null_v();
    }
    ForeignCAbiType ats[6];
    for (int i = 0; i < argc && i < 6; i++) ats[i] = parse_c_type(arg_ts[i]);
    return invoke_c_symbol(sym, parse_c_type(ret_t), ats, args, argc);
}

/* ================================================================
   Public Bridge Dispatch API
   ================================================================ */

static ForeignLang parse_lang(const char *lang_name) {
    if (!lang_name) return 0;
    if (strcmp(lang_name, "python") == 0 || strcmp(lang_name, "py") == 0)
        return FOREIGN_PYTHON;
    if (strcmp(lang_name, "js") == 0 || strcmp(lang_name, "node") == 0 ||
        strcmp(lang_name, "javascript") == 0 || strcmp(lang_name, "npm") == 0)
        return FOREIGN_JS;
    if (strcmp(lang_name, "c") == 0 || strcmp(lang_name, "cpp") == 0 ||
        strcmp(lang_name, "native") == 0 || strcmp(lang_name, "ffi") == 0)
        return FOREIGN_C;
    if (strcmp(lang_name, "rust") == 0 || strcmp(lang_name, "rs") == 0 ||
        strcmp(lang_name, "cargo") == 0)
        return FOREIGN_RUST;
    return 0;
}

SubVal foreign_import(const char *lang_name, const char *spec) {
    ForeignLang lang = parse_lang(lang_name);
    if (!lang || !spec || !*spec) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "unsupported foreign language '%s' (supported: python, js, rust, c)",
                 lang_name ? lang_name : "");
        interp_foreign_error(msg);
        return make_null_v();
    }
    if (lang == FOREIGN_C || lang == FOREIGN_RUST) {
        return open_native_foreign(lang, spec);
    }
    JBuf req;
    jbuf_init(&req);
    jbuf_append(&req, "{\"op\":\"import\",\"spec\":");
    jbuf_append_json_str(&req, spec);
    jbuf_append(&req, "}");
    SubVal res = worker_rpc(lang, req.data);
    free(req.data);
    return res;
}

SubVal foreign_getattr(SubForeign *f, const char *attr) {
    if (!f || !attr) return make_null_v();
    if (f->lang == FOREIGN_C || f->lang == FOREIGN_RUST) {
        interp_foreign_error("native C/Rust libraries expose functions via method calls or foreign_bind()");
        return make_null_v();
    }
    JBuf req;
    jbuf_init(&req);
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "{\"op\":\"getattr\",\"id\":%lld,\"attr\":", f->handle_id);
    jbuf_append(&req, hdr);
    jbuf_append_json_str(&req, attr);
    jbuf_append(&req, "}");
    SubVal res = worker_rpc(f->lang, req.data);
    free(req.data);
    return res;
}

int foreign_setattr(SubForeign *f, const char *attr, SubVal val) {
    if (!f || !attr) return 0;
    if (f->lang == FOREIGN_C || f->lang == FOREIGN_RUST) {
        interp_foreign_error("cannot set properties on native C/Rust library handle");
        return 0;
    }
    JBuf req;
    jbuf_init(&req);
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "{\"op\":\"setattr\",\"id\":%lld,\"attr\":", f->handle_id);
    jbuf_append(&req, hdr);
    jbuf_append_json_str(&req, attr);
    jbuf_append(&req, ",\"val\":");
    jbuf_append_val_rec(&req, val, 0);
    jbuf_append(&req, "}");
    SubVal res = worker_rpc(f->lang, req.data);
    free(req.data);
    interp_val_free(res);
    return 1;
}

SubVal foreign_call_method(SubForeign *f, const char *method, SubVal *args, int argc) {
    if (!f || !method) return make_null_v();
    if (f->lang == FOREIGN_C || f->lang == FOREIGN_RUST) {
        /* 1. Check explicitly bound typed C-ABI symbols first */
        for (ForeignCBinding *b = f->bindings; b; b = b->next) {
            if (strcmp(b->name, method) == 0) {
                if (argc != b->arg_count) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "native function '%s' expects %d args, got %d",
                             method, b->arg_count, argc);
                    interp_foreign_error(msg);
                    return make_null_v();
                }
                return invoke_c_symbol(b->sym, b->ret_type, b->arg_types, args, argc);
            }
        }
        /* 2. Dispatch through universal JSON-RPC `sub_bridge_call` if exported */
        if (f->bridge_sym) {
            return invoke_native_bridge_json(f, method, args, argc);
        }
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "native library has no bound symbol '%s' (call foreign_bind(lib, \"%s\", ret, [args...]) or export sub_bridge_call)",
                 method, method);
        interp_foreign_error(msg);
        return make_null_v();
    }

    JBuf req;
    jbuf_init(&req);
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "{\"op\":\"call_method\",\"id\":%lld,\"method\":", f->handle_id);
    jbuf_append(&req, hdr);
    jbuf_append_json_str(&req, method);
    jbuf_append(&req, ",\"args\":[");
    for (int i = 0; i < argc; i++) {
        if (i > 0) jbuf_append_n(&req, ",", 1);
        jbuf_append_val_rec(&req, args[i], 0);
    }
    jbuf_append(&req, "]}");
    SubVal res = worker_rpc(f->lang, req.data);
    free(req.data);
    return res;
}

SubVal foreign_call_direct(SubForeign *f, SubVal *args, int argc) {
    if (!f) return make_null_v();
    if (f->lang == FOREIGN_C || f->lang == FOREIGN_RUST) {
        interp_foreign_error("call a named symbol on native C/Rust libraries (e.g. lib.fn(args))");
        return make_null_v();
    }
    JBuf req;
    jbuf_init(&req);
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "{\"op\":\"call_handle\",\"id\":%lld,\"args\":[", f->handle_id);
    jbuf_append(&req, hdr);
    for (int i = 0; i < argc; i++) {
        if (i > 0) jbuf_append_n(&req, ",", 1);
        jbuf_append_val_rec(&req, args[i], 0);
    }
    jbuf_append(&req, "]}");
    SubVal res = worker_rpc(f->lang, req.data);
    free(req.data);
    return res;
}

SubVal foreign_new_instance(SubForeign *f, SubVal *args, int argc) {
    if (!f) return make_null_v();
    if (f->lang == FOREIGN_PYTHON) {
        return foreign_call_direct(f, args, argc);
    }
    if (f->lang != FOREIGN_JS) {
        interp_foreign_error("foreign_new() is supported for JavaScript and Python constructors");
        return make_null_v();
    }
    JBuf req;
    jbuf_init(&req);
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "{\"op\":\"new\",\"id\":%lld,\"args\":[", f->handle_id);
    jbuf_append(&req, hdr);
    for (int i = 0; i < argc; i++) {
        if (i > 0) jbuf_append_n(&req, ",", 1);
        jbuf_append_val_rec(&req, args[i], 0);
    }
    jbuf_append(&req, "]}");
    SubVal res = worker_rpc(f->lang, req.data);
    free(req.data);
    return res;
}

SubVal foreign_getitem(SubForeign *f, SubVal key) {
    if (!f) return make_null_v();
    if (f->lang == FOREIGN_C || f->lang == FOREIGN_RUST) {
        interp_foreign_error("cannot index into native C/Rust library handle");
        return make_null_v();
    }
    JBuf req;
    jbuf_init(&req);
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "{\"op\":\"getitem\",\"id\":%lld,\"key\":", f->handle_id);
    jbuf_append(&req, hdr);
    jbuf_append_val_rec(&req, key, 0);
    jbuf_append(&req, "}");
    SubVal res = worker_rpc(f->lang, req.data);
    free(req.data);
    return res;
}

int foreign_setitem(SubForeign *f, SubVal key, SubVal val) {
    if (!f) return 0;
    if (f->lang == FOREIGN_C || f->lang == FOREIGN_RUST) {
        interp_foreign_error("cannot index-assign into native C/Rust library handle");
        return 0;
    }
    JBuf req;
    jbuf_init(&req);
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "{\"op\":\"setitem\",\"id\":%lld,\"key\":", f->handle_id);
    jbuf_append(&req, hdr);
    jbuf_append_val_rec(&req, key, 0);
    jbuf_append(&req, ",\"val\":");
    jbuf_append_val_rec(&req, val, 0);
    jbuf_append(&req, "}");
    SubVal res = worker_rpc(f->lang, req.data);
    free(req.data);
    interp_val_free(res);
    return 1;
}

long long foreign_len(SubForeign *f) {
    if (!f || f->lang == FOREIGN_C || f->lang == FOREIGN_RUST) return 0;
    char req[64];
    snprintf(req, sizeof(req), "{\"op\":\"len\",\"id\":%lld}", f->handle_id);
    SubVal res = worker_rpc(f->lang, req);
    long long n = (res.type == VAL_INT) ? res.iv : 0;
    interp_val_free(res);
    return n;
}

SubVal foreign_eval_code(const char *lang_name, const char *code) {
    ForeignLang lang = parse_lang(lang_name);
    if (lang != FOREIGN_PYTHON && lang != FOREIGN_JS) {
        interp_foreign_error("foreign_eval() supports 'python' and 'js'");
        return make_null_v();
    }
    JBuf req;
    jbuf_init(&req);
    jbuf_append(&req, "{\"op\":\"eval\",\"code\":");
    jbuf_append_json_str(&req, code ? code : "");
    jbuf_append(&req, "}");
    SubVal res = worker_rpc(lang, req.data);
    free(req.data);
    return res;
}

SubVal foreign_make_kwargs(SubVal obj) {
    if (obj.type != VAL_OBJECT || !obj.obj) {
        interp_foreign_error("kw() requires an object of keyword arguments");
        return make_null_v();
    }
    SubVal bag = interp_make_object();
    interp_object_set(bag.obj, "__sub_kwargs", make_bool_v(1));
    interp_object_set(bag.obj, "map", interp_val_copy(obj));
    return bag;
}

/* ================================================================
   Inline Rust Crate Compiler & Unified Polyglot Package Installer
   ================================================================ */

static int safe_pkg_token(const char *s) {
    if (!s || !*s) return 0;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '=' ||
            c == '@' || c == '/' || c == '[' || c == ']' || c == ',' ||
            c == '>' || c == '<' || c == '~' || c == '^' || c == ':')
            continue;
        return 0;
    }
    if (strstr(s, "..")) return 0;
    return 1;
}

SubVal foreign_build_rust_crate(const char *crate_name, SubVal deps_obj, const char *rust_src) {
    if (!crate_name || !safe_pkg_token(crate_name) || !rust_src) {
        interp_foreign_error("foreign_rust_crate() requires a valid crate name and Rust source code");
        return make_null_v();
    }
    char mod[128];
    snprintf(mod, sizeof(mod), "%s", crate_name);
    for (char *p = mod; *p; p++) if (*p == '-') *p = '_';

    /* Build deterministic Cargo.toml content */
    JBuf toml;
    jbuf_init(&toml);
    jbuf_append(&toml, "[package]\nname = \"");
    jbuf_append(&toml, mod);
    jbuf_append(&toml, "\"\nversion = \"0.1.0\"\nedition = \"2021\"\n\n[lib]\ncrate-type = [\"cdylib\"]\n\n[dependencies]\n");
    if (deps_obj.type == VAL_OBJECT && deps_obj.obj) {
        for (int i = 0; i < deps_obj.obj->count; i++) {
            const char *dk = deps_obj.obj->keys[i];
            SubVal dv = deps_obj.obj->values[i];
            if (dv.type == VAL_STRING && dv.sv) {
                jbuf_append(&toml, dk);
                jbuf_append(&toml, " = \"");
                jbuf_append(&toml, dv.sv);
                jbuf_append(&toml, "\"\n");
            }
        }
    }

    /* Cache directory keyed by SHA-256 of (Cargo.toml + src/lib.rs) */
    JBuf key_buf;
    jbuf_init(&key_buf);
    jbuf_append(&key_buf, toml.data);
    jbuf_append(&key_buf, "\n---\n");
    jbuf_append(&key_buf, rust_src);
    char hex[65];
    sub_fast_sha256_hex((const uint8_t *)key_buf.data, key_buf.len, hex);
    free(key_buf.data);

    char dir[512], src_dir[560], toml_path[560], rs_path[600], lib_path[1024];
    snprintf(dir, sizeof(dir), ".sub_pkgs/rust/%s_%.8s", mod, hex);
    snprintf(src_dir, sizeof(src_dir), "%s/src", dir);
    snprintf(toml_path, sizeof(toml_path), "%s/Cargo.toml", dir);
    snprintf(rs_path, sizeof(rs_path), "%s/src/lib.rs", dir);
#ifdef _WIN32
    snprintf(lib_path, sizeof(lib_path), "%s/target/release/%s.dll", dir, mod);
#else
    snprintf(lib_path, sizeof(lib_path), "%s/target/release/lib%s%s", dir, mod, SUB_DYLIB_EXT);
#endif

    if (!file_exists_path(lib_path)) {
        ensure_dir(src_dir);
        FILE *f = fopen(toml_path, "wb");
        if (f) { fputs(toml.data, f); fclose(f); }
        f = fopen(rs_path, "wb");
        if (f) { fputs(rust_src, f); fclose(f); }

        char cmd[1024];
        snprintf(cmd, sizeof(cmd), "cargo build --release --manifest-path \"%s\"", toml_path);
        int rc = system(cmd);
        if (rc != 0 || !file_exists_path(lib_path)) {
            free(toml.data);
            interp_foreign_error("cargo build failed for Rust bridge crate (is cargo/rustc installed?)");
            return make_null_v();
        }
    }
    free(toml.data);
    return open_native_foreign(FOREIGN_RUST, lib_path);
}

static int safe_simple_name(const char *s) {
    if (!s || !*s) return 0;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.') continue;
        return 0;
    }
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0 || strstr(s, "..")) return 0;
    return 1;
}

static int is_git_url(const char *s) {
    if (!s) return 0;
    return strncmp(s, "https://", 8) == 0 ||
           strncmp(s, "http://", 7) == 0 ||
           strncmp(s, "git@", 4) == 0 ||
           strncmp(s, "ssh://", 6) == 0;
}

static int safe_url_token(const char *s) {
    if (!s || !*s) return 0;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 0x20 || c == '"' || c == '\'' || c == '`' || c == '$' ||
            c == ';' || c == '&' || c == '|' || c == '(' || c == ')' ||
            c == '<' || c == '>' || c == '\\' || c == '\n' || c == '\r')
            return 0;
    }
    return 1;
}

static int derive_pkg_name(const char *src, char *out, size_t sz) {
    if (!src || !*src || sz < 4) return 0;
    size_t len = strlen(src);
    while (len > 0 && (src[len - 1] == '/' || src[len - 1] == '\\')) len--;
    if (len == 0) return 0;
    size_t start = len;
    while (start > 0 && src[start - 1] != '/' && src[start - 1] != '\\' && src[start - 1] != ':')
        start--;
    size_t n = len - start;
    if (n == 0 || n >= sz) return 0;
    memcpy(out, src + start, n);
    out[n] = '\0';
    if (n > 4 && strcmp(out + n - 4, ".git") == 0) out[n - 4] = '\0';
    else if (n > 3 && strcmp(out + n - 3, ".sb") == 0) out[n - 3] = '\0';
    return safe_simple_name(out);
}

static int resolve_pkg_root(int is_global, char *root, size_t sz) {
    if (is_global) {
        if (!foreign_global_pkgs_dir(root, sz)) {
            fprintf(stderr, "Error: cannot determine global packages directory (set HOME or SUB_HOME)\n");
            return 0;
        }
        return 1;
    }
    snprintf(root, sz, ".sub_pkgs");
    return 1;
}

/* Execute an external command directly via argv (no shell interpolation). */
static int run_argv_ex(const char *const argv[], int quiet) {
    if (!argv || !argv[0]) return -1;
#ifdef _WIN32
    /* Quote arguments containing spaces/quotes for Windows _spawnvp. */
    const char *qargs[32];
    char *owned[32];
    int n = 0;
    while (argv[n] && n < 31) {
        const char *a = argv[n];
        int need_q = (*a == '\0');
        for (const char *p = a; *p; p++) {
            if (*p == ' ' || *p == '\t' || *p == '"') { need_q = 1; break; }
        }
        if (!need_q) {
            qargs[n] = a;
            owned[n] = NULL;
        } else {
            size_t cap = strlen(a) * 2 + 4;
            char *buf = (char *)malloc(cap);
            size_t j = 0;
            buf[j++] = '"';
            for (const char *p = a; *p; p++) {
                if (*p == '"') buf[j++] = '\\';
                buf[j++] = *p;
            }
            buf[j++] = '"';
            buf[j] = '\0';
            qargs[n] = buf;
            owned[n] = buf;
        }
        n++;
    }
    qargs[n] = NULL;
    int saved_out = -1, saved_err = -1;
    if (quiet) {
        FILE *nul = fopen("NUL", "wb");
        if (nul) {
            saved_out = _dup(1);
            saved_err = _dup(2);
            _dup2(_fileno(nul), 1);
            _dup2(_fileno(nul), 2);
            fclose(nul);
        }
    }
    int rc = (int)_spawnvp(_P_WAIT, argv[0], qargs);
    if (saved_out >= 0) { _dup2(saved_out, 1); _close(saved_out); }
    if (saved_err >= 0) { _dup2(saved_err, 2); _close(saved_err); }
    for (int i = 0; i < n; i++) free(owned[i]);
    return rc;
#else
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (quiet) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
        }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
#endif
}

static int run_argv(const char *const argv[]) {
    return run_argv_ex(argv, 0);
}

static int is_exec_file(const char *path) {
    if (!path || !*path || !is_reg_path(path)) return 0;
#ifdef _WIN32
    return 1;
#else
    return access(path, X_OK) == 0;
#endif
}

static int find_tool_in_path(const char *tool, char *out, size_t sz) {
    if (!tool || !*tool || !out || sz < 8) return 0;
    const char *path_env = getenv("PATH");
    if (!path_env || !*path_env) return 0;
#ifdef _WIN32
    const char sep = ';';
#else
    const char sep = ':';
#endif
    const char *p = path_env;
    while (*p) {
        const char *q = strchr(p, sep);
        size_t dlen = q ? (size_t)(q - p) : strlen(p);
        if (dlen > 0 && dlen + strlen(tool) + 8 < sz) {
            char dir[1024];
            if (dlen < sizeof(dir)) {
                memcpy(dir, p, dlen);
                dir[dlen] = '\0';
                while (dlen > 1 && (dir[dlen - 1] == '/' || dir[dlen - 1] == '\\'))
                    dir[--dlen] = '\0';
                char cand[2048];
#ifdef _WIN32
                int w1 = snprintf(cand, sizeof(cand), "%s\\%s.exe", dir, tool);
                if (w1 > 0 && (size_t)w1 < sz && is_exec_file(cand)) {
                    memcpy(out, cand, (size_t)w1 + 1);
                    return 1;
                }
                int w2 = snprintf(cand, sizeof(cand), "%s\\%s", dir, tool);
                if (w2 > 0 && (size_t)w2 < sz && is_exec_file(cand)) {
                    memcpy(out, cand, (size_t)w2 + 1);
                    return 1;
                }
#else
                int w = snprintf(cand, sizeof(cand), "%s/%s", dir, tool);
                if (w > 0 && (size_t)w < sz && is_exec_file(cand)) {
                    memcpy(out, cand, (size_t)w + 1);
                    return 1;
                }
#endif
            }
        }
        if (!q) break;
        p = q + 1;
    }
    return 0;
}

/* Locate `uv` unless explicitly disabled with SUB_PYTHON_INSTALLER=pip.
   Checks SUB_UV, PATH, and standard user install locations (~/.local/bin, ~/.cargo/bin). */
static int find_uv_exe(char *out, size_t sz) {
    if (!out || sz < 8) return 0;
    const char *pref = getenv("SUB_PYTHON_INSTALLER");
    if (pref && strcmp(pref, "pip") == 0) return 0;

    const char *env_uv = getenv("SUB_UV");
    if (env_uv && *env_uv) {
        if (is_exec_file(env_uv)) {
            snprintf(out, sz, "%s", env_uv);
            return 1;
        }
        return 0;
    }

    if (find_tool_in_path("uv", out, sz)) return 1;

#ifdef _WIN32
    const char *home = getenv("USERPROFILE");
    if (!home || !*home) home = getenv("HOME");
    if (home && *home) {
        snprintf(out, sz, "%s\\.local\\bin\\uv.exe", home);
        if (is_exec_file(out)) return 1;
        snprintf(out, sz, "%s\\.cargo\\bin\\uv.exe", home);
        if (is_exec_file(out)) return 1;
    }
#else
    const char *home = getenv("HOME");
    if (home && *home) {
        snprintf(out, sz, "%s/.local/bin/uv", home);
        if (is_exec_file(out)) return 1;
        snprintf(out, sz, "%s/.cargo/bin/uv", home);
        if (is_exec_file(out)) return 1;
    }
#endif
    return 0;
}

const char *foreign_python_installer_name(void) {
    char uv_exe[1024];
    return find_uv_exe(uv_exe, sizeof(uv_exe)) ? "uv" : "pip";
}

/* Extract the distribution/module base name from a PEP 508 spec (e.g. "numpy>=1.24" -> "numpy"). */
static void extract_python_base_name(const char *pkg_spec, char *out, size_t sz) {
    size_t j = 0;
    if (pkg_spec) {
        for (const char *p = pkg_spec; *p && j + 1 < sz; p++) {
            unsigned char c = (unsigned char)*p;
            if (isalnum(c) || c == '-' || c == '_' || c == '.') {
                out[j++] = (char)(c == '-' ? '_' : tolower(c));
            } else {
                break;
            }
        }
    }
    out[j] = '\0';
}

/* Read top-level "name" from <dir>/sub.json if present and safe. */
static int read_sub_json_name(const char *dir, char *out, size_t sz) {
    if (!dir || !out || sz < 4) return 0;
    char path[1200];
    snprintf(path, sizeof(path), "%s/sub.json", dir);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    const char *p = buf;
    while ((p = strstr(p, "\"name\"")) != NULL) {
        p += 6;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != ':') continue;
        p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != '"') continue;
        p++;
        size_t len = 0;
        while (*p && *p != '"' && len + 1 < sz) out[len++] = *p++;
        if (*p == '"' && len > 0) {
            out[len] = '\0';
            if (safe_simple_name(out)) return 1;
        }
    }
    return 0;
}

static void get_py_venv_paths(const char *root, char *venv_dir, size_t vsz,
                              char *py_exe, size_t psz, char *pip_exe, size_t pipsz,
                              char *site_dir, size_t ssz) {
#ifdef _WIN32
    snprintf(venv_dir, vsz, "%s\\python", root);
    snprintf(py_exe, psz, "%s\\Scripts\\python.exe", venv_dir);
    snprintf(pip_exe, pipsz, "%s\\Scripts\\pip.exe", venv_dir);
    snprintf(site_dir, ssz, "%s\\python_site", root);
#else
    snprintf(venv_dir, vsz, "%s/python", root);
    snprintf(py_exe, psz, "%s/bin/python3", venv_dir);
    if (!file_exists_path(py_exe)) {
        snprintf(py_exe, psz, "%s/bin/python", venv_dir);
    }
    snprintf(pip_exe, pipsz, "%s/bin/pip", venv_dir);
    snprintf(site_dir, ssz, "%s/python_site", root);
#endif
}

static void ensure_js_manifest(const char *js_dir) {
    ensure_dir(js_dir);
    char pj[1300];
    snprintf(pj, sizeof(pj), "%s/package.json", js_dir);
    if (!file_exists_path(pj)) {
        FILE *f = fopen(pj, "wb");
        if (f) {
            fputs("{\"name\":\"sub-pkgs-js\",\"version\":\"1.0.0\",\"private\":true}\n", f);
            fclose(f);
        }
    }
}

static int install_or_update_python_pkg(const char *root, const char *scope,
                                        const char *pkg_spec, int upgrade) {
    ensure_dir(root);
    char venv_dir[1200], py_exe[1300], pip_exe[1300], site_dir[1200];
    get_py_venv_paths(root, venv_dir, sizeof(venv_dir), py_exe, sizeof(py_exe),
                      pip_exe, sizeof(pip_exe), site_dir, sizeof(site_dir));
    const char *verb = upgrade ? "Updating" : "Installing";
    const char *tag  = upgrade ? "sub update" : "sub install";

    char uv_exe[1024];
    if (find_uv_exe(uv_exe, sizeof(uv_exe))) {
        if (!file_exists_path(py_exe)) {
            printf("[%s] Creating %s Python environment in %s (via uv)...\n",
                   tag, scope, venv_dir);
            const char *venv_argv[] = { uv_exe, "venv", venv_dir, NULL };
            int vrc = run_argv(venv_argv);
            if (vrc == 0) {
                get_py_venv_paths(root, venv_dir, sizeof(venv_dir), py_exe, sizeof(py_exe),
                                  pip_exe, sizeof(pip_exe), site_dir, sizeof(site_dir));
            }
        }
        if (file_exists_path(py_exe)) {
            printf("[%s] %s %s Python package '%s' into %s (via uv)...\n",
                   tag, verb, scope, pkg_spec, venv_dir);
            const char *inst_argv[8];
            int k = 0;
            inst_argv[k++] = uv_exe;
            inst_argv[k++] = "pip";
            inst_argv[k++] = "install";
            if (upgrade) inst_argv[k++] = "--upgrade";
            inst_argv[k++] = "--python";
            inst_argv[k++] = py_exe;
            inst_argv[k++] = pkg_spec;
            inst_argv[k]   = NULL;
            int rc = run_argv(inst_argv);
            if (rc == 0) return 1;
            if (rc != 127 && rc >= 0) return 0;
        } else {
            ensure_dir(site_dir);
            printf("[%s] %s %s Python package '%s' into %s (via uv --target)...\n",
                   tag, verb, scope, pkg_spec, site_dir);
            const char *tgt_argv[8];
            int k = 0;
            tgt_argv[k++] = uv_exe;
            tgt_argv[k++] = "pip";
            tgt_argv[k++] = "install";
            if (upgrade) tgt_argv[k++] = "--upgrade";
            tgt_argv[k++] = "--target";
            tgt_argv[k++] = site_dir;
            tgt_argv[k++] = pkg_spec;
            tgt_argv[k]   = NULL;
            int rc = run_argv(tgt_argv);
            if (rc == 0) return 1;
            if (rc != 127 && rc >= 0) return 0;
        }
        /* Fall through to pip only if uv failed to launch. */
    }

#ifdef _WIN32
    const char *sys_py = "python";
#else
    const char *sys_py = "python3";
#endif

    if (!file_exists_path(pip_exe)) {
        if (file_exists_path(py_exe)) {
            /* Venv may have been created by uv without pip; try python -m pip directly. */
            const char *m_argv[7];
            int k = 0;
            m_argv[k++] = py_exe;
            m_argv[k++] = "-m";
            m_argv[k++] = "pip";
            m_argv[k++] = "install";
            if (upgrade) m_argv[k++] = "--upgrade";
            m_argv[k++] = pkg_spec;
            m_argv[k]   = NULL;
            printf("[%s] %s %s Python package '%s' into %s (via pip)...\n",
                   tag, verb, scope, pkg_spec, venv_dir);
            if (run_argv(m_argv) == 0) return 1;
        } else {
            const char *mk_argv[] = { sys_py, "-m", "venv", venv_dir, NULL };
            run_argv_ex(mk_argv, 1);
            get_py_venv_paths(root, venv_dir, sizeof(venv_dir), py_exe, sizeof(py_exe),
                              pip_exe, sizeof(pip_exe), site_dir, sizeof(site_dir));
        }
    }

    if (file_exists_path(pip_exe)) {
        printf("[%s] %s %s Python package '%s' into %s (via pip)...\n",
               tag, verb, scope, pkg_spec, venv_dir);
        const char *p_argv[5];
        int k = 0;
        p_argv[k++] = pip_exe;
        p_argv[k++] = "install";
        if (upgrade) p_argv[k++] = "--upgrade";
        p_argv[k++] = pkg_spec;
        p_argv[k]   = NULL;
        return run_argv(p_argv) == 0;
    }

    ensure_dir(site_dir);
    printf("[%s] %s %s Python package '%s' into %s (via pip --target)...\n",
           tag, verb, scope, pkg_spec, site_dir);
    const char *t_argv[9];
    int k = 0;
    t_argv[k++] = sys_py;
    t_argv[k++] = "-m";
    t_argv[k++] = "pip";
    t_argv[k++] = "install";
    if (upgrade) t_argv[k++] = "--upgrade";
    t_argv[k++] = "--target";
    t_argv[k++] = site_dir;
    t_argv[k++] = pkg_spec;
    t_argv[k]   = NULL;
    return run_argv(t_argv) == 0;
}

int foreign_install_pkg_ex(const char *lang_name, const char *pkg_spec, int is_global) {
    if (!lang_name || !*lang_name || !pkg_spec || !*pkg_spec) {
        fprintf(stderr, "Error: invalid package specification '%s:%s'\n",
                lang_name ? lang_name : "", pkg_spec ? pkg_spec : "");
        return 0;
    }

    char root[1024];
    if (!resolve_pkg_root(is_global, root, sizeof(root))) return 0;
    const char *scope = is_global ? "global" : "local";

    /* Native SUB (.sb) package installation: file, directory, or Git URL */
    if (strcmp(lang_name, "sb") == 0 || strcmp(lang_name, "sub") == 0) {
        char pkg_name[128] = "";
        const char *source = pkg_spec;
        /* Optional explicit alias syntax: name=source (only if not a URL with query =) */
        if (!is_git_url(pkg_spec)) {
            const char *eq = strchr(pkg_spec, '=');
            if (eq && eq > pkg_spec && eq[1]) {
                size_t nl = (size_t)(eq - pkg_spec);
                if (nl < sizeof(pkg_name)) {
                    memcpy(pkg_name, pkg_spec, nl);
                    pkg_name[nl] = '\0';
                    source = eq + 1;
                }
            }
        }
        if (!pkg_name[0]) {
            if (is_dir_path(source) && read_sub_json_name(source, pkg_name, sizeof(pkg_name))) {
                /* Prefer declared package name from sub.json */
            } else if (!derive_pkg_name(source, pkg_name, sizeof(pkg_name))) {
                /* Handle "." / "./" by resolving current working directory basename */
                char resolved[1024] = "";
#ifdef _WIN32
                if (_fullpath(resolved, source, sizeof(resolved)) &&
                    derive_pkg_name(resolved, pkg_name, sizeof(pkg_name))) {
                    /* resolved */
                } else
#else
                if (realpath(source, resolved) &&
                    derive_pkg_name(resolved, pkg_name, sizeof(pkg_name))) {
                    /* resolved */
                } else
#endif
                {
                    fprintf(stderr, "Error: cannot derive valid SUB package name from '%s'\n", source);
                    return 0;
                }
            }
        } else if (!safe_simple_name(pkg_name)) {
            fprintf(stderr, "Error: invalid SUB package name '%s'\n", pkg_name);
            return 0;
        }

        char sb_root[1200];
        snprintf(sb_root, sizeof(sb_root), "%s/sb", root);
        ensure_dir(sb_root);

        if (is_git_url(source)) {
            if (!safe_url_token(source)) {
                fprintf(stderr, "Error: unsafe characters in git URL '%s'\n", source);
                return 0;
            }
            char dst[1400];
            snprintf(dst, sizeof(dst), "%s/%s", sb_root, pkg_name);
            if (file_exists_path(dst)) remove_path_recursive(dst);
            printf("[sub install] Cloning %s SUB package '%s' from %s into %s...\n",
                   scope, pkg_name, source, dst);
            const char *git_argv[] = { "git", "clone", "--depth", "1", source, dst, NULL };
            return run_argv(git_argv) == 0;
        }

        if (is_reg_path(source)) {
            char dst[1400];
            snprintf(dst, sizeof(dst), "%s/%s.sb", sb_root, pkg_name);
            printf("[sub install] Installing %s SUB module '%s' into %s...\n",
                   scope, pkg_name, dst);
            return copy_file_simple(source, dst);
        }

        if (is_dir_path(source)) {
            char dst[1400];
            snprintf(dst, sizeof(dst), "%s/%s", sb_root, pkg_name);
            if (file_exists_path(dst)) remove_path_recursive(dst);
            printf("[sub install] Installing %s SUB package '%s' into %s...\n",
                   scope, pkg_name, dst);
            return copy_dir_recursive(source, dst);
        }

        fprintf(stderr, "Error: SUB package source '%s' not found (expected .sb file, directory, or git URL)\n",
                source);
        return 0;
    }

    ForeignLang lang = parse_lang(lang_name);
    if (!lang) {
        fprintf(stderr, "Error: `sub install` supports sb:<path|url>, python:<pkg>, js:<pkg>, rust:<crate>, and c:<lib>\n");
        return 0;
    }

    /* Native C shared library installation into <root>/c/ */
    if (lang == FOREIGN_C) {
        if (!is_reg_path(pkg_spec)) {
            fprintf(stderr, "Error: native library '%s' not found\n", pkg_spec);
            return 0;
        }
        const char *base = pkg_spec;
        for (const char *p = pkg_spec; *p; p++)
            if (*p == '/' || *p == '\\') base = p + 1;
        if (!safe_simple_name(base)) {
            fprintf(stderr, "Error: invalid native library filename '%s'\n", base);
            return 0;
        }
        char c_root[1200], dst[1400];
        snprintf(c_root, sizeof(c_root), "%s/c", root);
        ensure_dir(c_root);
        snprintf(dst, sizeof(dst), "%s/%s", c_root, base);
        printf("[sub install] Installing %s C library '%s' into %s...\n", scope, base, dst);
        return copy_file_simple(pkg_spec, dst);
    }

    if (!safe_pkg_token(pkg_spec)) {
        fprintf(stderr, "Error: invalid package specification '%s:%s'\n", lang_name, pkg_spec);
        return 0;
    }

    if (lang == FOREIGN_PYTHON) {
        return install_or_update_python_pkg(root, scope, pkg_spec, 0);
    }

    if (lang == FOREIGN_JS) {
        char js_dir[1200];
        snprintf(js_dir, sizeof(js_dir), "%s/js", root);
        ensure_js_manifest(js_dir);
        printf("[sub install] Installing %s npm package '%s' into %s...\n",
               scope, pkg_spec, js_dir);
        const char *npm_argv[] = { "npm", "install", "--prefix", js_dir, pkg_spec, NULL };
        return run_argv(npm_argv) == 0;
    }

    if (lang == FOREIGN_RUST) {
        /* Parse optional name=version (e.g. candle-core=0.8) */
        char crate[128], ver[64] = "*";
        const char *eq = strchr(pkg_spec, '=');
        if (eq) {
            size_t n = (size_t)(eq - pkg_spec);
            if (n >= sizeof(crate)) n = sizeof(crate) - 1;
            memcpy(crate, pkg_spec, n);
            crate[n] = '\0';
            snprintf(ver, sizeof(ver), "%s", eq + 1);
        } else {
            snprintf(crate, sizeof(crate), "%s", pkg_spec);
        }
        char mod[128];
        snprintf(mod, sizeof(mod), "%s", crate);
        for (char *p = mod; *p; p++) if (*p == '-') *p = '_';

        char dir[1200], src_dir[1260], toml_path[1280], rs_path[1280];
        snprintf(dir, sizeof(dir), "%s/rust/%s", root, mod);
        snprintf(src_dir, sizeof(src_dir), "%s/src", dir);
        snprintf(toml_path, sizeof(toml_path), "%s/Cargo.toml", dir);
        snprintf(rs_path, sizeof(rs_path), "%s/src/lib.rs", dir);
        ensure_dir(src_dir);

        if (!file_exists_path(toml_path)) {
            FILE *f = fopen(toml_path, "wb");
            if (f) {
                fprintf(f,
                    "[package]\nname = \"%s\"\nversion = \"0.1.0\"\nedition = \"2021\"\n\n"
                    "[lib]\ncrate-type = [\"cdylib\"]\n\n"
                    "[dependencies]\n%s = \"%s\"\n",
                    mod, crate, ver);
                fclose(f);
            }
        }
        if (!file_exists_path(rs_path)) {
            FILE *f = fopen(rs_path, "wb");
            if (f) {
                fprintf(f,
                    "use std::ffi::{CStr, CString};\n"
                    "use std::os::raw::c_char;\n\n"
                    "#[no_mangle]\n"
                    "pub extern \"C\" fn sub_bridge_call(req_ptr: *const c_char) -> *mut c_char {\n"
                    "    let _req = unsafe { CStr::from_ptr(req_ptr) }.to_str().unwrap_or(\"\");\n"
                    "    let resp = format!(\"{{\\\"ok\\\":true,\\\"val\\\":\\\"rust:%s ready\\\"}}\");\n"
                    "    CString::new(resp).unwrap().into_raw()\n"
                    "}\n\n"
                    "#[no_mangle]\n"
                    "pub extern \"C\" fn sub_bridge_free(ptr: *mut c_char) {\n"
                    "    if !ptr.is_null() { unsafe { let _ = CString::from_raw(ptr); } }\n"
                    "}\n",
                    crate);
                fclose(f);
            }
        }
        printf("[sub install] Building %s Rust cdylib bridge for '%s' (%s) in %s...\n",
               scope, crate, ver, dir);
        const char *cargo_argv[] = { "cargo", "build", "--release", "--manifest-path", toml_path, NULL };
        return run_argv(cargo_argv) == 0;
    }

    return 0;
}

int foreign_install_pkg(const char *lang_name, const char *pkg_spec) {
    return foreign_install_pkg_ex(lang_name, pkg_spec, 0);
}

int foreign_update_pkg(const char *lang_name, const char *pkg_spec, int is_global) {
    if (!lang_name || !*lang_name || !pkg_spec || !*pkg_spec) {
        fprintf(stderr, "Error: invalid package specification for update\n");
        return 0;
    }
    char root[1024];
    if (!resolve_pkg_root(is_global, root, sizeof(root))) return 0;
    const char *scope = is_global ? "global" : "local";

    if (strcmp(lang_name, "sb") == 0 || strcmp(lang_name, "sub") == 0) {
        char name[128];
        snprintf(name, sizeof(name), "%.127s", pkg_spec);
        size_t n = strlen(name);
        if (n > 3 && strcmp(name + n - 3, ".sb") == 0) name[n - 3] = '\0';
        if (!safe_simple_name(name)) {
            fprintf(stderr, "Error: invalid SUB package name '%s'\n", pkg_spec);
            return 0;
        }
        char dir[1400], git_dir[1420];
        snprintf(dir, sizeof(dir), "%s/sb/%s", root, name);
        snprintf(git_dir, sizeof(git_dir), "%s/.git", dir);
        if (is_dir_path(git_dir)) {
            printf("[sub update] Updating %s SUB git package '%s' in %s...\n", scope, name, dir);
            const char *git_argv[] = { "git", "-C", dir, "pull", "--ff-only", NULL };
            return run_argv(git_argv) == 0;
        }
        fprintf(stderr, "Error: %s SUB package '%s' is not a git-installed package (reinstall from source with `sub install`)\n",
                scope, name);
        return 0;
    }

    ForeignLang lang = parse_lang(lang_name);
    if (!lang || !safe_pkg_token(pkg_spec)) {
        fprintf(stderr, "Error: invalid package specification '%s:%s'\n", lang_name, pkg_spec);
        return 0;
    }

    if (lang == FOREIGN_PYTHON) {
        return install_or_update_python_pkg(root, scope, pkg_spec, 1);
    }

    if (lang == FOREIGN_JS) {
        char js_dir[1200];
        snprintf(js_dir, sizeof(js_dir), "%s/js", root);
        ensure_js_manifest(js_dir);
        printf("[sub update] Updating %s npm package '%s' in %s...\n", scope, pkg_spec, js_dir);
        const char *npm_argv[] = { "npm", "update", "--prefix", js_dir, pkg_spec, NULL };
        return run_argv(npm_argv) == 0;
    }

    if (lang == FOREIGN_RUST) {
        char mod[128];
        snprintf(mod, sizeof(mod), "%.127s", pkg_spec);
        for (char *p = mod; *p; p++) if (*p == '-') *p = '_';
        if (!safe_simple_name(mod)) return 0;
        char toml_path[1400];
        snprintf(toml_path, sizeof(toml_path), "%s/rust/%s/Cargo.toml", root, mod);
        if (!file_exists_path(toml_path)) {
            fprintf(stderr, "Error: %s Rust package '%s' is not installed\n", scope, mod);
            return 0;
        }
        printf("[sub update] Updating %s Rust crate '%s'...\n", scope, mod);
        const char *upd_argv[] = { "cargo", "update", "--manifest-path", toml_path, NULL };
        if (run_argv(upd_argv) != 0) return 0;
        const char *bld_argv[] = { "cargo", "build", "--release", "--manifest-path", toml_path, NULL };
        return run_argv(bld_argv) == 0;
    }

    fprintf(stderr, "Error: `sub update` is not applicable for C libraries (reinstall with `sub install`)\n");
    return 0;
}

static int ascii_prefix_eq_ci(const char *s, const char *prefix, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (!s[i]) return 0;
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)prefix[i])) return 0;
    }
    return 1;
}

static int remove_python_site_pkg(const char *root, const char *pkg_spec) {
    char mod[128];
    extract_python_base_name(pkg_spec, mod, sizeof(mod));
    if (!safe_simple_name(mod)) return 0;

    char site_dir[1200], p1[1400], p2[1400];
    snprintf(site_dir, sizeof(site_dir), "%s/python_site", root);
    snprintf(p1, sizeof(p1), "%s/%s", site_dir, mod);
    snprintf(p2, sizeof(p2), "%s/%s.py", site_dir, mod);
    int removed = 0;
    if (remove_path_recursive(p1)) removed = 1;
    if (remove_path_recursive(p2)) removed = 1;

    /* Clean matching .dist-info / .egg-info metadata directories in python_site */
    if (is_dir_path(site_dir)) {
        size_t mlen = strlen(mod);
#ifdef _WIN32
        char pat[2048];
        int wp = snprintf(pat, sizeof(pat), "%s\\*", site_dir);
        if (wp > 0 && (size_t)wp < sizeof(pat)) {
            WIN32_FIND_DATAA fd;
            HANDLE h = FindFirstFileA(pat, &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    const char *n = fd.cFileName;
                    if ((strstr(n, ".dist-info") || strstr(n, ".egg-info")) &&
                        ascii_prefix_eq_ci(n, mod, mlen) &&
                        (n[mlen] == '-' || n[mlen] == '.')) {
                        char mp[2048];
                        int w = snprintf(mp, sizeof(mp), "%s\\%s", site_dir, n);
                        if (w > 0 && (size_t)w < sizeof(mp) && remove_path_recursive(mp)) removed = 1;
                    }
                } while (FindNextFileA(h, &fd));
                FindClose(h);
            }
        }
#else
        DIR *d = opendir(site_dir);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                const char *n = ent->d_name;
                if ((strstr(n, ".dist-info") || strstr(n, ".egg-info")) &&
                    ascii_prefix_eq_ci(n, mod, mlen) &&
                    (n[mlen] == '-' || n[mlen] == '.')) {
                    char mp[2048];
                    int w = snprintf(mp, sizeof(mp), "%s/%s", site_dir, n);
                    if (w > 0 && (size_t)w < sizeof(mp) && remove_path_recursive(mp)) removed = 1;
                }
            }
            closedir(d);
        }
#endif
    }
    return removed;
}

int foreign_uninstall_pkg(const char *lang_name, const char *pkg_spec, int is_global) {
    if (!lang_name || !*lang_name || !pkg_spec || !*pkg_spec) {
        fprintf(stderr, "Error: invalid package specification for uninstall\n");
        return 0;
    }
    char root[1024];
    if (!resolve_pkg_root(is_global, root, sizeof(root))) return 0;
    const char *scope = is_global ? "global" : "local";

    if (strcmp(lang_name, "sb") == 0 || strcmp(lang_name, "sub") == 0) {
        char name[128];
        snprintf(name, sizeof(name), "%.127s", pkg_spec);
        size_t n = strlen(name);
        if (n > 3 && strcmp(name + n - 3, ".sb") == 0) name[n - 3] = '\0';
        if (!safe_simple_name(name)) {
            fprintf(stderr, "Error: invalid SUB package name '%s'\n", pkg_spec);
            return 0;
        }
        char p_file[1400], p_dir[1400];
        snprintf(p_file, sizeof(p_file), "%s/sb/%s.sb", root, name);
        snprintf(p_dir, sizeof(p_dir), "%s/sb/%s", root, name);
        if (file_exists_path(p_file) && remove_path_recursive(p_file)) {
            printf("[sub uninstall] Removed %s SUB module '%s'\n", scope, name);
            return 1;
        }
        if (file_exists_path(p_dir) && remove_path_recursive(p_dir)) {
            printf("[sub uninstall] Removed %s SUB package '%s'\n", scope, name);
            return 1;
        }
        fprintf(stderr, "Error: %s SUB package '%s' is not installed\n", scope, name);
        return 0;
    }

    ForeignLang lang = parse_lang(lang_name);
    if (!lang || !safe_pkg_token(pkg_spec)) {
        fprintf(stderr, "Error: invalid package specification '%s:%s'\n", lang_name, pkg_spec);
        return 0;
    }

    if (lang == FOREIGN_RUST) {
        char mod[128];
        snprintf(mod, sizeof(mod), "%.127s", pkg_spec);
        for (char *p = mod; *p; p++) if (*p == '-') *p = '_';
        if (!safe_simple_name(mod)) return 0;
        char dir[1400];
        snprintf(dir, sizeof(dir), "%s/rust/%s", root, mod);
        if (remove_path_recursive(dir)) {
            printf("[sub uninstall] Removed %s Rust package '%s'\n", scope, mod);
            return 1;
        }
        fprintf(stderr, "Error: %s Rust package '%s' is not installed\n", scope, mod);
        return 0;
    }

    if (lang == FOREIGN_C) {
        if (!safe_simple_name(pkg_spec)) return 0;
        char path[1400];
        snprintf(path, sizeof(path), "%s/c/%s", root, pkg_spec);
        if (remove_path_recursive(path)) {
            printf("[sub uninstall] Removed %s C library '%s'\n", scope, pkg_spec);
            return 1;
        }
        fprintf(stderr, "Error: %s C library '%s' is not installed\n", scope, pkg_spec);
        return 0;
    }

    if (lang == FOREIGN_JS) {
        char js_dir[1200];
        snprintf(js_dir, sizeof(js_dir), "%s/js", root);
        printf("[sub uninstall] Removing %s npm package '%s' from %s...\n", scope, pkg_spec, js_dir);
        const char *npm_argv[] = { "npm", "uninstall", "--prefix", js_dir, pkg_spec, NULL };
        return run_argv(npm_argv) == 0;
    }

    if (lang == FOREIGN_PYTHON) {
        char venv_dir[1200], py_exe[1300], pip_exe[1300], site_dir[1200];
        get_py_venv_paths(root, venv_dir, sizeof(venv_dir), py_exe, sizeof(py_exe),
                          pip_exe, sizeof(pip_exe), site_dir, sizeof(site_dir));
        char uv_exe[1024];
        if (file_exists_path(py_exe) && find_uv_exe(uv_exe, sizeof(uv_exe))) {
            printf("[sub uninstall] Removing %s Python package '%s' (via uv)...\n", scope, pkg_spec);
            const char *uv_argv[] = { uv_exe, "pip", "uninstall", "--python", py_exe, pkg_spec, NULL };
            if (run_argv(uv_argv) == 0) return 1;
        }
        if (file_exists_path(pip_exe)) {
            printf("[sub uninstall] Removing %s Python package '%s' (via pip)...\n", scope, pkg_spec);
            const char *pip_argv[] = { pip_exe, "uninstall", "-y", pkg_spec, NULL };
            if (run_argv(pip_argv) == 0) return 1;
        }
        if (remove_python_site_pkg(root, pkg_spec)) {
            printf("[sub uninstall] Removed %s Python package '%s'\n", scope, pkg_spec);
            return 1;
        }
        fprintf(stderr, "Error: %s Python package '%s' is not installed\n", scope, pkg_spec);
        return 0;
    }

    return 0;
}

typedef struct {
    char **items;
    int    count;
    int    cap;
} StrList;

static void sl_push(StrList *sl, const char *s) {
    if (!s || !*s) return;
    for (int i = 0; i < sl->count; i++) {
        if (strcmp(sl->items[i], s) == 0) return;
    }
    if (sl->count >= sl->cap) {
        int nc = sl->cap ? sl->cap * 2 : 16;
        char **grown = (char **)realloc(sl->items, (size_t)nc * sizeof(char *));
        if (!grown) return;
        sl->items = grown;
        sl->cap = nc;
    }
    sl->items[sl->count++] = strdup(s);
}

static void sl_free(StrList *sl) {
    for (int i = 0; i < sl->count; i++) free(sl->items[i]);
    free(sl->items);
    sl->items = NULL;
    sl->count = sl->cap = 0;
}

static int sl_cmp(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static void sl_sort(StrList *sl) {
    if (sl->count > 1) qsort(sl->items, (size_t)sl->count, sizeof(char *), sl_cmp);
}

static void collect_dir_entries(const char *dir, int skip_meta, StrList *out) {
    if (!is_dir_path(dir)) return;
#ifdef _WIN32
    char pat[2048];
    int wp = snprintf(pat, sizeof(pat), "%s\\*", dir);
    if (wp > 0 && (size_t)wp < sizeof(pat)) {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                const char *n = fd.cFileName;
                if (n[0] == '.') continue;
                if (skip_meta && (strstr(n, ".dist-info") || strstr(n, ".egg-info") || strcmp(n, "__pycache__") == 0))
                    continue;
                sl_push(out, n);
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
    }
#else
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            const char *n = ent->d_name;
            if (n[0] == '.') continue;
            if (skip_meta && (strstr(n, ".dist-info") || strstr(n, ".egg-info") || strcmp(n, "__pycache__") == 0))
                continue;
            sl_push(out, n);
        }
        closedir(d);
    }
#endif
    sl_sort(out);
}

static void collect_site_packages_dists(const char *sp_dir, StrList *out) {
    if (!is_dir_path(sp_dir)) return;
    int found_dist = 0;
#ifdef _WIN32
    char pat[2048];
    int wp = snprintf(pat, sizeof(pat), "%s\\*", sp_dir);
    if (wp > 0 && (size_t)wp < sizeof(pat)) {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                const char *n = fd.cFileName;
                const char *di = strstr(n, ".dist-info");
                if (di && di[10] == '\0') {
                    size_t len = (size_t)(di - n);
                    if (len > 0 && len < 200) {
                        char label[220];
                        memcpy(label, n, len);
                        label[len] = '\0';
                        char *dash = strrchr(label, '-');
                        if (dash && dash > label && dash[1]) {
                            char fmt[512];
                            *dash = '\0';
                            int wf = snprintf(fmt, sizeof(fmt), "%s==%s", label, dash + 1);
                            if (wf > 0 && (size_t)wf < sizeof(fmt)) sl_push(out, fmt);
                        } else {
                            sl_push(out, label);
                        }
                        found_dist = 1;
                    }
                }
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
    }
#else
    DIR *d = opendir(sp_dir);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            const char *n = ent->d_name;
            const char *di = strstr(n, ".dist-info");
            if (di && di[10] == '\0') {
                size_t len = (size_t)(di - n);
                if (len > 0 && len < 200) {
                    char label[220];
                    memcpy(label, n, len);
                    label[len] = '\0';
                    char *dash = strrchr(label, '-');
                    if (dash && dash > label && dash[1]) {
                        char fmt[512];
                        *dash = '\0';
                        int wf = snprintf(fmt, sizeof(fmt), "%s==%s", label, dash + 1);
                        if (wf > 0 && (size_t)wf < sizeof(fmt)) sl_push(out, fmt);
                    } else {
                        sl_push(out, label);
                    }
                    found_dist = 1;
                }
            }
        }
        closedir(d);
    }
#endif
    if (!found_dist) {
        collect_dir_entries(sp_dir, 1, out);
    } else {
        sl_sort(out);
    }
}

static void collect_python_venv_pkgs(const char *venv_dir, StrList *out) {
    if (!is_dir_path(venv_dir)) return;
#ifdef _WIN32
    char sp[2048];
    int w = snprintf(sp, sizeof(sp), "%s\\Lib\\site-packages", venv_dir);
    if (w > 0 && (size_t)w < sizeof(sp)) collect_site_packages_dists(sp, out);
#else
    char lib_dir[2048];
    int wl = snprintf(lib_dir, sizeof(lib_dir), "%s/lib", venv_dir);
    if (wl <= 0 || (size_t)wl >= sizeof(lib_dir)) return;
    DIR *d = opendir(lib_dir);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strncmp(ent->d_name, "python", 6) == 0) {
                char sp[2048];
                int w = snprintf(sp, sizeof(sp), "%s/%s/site-packages", lib_dir, ent->d_name);
                if (w > 0 && (size_t)w < sizeof(sp)) collect_site_packages_dists(sp, out);
            }
        }
        closedir(d);
    }
#endif
}

static void print_str_list(const char *label, const StrList *sl) {
    printf("  %-14s ", label);
    if (sl->count == 0) {
        printf("(none)\n");
        return;
    }
    for (int i = 0; i < sl->count; i++) {
        if (i > 0) printf(", ");
        printf("%s", sl->items[i]);
    }
    printf("\n");
}

static void append_json_str_list(JBuf *jb, const StrList *sl) {
    jbuf_append_n(jb, "[", 1);
    for (int i = 0; i < sl->count; i++) {
        if (i > 0) jbuf_append_n(jb, ",", 1);
        jbuf_append_json_str(jb, sl->items[i]);
    }
    jbuf_append_n(jb, "]", 1);
}

static void list_pkg_scope(const char *title, const char *root) {
    char p_sb[1200], p_pyv[1200], p_pys[1200], p_js[1200], p_rs[1200], p_c[1200];
    snprintf(p_sb,  sizeof(p_sb),  "%s/sb", root);
    snprintf(p_pyv, sizeof(p_pyv), "%s/python", root);
    snprintf(p_pys, sizeof(p_pys), "%s/python_site", root);
    snprintf(p_js,  sizeof(p_js),  "%s/js/node_modules", root);
    snprintf(p_rs,  sizeof(p_rs),  "%s/rust", root);
    snprintf(p_c,   sizeof(p_c),   "%s/c", root);

    StrList sb = {0}, pyv = {0}, pys = {0}, js = {0}, rs = {0}, c = {0};
    collect_dir_entries(p_sb, 0, &sb);
    collect_python_venv_pkgs(p_pyv, &pyv);
    collect_dir_entries(p_pys, 1, &pys);
    collect_dir_entries(p_js, 0, &js);
    collect_dir_entries(p_rs, 0, &rs);
    collect_dir_entries(p_c, 0, &c);

    printf("%s (%s):\n", title, root);
    print_str_list("SUB (.sb):", &sb);
    if (!is_dir_path(p_pyv)) {
        printf("  %-14s (none)\n", "Python venv:");
    } else if (pyv.count == 0) {
        printf("  %-14s active (empty)\n", "Python venv:");
    } else {
        printf("  %-14s active: ", "Python venv:");
        for (int i = 0; i < pyv.count; i++) {
            if (i > 0) printf(", ");
            printf("%s", pyv.items[i]);
        }
        printf("\n");
    }
    print_str_list("Python site:", &pys);
    print_str_list("Node.js/npm:", &js);
    print_str_list("Rust crates:", &rs);
    print_str_list("Native C:", &c);

    sl_free(&sb); sl_free(&pyv); sl_free(&pys);
    sl_free(&js); sl_free(&rs);  sl_free(&c);
}

static void append_scope_json(JBuf *jb, const char *root) {
    char p_sb[1200], p_pyv[1200], p_pys[1200], p_js[1200], p_rs[1200], p_c[1200];
    snprintf(p_sb,  sizeof(p_sb),  "%s/sb", root);
    snprintf(p_pyv, sizeof(p_pyv), "%s/python", root);
    snprintf(p_pys, sizeof(p_pys), "%s/python_site", root);
    snprintf(p_js,  sizeof(p_js),  "%s/js/node_modules", root);
    snprintf(p_rs,  sizeof(p_rs),  "%s/rust", root);
    snprintf(p_c,   sizeof(p_c),   "%s/c", root);

    StrList sb = {0}, pyv = {0}, pys = {0}, js = {0}, rs = {0}, c = {0};
    collect_dir_entries(p_sb, 0, &sb);
    collect_python_venv_pkgs(p_pyv, &pyv);
    collect_dir_entries(p_pys, 1, &pys);
    collect_dir_entries(p_js, 0, &js);
    collect_dir_entries(p_rs, 0, &rs);
    collect_dir_entries(p_c, 0, &c);

    jbuf_append(jb, "{\"root\":");
    jbuf_append_json_str(jb, root);
    jbuf_append(jb, ",\"sb\":");
    append_json_str_list(jb, &sb);
    jbuf_append(jb, ",\"python_venv_active\":");
    jbuf_append(jb, is_dir_path(p_pyv) ? "true" : "false");
    jbuf_append(jb, ",\"python_venv\":");
    append_json_str_list(jb, &pyv);
    jbuf_append(jb, ",\"python_site\":");
    append_json_str_list(jb, &pys);
    jbuf_append(jb, ",\"js\":");
    append_json_str_list(jb, &js);
    jbuf_append(jb, ",\"rust\":");
    append_json_str_list(jb, &rs);
    jbuf_append(jb, ",\"c\":");
    append_json_str_list(jb, &c);
    jbuf_append_n(jb, "}", 1);

    sl_free(&sb); sl_free(&pyv); sl_free(&pys);
    sl_free(&js); sl_free(&rs);  sl_free(&c);
}

int foreign_list_pkgs_ex(int scope_mode, int as_json) {
    char gdir[1024] = "";
    int has_global = foreign_global_pkgs_dir(gdir, sizeof(gdir));
    const char *py_inst = foreign_python_installer_name();

    if (as_json) {
        JBuf jb;
        jbuf_init(&jb);
        jbuf_append(&jb, "{\"python_installer\":");
        jbuf_append_json_str(&jb, py_inst);
        jbuf_append(&jb, ",\"global_root\":");
        jbuf_append_json_str(&jb, has_global ? gdir : "");
        if (scope_mode == 0 || scope_mode == 1) {
            jbuf_append(&jb, ",\"local\":");
            append_scope_json(&jb, ".sub_pkgs");
        }
        if ((scope_mode == 0 || scope_mode == 2) && has_global) {
            jbuf_append(&jb, ",\"global\":");
            append_scope_json(&jb, gdir);
        }
        jbuf_append(&jb, "}\n");
        fputs(jb.data, stdout);
        free(jb.data);
        return 1;
    }

    printf("Python installer: %s%s\n\n", py_inst,
           strcmp(py_inst, "uv") == 0 ? " (fast mode)" : " (install uv for faster Python packages)");

    if (scope_mode == 0 || scope_mode == 1) {
        list_pkg_scope("Local SUB Packages", ".sub_pkgs");
    }
    if ((scope_mode == 0 || scope_mode == 2) && has_global) {
        if (scope_mode == 0) printf("\n");
        list_pkg_scope("Global SUB Packages", gdir);
    }
    return 1;
}

int foreign_list_pkgs(void) {
    return foreign_list_pkgs_ex(0, 0);
}
