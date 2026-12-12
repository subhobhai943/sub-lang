#define _GNU_SOURCE
#include "module.h"
#include "windows_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(__FreeBSD__) || defined(__DragonFly__) || defined(__NetBSD__)
#include <sys/types.h>
#include <sys/sysctl.h>
#endif

#ifdef _WIN32
#  include <windows.h>
#  define PATH_SEP      '\\'
#  define PATH_LIST_SEP ';'
#else
#  include <unistd.h>
#  define PATH_SEP      '/'
#  define PATH_LIST_SEP ':'
#endif
#ifdef __APPLE__
#  include <mach-o/dyld.h>
#endif

#define MODULE_MAX 256

static char *g_source = NULL;                  /* file currently being parsed */
static char *g_included[MODULE_MAX]; static int g_nincluded = 0;
static char *g_stack[MODULE_MAX];    static int g_nstack = 0;

/* ---------------------------------------------------------------- */

void module_set_source(const char *path) {
    free(g_source);
    g_source = path ? strdup(path) : NULL;
}

const char *module_current_source(void) { return g_source; }

void module_reset(void) {
    for (int i = 0; i < g_nincluded; i++) free(g_included[i]);
    for (int i = 0; i < g_nstack; i++) free(g_stack[i]);
    g_nincluded = g_nstack = 0;
}

/* ---------------------------------------------------------------- */

static int is_sep(char c) {
#ifdef _WIN32
    return c == '\\' || c == '/';
#else
    return c == '/';
#endif
}

/* The directory part of a path, or "." when there is none. Caller frees. */
static char *dir_of(const char *path) {
    if (!path) return strdup(".");
    const char *last = NULL;
    for (const char *p = path; *p; p++)
        if (is_sep(*p)) last = p;
    if (!last) return strdup(".");
    size_t n = (size_t)(last - path);
    if (n == 0) n = 1;                          /* "/foo" -> "/" */
#ifdef _WIN32
    if (n == 2 && path[1] == ':') n = 3;        /* "C:\foo" -> "C:\" */
#endif
    char *d = malloc(n + 1);
    if (!d) return NULL;
    memcpy(d, path, n);
    d[n] = '\0';
    return d;
}

static char *join_path(const char *dir, const char *name) {
    if (!dir || !name) return NULL;
    size_t dn = strlen(dir);
    int need = dn > 0 && !is_sep(dir[dn - 1]);
    char *out = malloc(dn + (size_t)need + strlen(name) + 1);
    if (!out) return NULL;
    memcpy(out, dir, dn);
    if (need) out[dn] = PATH_SEP;
    strcpy(out + dn + need, name);
    return out;
}

static int readable(const char *path) {
    if (!path || !*path) return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
#ifdef _WIN32
    if ((st.st_mode & _S_IFREG) == 0) return 0;
#else
    if (!S_ISREG(st.st_mode)) return 0;
#endif
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

int module_global_pkgs_dir(char *buf, size_t sz) {
    if (!buf || sz < 16) return 0;
    const char *sub_home = getenv("SUB_HOME");
    if (sub_home && *sub_home) {
        size_t len = strlen(sub_home);
        while (len > 1 && is_sep(sub_home[len - 1])) len--;
        if (len >= sz) return 0;
        memcpy(buf, sub_home, len);
        buf[len] = '\0';
        return 1;
    }
#ifdef _WIN32
    const char *home = getenv("USERPROFILE");
    if (!home || !*home) home = getenv("HOME");
    if (!home || !*home) return 0;
    int n = snprintf(buf, sz, "%s\\.sub_pkgs", home);
#else
    const char *home = getenv("HOME");
    if (!home || !*home) return 0;
    int n = snprintf(buf, sz, "%s/.sub_pkgs", home);
#endif
    return n > 0 && (size_t)n < sz;
}

/* Full path of the running executable, or NULL. Used to find the stdlib that
   shipped alongside it, so an unpacked release tarball works with no setup. */
static char *exe_path(void) {
    char buf[4096];
#if defined(_WIN32)
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)sizeof buf);
    if (n == 0 || n >= sizeof buf) return NULL;
    return strdup(buf);
#elif defined(__APPLE__)
    uint32_t n = (uint32_t)sizeof buf;
    if (_NSGetExecutablePath(buf, &n) != 0) return NULL;
    return strdup(buf);
#elif defined(__FreeBSD__) || defined(__DragonFly__)
    /* No /proc/self/exe by default on FreeBSD (procfs is off unless
       mounted). KERN_PROC_PATHNAME is the supported way, and it works
       with no privileges and no mounts. */
    size_t n = sizeof buf;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1 };
    if (sysctl(mib, 4, buf, &n, NULL, 0) != 0) return NULL;
    return strdup(buf);
#elif defined(__NetBSD__)
    size_t n = sizeof buf;
    int mib[4] = { CTL_KERN, KERN_PROC_ARGS, -1, KERN_PROC_PATHNAME };
    if (sysctl(mib, 4, buf, &n, NULL, 0) == 0 && n > 0) return strdup(buf);
    ssize_t rn = readlink("/proc/curproc/exe", buf, sizeof buf - 1);
    if (rn > 0) { buf[rn] = '\0'; return strdup(buf); }
    return NULL;
#elif defined(__OpenBSD__)
    /* OpenBSD intentionally omits /proc/self/exe; callers fall back to
       SUB_STDLIB and standard install directories (/usr/local/lib/sub/stdlib). */
    return NULL;
#else
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return NULL;
    buf[n] = '\0';
    return strdup(buf);
#endif
}

char *module_read(const char *path) {
    if (!path) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

/* ---------------------------------------------------------------- */

/* Record one candidate in the "tried" list, so a failed import can say where
   it looked instead of only that it failed. */
static void note(char **tried, const char *path) {
    if (!tried) return;
    size_t have = *tried ? strlen(*tried) : 0;
    size_t need = have + strlen(path) + 8;
    char *grown = realloc(*tried, need);
    if (!grown) return;
    if (!have) grown[0] = '\0';
    strcat(grown, "  ");
    strcat(grown, path);
    strcat(grown, "\n");
    *tried = grown;
}

/* Try `dir/name` and `dir/name.sb`. Returns a match or NULL. */
static char *try_dir(const char *dir, const char *name, char **tried) {
    if (!dir) return NULL;

    char *direct = join_path(dir, name);
    if (direct) {
        note(tried, direct);
        if (readable(direct)) return direct;
        free(direct);
    }

    size_t n = strlen(name);
    if (n > 3 && strcmp(name + n - 3, ".sb") == 0) return NULL;  /* already had one */

    char *with_ext = malloc(n + 4);
    if (!with_ext) return NULL;
    memcpy(with_ext, name, n);
    strcpy(with_ext + n, ".sb");
    char *cand = join_path(dir, with_ext);
    free(with_ext);
    if (cand) {
        note(tried, cand);
        if (readable(cand)) return cand;
        free(cand);
    }
    return NULL;
}

/* Extract top-level "entry" string from a package's sub.json manifest if valid
   and strictly relative (no leading separator, drive prefix, or ".." segment). */
static int read_sub_json_entry(const char *pkg_sub, char *out, size_t sz) {
    if (!pkg_sub || !out || sz < 4) return 0;
    char *manifest = join_path(pkg_sub, "sub.json");
    if (!manifest) return 0;
    char *text = module_read(manifest);
    free(manifest);
    if (!text) return 0;

    int found = 0;
    const char *p = text;
    while ((p = strstr(p, "\"entry\"")) != NULL) {
        p += 7;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != ':') continue;
        p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != '"') continue;
        p++;
        size_t n = 0;
        while (*p && *p != '"' && n + 1 < sz) {
            if (*p == '\\' && p[1]) {
                p++;
                if (*p == '"' || *p == '\\' || *p == '/') out[n++] = *p++;
                else { n = 0; break; }
            } else {
                out[n++] = *p++;
            }
        }
        if (*p == '"' && n > 0) {
            out[n] = '\0';
            /* Reject absolute paths, drive letters, and parent traversal */
            if (!is_sep(out[0]) && !strstr(out, "..") && !strchr(out, ':')) {
                found = 1;
                break;
            }
        }
    }
    free(text);
    return found;
}

/* Try a package root (`<dir>/<name>`, `<dir>/<name>.sb`, sub.json entry,
   `<dir>/<name>/mod.sb`, `<dir>/<name>/index.sb`, `<dir>/<name>/src/mod.sb`,
   `<dir>/<name>/src/index.sb`, `<dir>/<name>/<name>.sb`). */
static char *try_pkg_dir(const char *dir, const char *name, char **tried) {
    char *hit = try_dir(dir, name, tried);
    if (hit) return hit;

    char *pkg_sub = join_path(dir, name);
    if (!pkg_sub) return NULL;

    char entry[256];
    if (read_sub_json_entry(pkg_sub, entry, sizeof(entry))) {
        hit = try_dir(pkg_sub, entry, tried);
    }
    if (!hit) hit = try_dir(pkg_sub, "mod.sb", tried);
    if (!hit) hit = try_dir(pkg_sub, "index.sb", tried);
    if (!hit) {
        char *src_sub = join_path(pkg_sub, "src");
        if (src_sub) {
            hit = try_dir(src_sub, "mod.sb", tried);
            if (!hit) hit = try_dir(src_sub, "index.sb", tried);
            free(src_sub);
        }
    }
    if (!hit) {
        const char *leaf = name;
        for (const char *p = name; *p; p++)
            if (is_sep(*p)) leaf = p + 1;
        if (*leaf) hit = try_dir(pkg_sub, leaf, tried);
    }
    free(pkg_sub);
    return hit;
}

char *module_resolve(const char *name, const char *importing_file, char **tried) {
    if (!name || !*name) return NULL;
    if (tried) *tried = NULL;

    /* An absolute path, or one written relative to the importing file with an
       explicit ./ or ../, means exactly what it says. */
    int anchored = is_sep(name[0]) || name[0] == '.'
#ifdef _WIN32
                   || (name[0] && name[1] == ':')
#endif
                   ;

    char *from = dir_of(importing_file);
    if (anchored && (is_sep(name[0])
#ifdef _WIN32
                     || (name[0] && name[1] == ':')
#endif
                     )) {
        char *hit = try_dir("", name, tried);
        free(from);
        return hit;
    }

    /* 1. beside the importing file */
    char *hit = try_dir(from, name, tried);
    free(from);
    if (hit) return hit;

    /* 2. $SUB_PATH */
    const char *env = getenv("SUB_PATH");
    if (env && *env) {
        char *copy = strdup(env);
        if (copy) {
            char *p = copy;
            while (p && *p) {
                char *sep = strchr(p, PATH_LIST_SEP);
                if (sep) *sep = '\0';
                if (*p) {
                    hit = try_pkg_dir(p, name, tried);
                    if (hit) { free(copy); return hit; }
                }
                p = sep ? sep + 1 : NULL;
            }
            free(copy);
        }
    }

    /* 3. project-local .sub_pkgs/sb/ and 4. global $SUB_HOME/sb/ (~/.sub_pkgs/sb/) */
    if (!anchored) {
#ifdef _WIN32
        hit = try_pkg_dir(".sub_pkgs\\sb", name, tried);
#else
        hit = try_pkg_dir(".sub_pkgs/sb", name, tried);
#endif
        if (hit) return hit;

        char gdir[1024];
        if (module_global_pkgs_dir(gdir, sizeof(gdir))) {
            char *gsb = join_path(gdir, "sb");
            if (gsb) {
                hit = try_pkg_dir(gsb, name, tried);
                free(gsb);
                if (hit) return hit;
            }
        }
    }

    /* 5 and 6. the stdlib shipped with the binary */
    char *exe = exe_path();
    if (exe) {
        char *bindir = dir_of(exe);
        free(exe);
        if (bindir) {
            char *lib = join_path(bindir, "stdlib");
            if (lib) { hit = try_dir(lib, name, tried); free(lib); }
            if (!hit) {
                char *up = join_path(bindir, ".." );
                if (up) {
                    char *libsub = join_path(up, "lib" );
                    free(up);
                    if (libsub) {
                        char *l2 = join_path(libsub, "sub");
                        free(libsub);
                        if (l2) {
                            char *l3 = join_path(l2, "stdlib");
                            free(l2);
                            if (l3) { hit = try_dir(l3, name, tried); free(l3); }
                        }
                    }
                }
            }
            free(bindir);
            if (hit) return hit;
        }
    }

    return NULL;
}

/* ---------------------------------------------------------------- */

/* Two spellings of one file -- "math" and "./math.sb" -- must count as the
   same module or it gets spliced twice. Comparing the resolved paths is
   enough for the shapes module_resolve() produces. */
static int same_file(const char *a, const char *b) {
    return a && b && strcmp(a, b) == 0;
}

int module_already_included(const char *resolved_path) {
    if (!resolved_path) return 0;
    for (int i = 0; i < g_nincluded; i++)
        if (same_file(g_included[i], resolved_path)) return 1;
    if (g_nincluded < MODULE_MAX)
        g_included[g_nincluded++] = strdup(resolved_path);
    return 0;
}

int module_in_progress(const char *resolved_path) {
    if (!resolved_path) return 0;
    for (int i = 0; i < g_nstack; i++)
        if (same_file(g_stack[i], resolved_path)) return 1;
    return 0;
}

void module_push(const char *resolved_path) {
    if (resolved_path && g_nstack < MODULE_MAX)
        g_stack[g_nstack++] = strdup(resolved_path);
}

void module_pop(void) {
    if (g_nstack > 0) free(g_stack[--g_nstack]);
}
