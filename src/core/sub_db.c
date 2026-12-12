/* ============================================================================
 * SUB Language - Runtime Database Engine (SQLite3 + PostgreSQL Wire v3.0)
 * File: src/core/sub_db.c
 *
 * Implements:
 *   1. Dynamic SQLite3 driver (dlopen / LoadLibraryA, zero -lsqlite3 link dep)
 *      with parameterized bindings, typed column extraction, WAL/FK/timeout,
 *      multi-statement DDL, and transactions.
 *   2. Native PostgreSQL Wire Protocol v3.0 client (zero libpq link dep)
 *      over TCP + optional SSLRequest -> TLS 1.2/1.3 (via sub_tls), with
 *      Cleartext, MD5, and RFC 5802 SCRAM-SHA-256 auth (built-in SHA-256,
 *      HMAC-SHA-256, PBKDF2-HMAC-SHA-256, MD5, Base64), Extended Query
 *      Protocol parameterized $1..$N statements, typed OID decoding, and
 *      strict wire-frame bounds validation.
 * ============================================================================ */

#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "sub_db.h"
#include "sub_tls.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#endif

/* ============================================================================
 * Shared Utilities & Error State
 * ============================================================================ */

#define SUB_DB_MAX_HANDLES      256
#define SUB_DB_PG_MAX_MSG_LEN   (32 * 1024 * 1024)
#define SUB_DB_PG_MAX_COLS      4096
#define SUB_DB_PG_DEFAULT_TMO   15000

static char g_db_err[512] = "";

static void db_set_err(const char *msg) {
    if (!msg) msg = "";
    snprintf(g_db_err, sizeof(g_db_err), "%s", msg);
}

static void db_set_errf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_db_err, sizeof(g_db_err), fmt, ap);
    va_end(ap);
}

static char *db_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static char *db_strndup(const char *s, size_t n) {
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    if (n > 0 && s) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

#ifndef _WIN32
static void db_copy_str(char *dst, size_t dst_cap, const char *src) {
    if (!dst || dst_cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= dst_cap) n = dst_cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int db_ct_equal(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}
#endif

const char *sub_db_last_error(void) {
    return g_db_err;
}

/* Result construction & cleanup */
static SubDbResult *db_res_new(int col_count) {
    SubDbResult *r = (SubDbResult *)calloc(1, sizeof(SubDbResult));
    if (!r) return NULL;
    r->col_count = col_count;
    if (col_count > 0) {
        r->col_names = (char **)calloc((size_t)col_count, sizeof(char *));
        if (!r->col_names) { free(r); return NULL; }
    }
    return r;
}

static SubDbVal *db_res_add_row(SubDbResult *r) {
    if (!r) return NULL;
    if (r->row_count >= r->row_cap) {
        int ncap = r->row_cap ? r->row_cap * 2 : 16;
        SubDbVal **nr = (SubDbVal **)realloc(r->rows, (size_t)ncap * sizeof(SubDbVal *));
        if (!nr) return NULL;
        r->rows = nr;
        r->row_cap = ncap;
    }
    SubDbVal *row = (SubDbVal *)calloc(r->col_count > 0 ? (size_t)r->col_count : 1, sizeof(SubDbVal));
    if (!row) return NULL;
    r->rows[r->row_count++] = row;
    return row;
}

void sub_db_result_free(SubDbResult *res) {
    if (!res) return;
    if (res->col_names) {
        for (int c = 0; c < res->col_count; c++) free(res->col_names[c]);
        free(res->col_names);
    }
    if (res->rows) {
        for (int r = 0; r < res->row_count; r++) {
            if (res->rows[r]) {
                for (int c = 0; c < res->col_count; c++) {
                    if (res->rows[r][c].kind == SUB_DB_STRING) {
                        free(res->rows[r][c].sv);
                    }
                }
                free(res->rows[r]);
            }
        }
        free(res->rows);
    }
    free(res);
}

/* ============================================================================
 * Built-in Crypto Primitives for PostgreSQL Auth (MD5, SHA-256, HMAC, PBKDF2, Base64)
 * ============================================================================ */

#ifndef _WIN32

/* --- SHA-256 (FIPS 180-4) --- */
static const uint32_t db_sha256_k[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

static inline uint32_t db_rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

typedef struct {
    uint32_t st[8];
    uint64_t bitlen;
    uint8_t  buf[64];
    size_t   len;
} DbSha256;

static void db_sha256_init(DbSha256 *c) {
    c->st[0] = 0x6a09e667u; c->st[1] = 0xbb67ae85u; c->st[2] = 0x3c6ef372u; c->st[3] = 0xa54ff53au;
    c->st[4] = 0x510e527fu; c->st[5] = 0x9b05688cu; c->st[6] = 0x1f83d9abu; c->st[7] = 0x5be0cd19u;
    c->bitlen = 0; c->len = 0;
}

static void db_sha256_block(DbSha256 *c, const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)b[i*4] << 24) | ((uint32_t)b[i*4+1] << 16) |
               ((uint32_t)b[i*4+2] << 8) | (uint32_t)b[i*4+3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = db_rotr32(w[i-15], 7) ^ db_rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = db_rotr32(w[i-2], 17) ^ db_rotr32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=c->st[0], b0=c->st[1], c0=c->st[2], d=c->st[3];
    uint32_t e=c->st[4], f=c->st[5], g=c->st[6], h=c->st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = db_rotr32(e, 6) ^ db_rotr32(e, 11) ^ db_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + db_sha256_k[i] + w[i];
        uint32_t S0 = db_rotr32(a, 2) ^ db_rotr32(a, 13) ^ db_rotr32(a, 22);
        uint32_t maj = (a & b0) ^ (a & c0) ^ (b0 & c0);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c0; c0 = b0; b0 = a; a = t1 + t2;
    }
    c->st[0] += a; c->st[1] += b0; c->st[2] += c0; c->st[3] += d;
    c->st[4] += e; c->st[5] += f;  c->st[6] += g;  c->st[7] += h;
}

static void db_sha256_update(DbSha256 *c, const uint8_t *data, size_t n) {
    for (size_t i = 0; i < n; i++) {
        c->buf[c->len++] = data[i];
        if (c->len == 64) {
            db_sha256_block(c, c->buf);
            c->bitlen += 512;
            c->len = 0;
        }
    }
}

static void db_sha256_final(DbSha256 *c, uint8_t out[32]) {
    uint64_t total_bits = c->bitlen + (uint64_t)c->len * 8u;
    c->buf[c->len++] = 0x80u;
    if (c->len > 56) {
        while (c->len < 64) c->buf[c->len++] = 0;
        db_sha256_block(c, c->buf);
        c->len = 0;
    }
    while (c->len < 56) c->buf[c->len++] = 0;
    for (int i = 7; i >= 0; i--) {
        c->buf[56 + (7 - i)] = (uint8_t)((total_bits >> (i * 8)) & 0xffu);
    }
    db_sha256_block(c, c->buf);
    for (int i = 0; i < 8; i++) {
        out[i*4]   = (uint8_t)((c->st[i] >> 24) & 0xffu);
        out[i*4+1] = (uint8_t)((c->st[i] >> 16) & 0xffu);
        out[i*4+2] = (uint8_t)((c->st[i] >> 8) & 0xffu);
        out[i*4+3] = (uint8_t)(c->st[i] & 0xffu);
    }
}

static void db_sha256(const uint8_t *data, size_t n, uint8_t out[32]) {
    DbSha256 c;
    db_sha256_init(&c);
    db_sha256_update(&c, data, n);
    db_sha256_final(&c, out);
}

static void db_hmac_sha256(const uint8_t *key, size_t klen,
                           const uint8_t *msg, size_t mlen,
                           uint8_t out[32]) {
    uint8_t kbuf[64];
    memset(kbuf, 0, sizeof(kbuf));
    if (klen > 64) {
        db_sha256(key, klen, kbuf);
    } else if (klen > 0) {
        memcpy(kbuf, key, klen);
    }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; i++) {
        ipad[i] = (uint8_t)(kbuf[i] ^ 0x36u);
        opad[i] = (uint8_t)(kbuf[i] ^ 0x5cu);
    }
    uint8_t inner[32];
    DbSha256 c;
    db_sha256_init(&c);
    db_sha256_update(&c, ipad, 64);
    db_sha256_update(&c, msg, mlen);
    db_sha256_final(&c, inner);

    db_sha256_init(&c);
    db_sha256_update(&c, opad, 64);
    db_sha256_update(&c, inner, 32);
    db_sha256_final(&c, out);
}

static void db_pbkdf2_sha256(const uint8_t *pass, size_t plen,
                             const uint8_t *salt, size_t slen,
                             int iterations, uint8_t out[32]) {
    uint8_t *sb = (uint8_t *)malloc(slen + 4);
    if (!sb) return;
    if (slen > 0) memcpy(sb, salt, slen);
    sb[slen] = 0; sb[slen + 1] = 0; sb[slen + 2] = 0; sb[slen + 3] = 1;
    uint8_t u[32], t[32];
    db_hmac_sha256(pass, plen, sb, slen + 4, u);
    free(sb);
    memcpy(t, u, 32);
    for (int i = 1; i < iterations; i++) {
        db_hmac_sha256(pass, plen, u, 32, u);
        for (int j = 0; j < 32; j++) t[j] ^= u[j];
    }
    memcpy(out, t, 32);
}

/* --- MD5 (RFC 1321, solely for legacy PostgreSQL MD5Password auth) --- */
static const uint32_t db_md5_k[64] = {
    0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
    0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
    0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
    0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
    0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
    0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
    0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
    0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
};
static const uint8_t db_md5_s[64] = {
    7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
    5, 9,14,20,5, 9,14,20,5, 9,14,20,5, 9,14,20,
    4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
    6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
};

static inline uint32_t db_rotl32(uint32_t x, unsigned n) { return (x << n) | (x >> (32 - n)); }

static void db_md5_hex(const uint8_t *msg, size_t len, char out_hex[33]) {
    size_t padded = ((len + 8) / 64 + 1) * 64;
    uint8_t *buf = (uint8_t *)calloc(1, padded);
    if (!buf) { out_hex[0] = '\0'; return; }
    if (len > 0) memcpy(buf, msg, len);
    buf[len] = 0x80u;
    uint64_t bits = (uint64_t)len * 8u;
    for (int i = 0; i < 8; i++) buf[padded - 8 + i] = (uint8_t)((bits >> (i * 8)) & 0xffu);

    uint32_t a0 = 0x67452301u, b0 = 0xefcdab89u, c0 = 0x98badcfeu, d0 = 0x10325476u;
    for (size_t off = 0; off < padded; off += 64) {
        uint32_t M[16];
        for (int i = 0; i < 16; i++) {
            M[i] = (uint32_t)buf[off + i*4] |
                   ((uint32_t)buf[off + i*4 + 1] << 8) |
                   ((uint32_t)buf[off + i*4 + 2] << 16) |
                   ((uint32_t)buf[off + i*4 + 3] << 24);
        }
        uint32_t A = a0, B = b0, C = c0, D = d0;
        for (int i = 0; i < 64; i++) {
            uint32_t F, g;
            if (i < 16)      { F = (B & C) | ((~B) & D); g = (uint32_t)i; }
            else if (i < 32) { F = (D & B) | ((~D) & C); g = (uint32_t)((5*i + 1) & 15); }
            else if (i < 48) { F = B ^ C ^ D;            g = (uint32_t)((3*i + 5) & 15); }
            else             { F = C ^ (B | (~D));       g = (uint32_t)((7*i) & 15); }
            uint32_t tmp = D;
            D = C; C = B;
            B = B + db_rotl32(A + F + db_md5_k[i] + M[g], db_md5_s[i]);
            A = tmp;
        }
        a0 += A; b0 += B; c0 += C; d0 += D;
    }
    free(buf);
    uint8_t d[16];
    uint32_t st[4] = { a0, b0, c0, d0 };
    for (int i = 0; i < 4; i++) {
        d[i*4]   = (uint8_t)(st[i] & 0xffu);
        d[i*4+1] = (uint8_t)((st[i] >> 8) & 0xffu);
        d[i*4+2] = (uint8_t)((st[i] >> 16) & 0xffu);
        d[i*4+3] = (uint8_t)((st[i] >> 24) & 0xffu);
    }
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out_hex[i*2]   = hex[(d[i] >> 4) & 0xf];
        out_hex[i*2+1] = hex[d[i] & 0xf];
    }
    out_hex[32] = '\0';
}

/* --- Base64 --- */
static const char db_b64_tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t db_b64_encode(const uint8_t *src, size_t len, char *dst, size_t dst_cap) {
    size_t out = 0;
    for (size_t i = 0; i < len; i += 3) {
        if (out + 5 > dst_cap) break;
        uint32_t v = ((uint32_t)src[i]) << 16;
        if (i + 1 < len) v |= ((uint32_t)src[i + 1]) << 8;
        if (i + 2 < len) v |= (uint32_t)src[i + 2];
        dst[out++] = db_b64_tab[(v >> 18) & 0x3f];
        dst[out++] = db_b64_tab[(v >> 12) & 0x3f];
        dst[out++] = (i + 1 < len) ? db_b64_tab[(v >> 6) & 0x3f] : '=';
        dst[out++] = (i + 2 < len) ? db_b64_tab[v & 0x3f] : '=';
    }
    if (out < dst_cap) dst[out] = '\0';
    return out;
}

static int db_b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int db_b64_decode(const char *src, size_t len, uint8_t *dst, size_t dst_cap, size_t *out_len) {
    size_t out = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '=' || c == ' ' || c == '\r' || c == '\n') continue;
        int v = db_b64_val(c);
        if (v < 0) return -1;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out >= dst_cap) return -1;
            dst[out++] = (uint8_t)((acc >> bits) & 0xffu);
        }
    }
    if (out_len) *out_len = out;
    return 0;
}

static void db_random_bytes(uint8_t *out, size_t n) {
#ifndef _WIN32
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < n) {
            ssize_t r = read(fd, out + got, n - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
        if (got == n) return;
    }
#endif
    uint64_t seed = (uint64_t)time(NULL) ^ ((uint64_t)(uintptr_t)out << 17);
#ifndef _WIN32
    seed ^= ((uint64_t)getpid() << 32);
#endif
    for (size_t i = 0; i < n; i++) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        out[i] = (uint8_t)(seed & 0xffu);
    }
}

#endif /* !_WIN32 */

/* ============================================================================
 * Handle Table (Unified SQLite3 + PostgreSQL)
 * ============================================================================ */

typedef enum {
    DB_SLOT_FREE     = 0,
    DB_SLOT_SQLITE   = 1,
    DB_SLOT_POSTGRES = 2
} DbSlotKind;

typedef struct {
    DbSlotKind kind;
    /* SQLite */
    void *sqlite_db;
    /* PostgreSQL */
    int   pg_fd;
    int   pg_tls;     /* >= 1 if TLS wrapped via sub_tls_wrap_client_fd, else 0 */
    int   pg_in_tx;
} DbSlot;

static DbSlot g_db_slots[SUB_DB_MAX_HANDLES];

static int db_alloc_slot(void) {
    for (int i = 1; i < SUB_DB_MAX_HANDLES; i++) {
        if (g_db_slots[i].kind == DB_SLOT_FREE) {
            memset(&g_db_slots[i], 0, sizeof(DbSlot));
            g_db_slots[i].pg_fd = -1;
            return i;
        }
    }
    db_set_err("db: too many open database connections");
    return -1;
}

static DbSlot *db_get_slot(int handle) {
    if (handle < 1 || handle >= SUB_DB_MAX_HANDLES) return NULL;
    if (g_db_slots[handle].kind == DB_SLOT_FREE) return NULL;
    return &g_db_slots[handle];
}

/* ============================================================================
 * Dynamic SQLite3 Loader & Driver
 * ============================================================================ */

#define SUB_SQLITE_OK                0
#define SUB_SQLITE_ROW               100
#define SUB_SQLITE_DONE              101
#define SUB_SQLITE_INTEGER           1
#define SUB_SQLITE_FLOAT             2
#define SUB_SQLITE_TEXT              3
#define SUB_SQLITE_BLOB              4
#define SUB_SQLITE_NULL              5
#define SUB_SQLITE_OPEN_READWRITE    0x00000002
#define SUB_SQLITE_OPEN_CREATE       0x00000004
#define SUB_SQLITE_TRANSIENT         ((void (*)(void *))-1)

typedef struct {
    int   tried;
    int   loaded;
    void *handle;
    int (*open_v2)(const char *filename, void **ppDb, int flags, const char *zVfs);
    int (*close_v2)(void *db);
    int (*close_v1)(void *db);
    int (*prepare_v2)(void *db, const char *zSql, int nByte, void **ppStmt, const char **pzTail);
    int (*step)(void *stmt);
    int (*finalize)(void *stmt);
    const char *(*errmsg)(void *db);
    int (*changes)(void *db);
    long long (*last_insert_rowid)(void *db);
    int (*busy_timeout)(void *db, int ms);
    const char *(*libversion)(void);
    int (*bind_null)(void *stmt, int idx);
    int (*bind_int64)(void *stmt, int idx, long long val);
    int (*bind_double)(void *stmt, int idx, double val);
    int (*bind_text)(void *stmt, int idx, const char *val, int n, void (*destructor)(void *));
    int (*column_count)(void *stmt);
    const char *(*column_name)(void *stmt, int iCol);
    int (*column_type)(void *stmt, int iCol);
    long long (*column_int64)(void *stmt, int iCol);
    double (*column_double)(void *stmt, int iCol);
    const unsigned char *(*column_text)(void *stmt, int iCol);
    int (*column_bytes)(void *stmt, int iCol);
} SqliteApi;

static SqliteApi g_sqlite;

static void *db_dl_sym(void *h, const char *name) {
#ifdef _WIN32
    return (void *)(uintptr_t)GetProcAddress((HMODULE)h, name);
#else
    return dlsym(h, name);
#endif
}

static int sqlite_load_api(void) {
    if (g_sqlite.loaded) return 1;
    if (g_sqlite.tried) return 0;
    g_sqlite.tried = 1;

    static const char *const libs[] = {
#ifdef _WIN32
        "sqlite3.dll",
        "libsqlite3-0.dll",
#elif defined(__APPLE__)
        "libsqlite3.dylib",
        "/usr/lib/libsqlite3.dylib",
        "/opt/homebrew/opt/sqlite/lib/libsqlite3.dylib",
        "/usr/local/opt/sqlite/lib/libsqlite3.dylib",
#else
        "libsqlite3.so.0",
        "libsqlite3.so",
        "/usr/local/lib/libsqlite3.so.0",
        "/usr/local/lib/libsqlite3.so",
        "/usr/pkg/lib/libsqlite3.so",
#endif
        NULL
    };

    void *h = NULL;
    for (int i = 0; libs[i]; i++) {
#ifdef _WIN32
        h = (void *)LoadLibraryA(libs[i]);
#else
        h = dlopen(libs[i], RTLD_NOW | RTLD_LOCAL);
#endif
        if (h) break;
    }
    if (!h) {
        db_set_err("sqlite: libsqlite3 shared library not found on system");
        return 0;
    }

#define LOAD_SQLITE_SYM(field, sym) \
    do { void *_db_p = db_dl_sym(h, sym); memcpy(&g_sqlite.field, &_db_p, sizeof(_db_p)); } while (0)

    LOAD_SQLITE_SYM(open_v2,           "sqlite3_open_v2");
    LOAD_SQLITE_SYM(close_v2,          "sqlite3_close_v2");
    LOAD_SQLITE_SYM(close_v1,          "sqlite3_close");
    LOAD_SQLITE_SYM(prepare_v2,        "sqlite3_prepare_v2");
    LOAD_SQLITE_SYM(step,              "sqlite3_step");
    LOAD_SQLITE_SYM(finalize,          "sqlite3_finalize");
    LOAD_SQLITE_SYM(errmsg,            "sqlite3_errmsg");
    LOAD_SQLITE_SYM(changes,           "sqlite3_changes");
    LOAD_SQLITE_SYM(last_insert_rowid, "sqlite3_last_insert_rowid");
    LOAD_SQLITE_SYM(busy_timeout,      "sqlite3_busy_timeout");
    LOAD_SQLITE_SYM(libversion,        "sqlite3_libversion");
    LOAD_SQLITE_SYM(bind_null,         "sqlite3_bind_null");
    LOAD_SQLITE_SYM(bind_int64,        "sqlite3_bind_int64");
    LOAD_SQLITE_SYM(bind_double,       "sqlite3_bind_double");
    LOAD_SQLITE_SYM(bind_text,         "sqlite3_bind_text");
    LOAD_SQLITE_SYM(column_count,      "sqlite3_column_count");
    LOAD_SQLITE_SYM(column_name,       "sqlite3_column_name");
    LOAD_SQLITE_SYM(column_type,       "sqlite3_column_type");
    LOAD_SQLITE_SYM(column_int64,      "sqlite3_column_int64");
    LOAD_SQLITE_SYM(column_double,     "sqlite3_column_double");
    LOAD_SQLITE_SYM(column_text,       "sqlite3_column_text");
    LOAD_SQLITE_SYM(column_bytes,      "sqlite3_column_bytes");
#undef LOAD_SQLITE_SYM

    if (!g_sqlite.open_v2 || (!g_sqlite.close_v2 && !g_sqlite.close_v1) ||
        !g_sqlite.prepare_v2 || !g_sqlite.step || !g_sqlite.finalize ||
        !g_sqlite.errmsg || !g_sqlite.bind_null || !g_sqlite.bind_int64 ||
        !g_sqlite.bind_double || !g_sqlite.bind_text || !g_sqlite.column_count ||
        !g_sqlite.column_name || !g_sqlite.column_type || !g_sqlite.column_int64 ||
        !g_sqlite.column_double || !g_sqlite.column_text || !g_sqlite.column_bytes) {
        db_set_err("sqlite: loaded libsqlite3 is missing required symbols");
        return 0;
    }

    g_sqlite.handle = h;
    g_sqlite.loaded = 1;
    return 1;
}

int sub_db_sqlite_available(void) {
    return sqlite_load_api();
}

const char *sub_db_sqlite_version(void) {
    if (!sqlite_load_api() || !g_sqlite.libversion) return "";
    const char *v = g_sqlite.libversion();
    return v ? v : "";
}

static int sqlite_bind_params(void *stmt, const SubDbVal *params, int param_count, void *db) {
    for (int i = 0; i < param_count; i++) {
        int rc = SUB_SQLITE_OK;
        int idx = i + 1;
        switch (params[i].kind) {
            case SUB_DB_NULL:
                rc = g_sqlite.bind_null(stmt, idx);
                break;
            case SUB_DB_INT:
                rc = g_sqlite.bind_int64(stmt, idx, params[i].iv);
                break;
            case SUB_DB_FLOAT:
                rc = g_sqlite.bind_double(stmt, idx, params[i].fv);
                break;
            case SUB_DB_BOOL:
                rc = g_sqlite.bind_int64(stmt, idx, params[i].bv ? 1 : 0);
                break;
            case SUB_DB_STRING: {
                const char *s = params[i].sv ? params[i].sv : "";
                rc = g_sqlite.bind_text(stmt, idx, s, (int)strlen(s), SUB_SQLITE_TRANSIENT);
                break;
            }
        }
        if (rc != SUB_SQLITE_OK) {
            db_set_errf("sqlite bind param %d failed: %s", idx, g_sqlite.errmsg(db));
            return -1;
        }
    }
    return 0;
}

int sub_db_sqlite_open(const char *path) {
    if (!sqlite_load_api()) return -1;
    if (!path || !*path) path = ":memory:";

    int slot = db_alloc_slot();
    if (slot < 0) return -1;

    void *db = NULL;
    int rc = g_sqlite.open_v2(path, &db, SUB_SQLITE_OPEN_READWRITE | SUB_SQLITE_OPEN_CREATE, NULL);
    if (rc != SUB_SQLITE_OK || !db) {
        if (db) {
            db_set_errf("sqlite_open failed: %s", g_sqlite.errmsg(db));
            if (g_sqlite.close_v2) g_sqlite.close_v2(db); else g_sqlite.close_v1(db);
        } else {
            db_set_err("sqlite_open: out of memory");
        }
        return -1;
    }

    if (g_sqlite.busy_timeout) g_sqlite.busy_timeout(db, 5000);

    /* Enable foreign key enforcement by default */
    void *stmt = NULL;
    if (g_sqlite.prepare_v2(db, "PRAGMA foreign_keys = ON;", -1, &stmt, NULL) == SUB_SQLITE_OK && stmt) {
        g_sqlite.step(stmt);
        g_sqlite.finalize(stmt);
    }

    g_db_slots[slot].kind = DB_SLOT_SQLITE;
    g_db_slots[slot].sqlite_db = db;
    db_set_err("");
    return slot;
}

static int sqlite_exec_impl(void *db, const char *sql,
                            const SubDbVal *params, int param_count,
                            SubDbExecInfo *out_info) {
    if (!sql) sql = "";
    const char *cur = sql;
    long long total_changes = 0;
    long long last_id = 0;

    while (*cur) {
        while (*cur && isspace((unsigned char)*cur)) cur++;
        if (!*cur) break;

        void *stmt = NULL;
        const char *tail = NULL;
        int rc = g_sqlite.prepare_v2(db, cur, -1, &stmt, &tail);
        if (rc != SUB_SQLITE_OK) {
            db_set_errf("sqlite error: %s", g_sqlite.errmsg(db));
            if (out_info) {
                out_info->ok = 0;
                snprintf(out_info->error, sizeof(out_info->error), "%s", g_db_err);
            }
            return -1;
        }
        if (!stmt) {
            if (!tail || tail == cur) break;
            cur = tail;
            continue;
        }
        if (param_count > 0) {
            if (sqlite_bind_params(stmt, params, param_count, db) != 0) {
                g_sqlite.finalize(stmt);
                if (out_info) {
                    out_info->ok = 0;
                    snprintf(out_info->error, sizeof(out_info->error), "%s", g_db_err);
                }
                return -1;
            }
        }
        do {
            rc = g_sqlite.step(stmt);
        } while (rc == SUB_SQLITE_ROW);

        if (rc != SUB_SQLITE_DONE) {
            db_set_errf("sqlite error: %s", g_sqlite.errmsg(db));
            g_sqlite.finalize(stmt);
            if (out_info) {
                out_info->ok = 0;
                snprintf(out_info->error, sizeof(out_info->error), "%s", g_db_err);
            }
            return -1;
        }
        g_sqlite.finalize(stmt);

        if (g_sqlite.changes) total_changes += g_sqlite.changes(db);
        if (g_sqlite.last_insert_rowid) last_id = g_sqlite.last_insert_rowid(db);

        /* Parameterized queries bind to a single statement */
        if (param_count > 0) break;
        if (!tail || tail == cur) break;
        cur = tail;
    }

    db_set_err("");
    if (out_info) {
        out_info->ok = 1;
        out_info->rows_affected = total_changes;
        out_info->last_insert_id = last_id;
        out_info->error[0] = '\0';
    }
    return 0;
}

static SubDbResult *sqlite_query_impl(void *db, const char *sql,
                                      const SubDbVal *params, int param_count) {
    if (!sql) sql = "";
    void *stmt = NULL;
    int rc = g_sqlite.prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc != SUB_SQLITE_OK || !stmt) {
        db_set_errf("sqlite error: %s", g_sqlite.errmsg(db));
        return NULL;
    }
    if (param_count > 0 && sqlite_bind_params(stmt, params, param_count, db) != 0) {
        g_sqlite.finalize(stmt);
        return NULL;
    }

    int ncols = g_sqlite.column_count(stmt);
    if (ncols < 0) ncols = 0;
    SubDbResult *res = db_res_new(ncols);
    if (!res) {
        g_sqlite.finalize(stmt);
        db_set_err("sqlite: out of memory");
        return NULL;
    }
    for (int c = 0; c < ncols; c++) {
        const char *cn = g_sqlite.column_name(stmt, c);
        res->col_names[c] = db_strdup(cn ? cn : "");
    }

    while ((rc = g_sqlite.step(stmt)) == SUB_SQLITE_ROW) {
        SubDbVal *row = db_res_add_row(res);
        if (!row) {
            g_sqlite.finalize(stmt);
            sub_db_result_free(res);
            db_set_err("sqlite: out of memory");
            return NULL;
        }
        for (int c = 0; c < ncols; c++) {
            int t = g_sqlite.column_type(stmt, c);
            if (t == SUB_SQLITE_NULL) {
                row[c].kind = SUB_DB_NULL;
            } else if (t == SUB_SQLITE_INTEGER) {
                row[c].kind = SUB_DB_INT;
                row[c].iv = g_sqlite.column_int64(stmt, c);
            } else if (t == SUB_SQLITE_FLOAT) {
                row[c].kind = SUB_DB_FLOAT;
                row[c].fv = g_sqlite.column_double(stmt, c);
            } else {
                const unsigned char *txt = g_sqlite.column_text(stmt, c);
                int nbytes = g_sqlite.column_bytes(stmt, c);
                row[c].kind = SUB_DB_STRING;
                row[c].sv = db_strndup(txt ? (const char *)txt : "",
                                       nbytes > 0 ? (size_t)nbytes : 0);
            }
        }
    }

    if (rc != SUB_SQLITE_DONE) {
        db_set_errf("sqlite error: %s", g_sqlite.errmsg(db));
        g_sqlite.finalize(stmt);
        sub_db_result_free(res);
        return NULL;
    }

    g_sqlite.finalize(stmt);
    db_set_err("");
    return res;
}

/* ============================================================================
 * Native PostgreSQL Wire Protocol v3.0 Client (POSIX + TLS via sub_tls)
 * ============================================================================ */

#ifndef _WIN32

typedef enum {
    PG_SSL_DISABLE     = 0,
    PG_SSL_PREFER      = 1,
    PG_SSL_REQUIRE     = 2,
    PG_SSL_VERIFY_CA   = 3,
    PG_SSL_VERIFY_FULL = 4
} PgSslMode;

typedef struct {
    char      host[256];
    int       port;
    char      user[128];
    char      password[256];
    char      dbname[128];
    PgSslMode sslmode;
    char      sslrootcert[512];
    int       timeout_ms;
} PgConnParams;

static void pg_pct_decode(const char *src, size_t len, char *dst, size_t dst_cap) {
    size_t w = 0;
    for (size_t i = 0; i < len && w + 1 < dst_cap; i++) {
        if (src[i] == '%' && i + 2 < len &&
            isxdigit((unsigned char)src[i+1]) && isxdigit((unsigned char)src[i+2])) {
            int hi = isdigit((unsigned char)src[i+1]) ? (src[i+1] - '0') : (tolower((unsigned char)src[i+1]) - 'a' + 10);
            int lo = isdigit((unsigned char)src[i+2]) ? (src[i+2] - '0') : (tolower((unsigned char)src[i+2]) - 'a' + 10);
            dst[w++] = (char)((hi << 4) | lo);
            i += 2;
        } else {
            dst[w++] = src[i];
        }
    }
    dst[w] = '\0';
}

static PgSslMode pg_parse_sslmode(const char *val) {
    if (!val || !*val) return PG_SSL_PREFER;
    if (strcmp(val, "disable") == 0) return PG_SSL_DISABLE;
    if (strcmp(val, "allow") == 0 || strcmp(val, "prefer") == 0) return PG_SSL_PREFER;
    if (strcmp(val, "require") == 0) return PG_SSL_REQUIRE;
    if (strcmp(val, "verify-ca") == 0) return PG_SSL_VERIFY_CA;
    if (strcmp(val, "verify-full") == 0) return PG_SSL_VERIFY_FULL;
    return PG_SSL_PREFER;
}

static int pg_parse_conninfo(const char *conn_str, PgConnParams *p) {
    memset(p, 0, sizeof(*p));
    snprintf(p->host, sizeof(p->host), "127.0.0.1");
    p->port = 5432;
    snprintf(p->user, sizeof(p->user), "postgres");
    p->sslmode = PG_SSL_PREFER;
    p->timeout_ms = SUB_DB_PG_DEFAULT_TMO;

    if (!conn_str || !*conn_str) {
        snprintf(p->dbname, sizeof(p->dbname), "%s", p->user);
        return 0;
    }

    if (strncmp(conn_str, "postgres://", 11) == 0 ||
        strncmp(conn_str, "postgresql://", 13) == 0) {
        const char *rest = (conn_str[8] == ':') ? (conn_str + 11) : (conn_str + 13);
        const char *qm = strchr(rest, '?');
        const char *authority_end = qm ? qm : (rest + strlen(rest));
        const char *slash = memchr(rest, '/', (size_t)(authority_end - rest));
        const char *hostport_end = slash ? slash : authority_end;

        /* Check for user[:pass]@ before hostport_end */
        const char *at = NULL;
        for (const char *q = rest; q < hostport_end; q++) {
            if (*q == '@') at = q; /* last '@' before '/' handles '@' in passwords */
        }
        const char *host_start = rest;
        if (at) {
            const char *colon = memchr(rest, ':', (size_t)(at - rest));
            if (colon) {
                pg_pct_decode(rest, (size_t)(colon - rest), p->user, sizeof(p->user));
                pg_pct_decode(colon + 1, (size_t)(at - (colon + 1)), p->password, sizeof(p->password));
            } else {
                pg_pct_decode(rest, (size_t)(at - rest), p->user, sizeof(p->user));
            }
            host_start = at + 1;
        }

        /* Parse host[:port] */
        if (host_start < hostport_end) {
            if (*host_start == '[') {
                const char *rb = memchr(host_start + 1, ']', (size_t)(hostport_end - host_start - 1));
                if (rb) {
                    pg_pct_decode(host_start + 1, (size_t)(rb - (host_start + 1)), p->host, sizeof(p->host));
                    if (rb + 1 < hostport_end && rb[1] == ':') {
                        p->port = atoi(rb + 2);
                    }
                }
            } else {
                const char *colon = memchr(host_start, ':', (size_t)(hostport_end - host_start));
                if (colon) {
                    if (colon > host_start)
                        pg_pct_decode(host_start, (size_t)(colon - host_start), p->host, sizeof(p->host));
                    p->port = atoi(colon + 1);
                } else {
                    pg_pct_decode(host_start, (size_t)(hostport_end - host_start), p->host, sizeof(p->host));
                }
            }
        }

        if (slash && slash + 1 < authority_end) {
            pg_pct_decode(slash + 1, (size_t)(authority_end - (slash + 1)), p->dbname, sizeof(p->dbname));
        }

        /* Query parameters */
        if (qm) {
            const char *cur = qm + 1;
            while (*cur) {
                const char *amp = strchr(cur, '&');
                size_t seg_len = amp ? (size_t)(amp - cur) : strlen(cur);
                const char *eq = memchr(cur, '=', seg_len);
                if (eq) {
                    char k[64], v[512];
                    pg_pct_decode(cur, (size_t)(eq - cur), k, sizeof(k));
                    pg_pct_decode(eq + 1, seg_len - (size_t)(eq - cur) - 1, v, sizeof(v));
                    if (strcmp(k, "sslmode") == 0) p->sslmode = pg_parse_sslmode(v);
                    else if (strcmp(k, "sslrootcert") == 0 || strcmp(k, "ca_path") == 0)
                        db_copy_str(p->sslrootcert, sizeof(p->sslrootcert), v);
                    else if (strcmp(k, "connect_timeout") == 0) {
                        int s = atoi(v);
                        if (s > 0 && s <= 300) p->timeout_ms = s * 1000;
                    } else if (strcmp(k, "user") == 0) db_copy_str(p->user, sizeof(p->user), v);
                    else if (strcmp(k, "password") == 0) db_copy_str(p->password, sizeof(p->password), v);
                    else if (strcmp(k, "dbname") == 0) db_copy_str(p->dbname, sizeof(p->dbname), v);
                }
                if (!amp) break;
                cur = amp + 1;
            }
        }
    } else {
        /* libpq key=value syntax */
        const char *cur = conn_str;
        while (*cur) {
            while (*cur && isspace((unsigned char)*cur)) cur++;
            if (!*cur) break;
            const char *kstart = cur;
            while (*cur && *cur != '=' && !isspace((unsigned char)*cur)) cur++;
            size_t klen = (size_t)(cur - kstart);
            while (*cur && isspace((unsigned char)*cur)) cur++;
            if (*cur != '=') break;
            cur++;
            while (*cur && isspace((unsigned char)*cur)) cur++;
            char k[64], v[512];
            if (klen >= sizeof(k)) klen = sizeof(k) - 1;
            memcpy(k, kstart, klen); k[klen] = '\0';
            size_t vi = 0;
            if (*cur == '\'') {
                cur++;
                while (*cur && *cur != '\'') {
                    if (*cur == '\\' && cur[1]) cur++;
                    if (vi + 1 < sizeof(v)) v[vi++] = *cur;
                    cur++;
                }
                if (*cur == '\'') cur++;
            } else {
                while (*cur && !isspace((unsigned char)*cur)) {
                    if (vi + 1 < sizeof(v)) v[vi++] = *cur;
                    cur++;
                }
            }
            v[vi] = '\0';
            if (strcmp(k, "host") == 0 || strcmp(k, "hostaddr") == 0) db_copy_str(p->host, sizeof(p->host), v);
            else if (strcmp(k, "port") == 0) p->port = atoi(v);
            else if (strcmp(k, "user") == 0) db_copy_str(p->user, sizeof(p->user), v);
            else if (strcmp(k, "password") == 0) db_copy_str(p->password, sizeof(p->password), v);
            else if (strcmp(k, "dbname") == 0) db_copy_str(p->dbname, sizeof(p->dbname), v);
            else if (strcmp(k, "sslmode") == 0) p->sslmode = pg_parse_sslmode(v);
            else if (strcmp(k, "sslrootcert") == 0 || strcmp(k, "ca_path") == 0)
                db_copy_str(p->sslrootcert, sizeof(p->sslrootcert), v);
            else if (strcmp(k, "connect_timeout") == 0) {
                int s = atoi(v);
                if (s > 0 && s <= 300) p->timeout_ms = s * 1000;
            }
        }
    }

    if (!p->dbname[0]) snprintf(p->dbname, sizeof(p->dbname), "%s", p->user);
    if (p->port <= 0 || p->port > 65535) {
        db_set_err("pg_connect: invalid port (must be 1..65535)");
        return -1;
    }
    return 0;
}

static int pg_write_all(DbSlot *s, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    if (s->pg_tls > 0) {
        long long w = sub_tls_write(s->pg_tls, (const char *)p, len);
        return (w == (long long)len) ? 0 : -1;
    }
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(s->pg_fd, p + sent, len - sent, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static int pg_read_exact(DbSlot *s, void *dst, size_t len) {
    uint8_t *p = (uint8_t *)dst;
    size_t got = 0;
    while (got < len) {
        long long n;
        if (s->pg_tls > 0) {
            n = sub_tls_read(s->pg_tls, (char *)(p + got), len - got);
        } else {
            ssize_t r;
            do { r = recv(s->pg_fd, p + got, len - got, 0); } while (r < 0 && errno == EINTR);
            n = (long long)r;
        }
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static inline void pg_put_u32(uint8_t *b, uint32_t v) {
    b[0] = (uint8_t)((v >> 24) & 0xffu);
    b[1] = (uint8_t)((v >> 16) & 0xffu);
    b[2] = (uint8_t)((v >> 8) & 0xffu);
    b[3] = (uint8_t)(v & 0xffu);
}

static inline void pg_put_u16(uint8_t *b, uint16_t v) {
    b[0] = (uint8_t)((v >> 8) & 0xffu);
    b[1] = (uint8_t)(v & 0xffu);
}

static inline uint32_t pg_get_u32(const uint8_t *b) {
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8)  | (uint32_t)b[3];
}

static inline int32_t pg_get_i32(const uint8_t *b) {
    return (int32_t)pg_get_u32(b);
}

static inline uint16_t pg_get_u16(const uint8_t *b) {
    return (uint16_t)(((uint16_t)b[0] << 8) | (uint16_t)b[1]);
}

/* Dynamic byte buffer for building PG wire packets */
typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} PgBuf;

static int pgbuf_reserve(PgBuf *b, size_t extra) {
    if (b->len + extra <= b->cap) return 0;
    size_t ncap = b->cap ? b->cap * 2 : 256;
    while (ncap < b->len + extra) ncap *= 2;
    uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
    if (!nd) return -1;
    b->data = nd;
    b->cap = ncap;
    return 0;
}

static int pgbuf_u8(PgBuf *b, uint8_t v) {
    if (pgbuf_reserve(b, 1) != 0) return -1;
    b->data[b->len++] = v;
    return 0;
}

static int pgbuf_u16(PgBuf *b, uint16_t v) {
    if (pgbuf_reserve(b, 2) != 0) return -1;
    pg_put_u16(b->data + b->len, v);
    b->len += 2;
    return 0;
}

static int pgbuf_u32(PgBuf *b, uint32_t v) {
    if (pgbuf_reserve(b, 4) != 0) return -1;
    pg_put_u32(b->data + b->len, v);
    b->len += 4;
    return 0;
}

static int pgbuf_bytes(PgBuf *b, const void *src, size_t n) {
    if (n == 0) return 0;
    if (pgbuf_reserve(b, n) != 0) return -1;
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return 0;
}

static int pgbuf_cstr(PgBuf *b, const char *s) {
    if (!s) s = "";
    return pgbuf_bytes(b, s, strlen(s) + 1);
}

static int pg_read_msg(DbSlot *s, char *out_type, uint8_t **out_body, size_t *out_len) {
    uint8_t hdr[5];
    if (pg_read_exact(s, hdr, 5) != 0) {
        db_set_err("pg: connection closed or read timeout");
        return -1;
    }
    *out_type = (char)hdr[0];
    uint32_t mlen = pg_get_u32(hdr + 1);
    if (mlen < 4 || mlen > SUB_DB_PG_MAX_MSG_LEN) {
        db_set_errf("pg: invalid message length %u", mlen);
        return -1;
    }
    size_t blen = (size_t)(mlen - 4);
    uint8_t *body = (uint8_t *)malloc(blen + 1);
    if (!body) {
        db_set_err("pg: out of memory reading response");
        return -1;
    }
    if (blen > 0 && pg_read_exact(s, body, blen) != 0) {
        free(body);
        db_set_err("pg: truncated message payload");
        return -1;
    }
    body[blen] = '\0';
    *out_body = body;
    *out_len = blen;
    return 0;
}

static void pg_parse_error_response(const uint8_t *body, size_t len, char *out, size_t out_cap) {
    const char *msg = NULL, *code = NULL, *detail = NULL;
    size_t pos = 0;
    while (pos < len) {
        uint8_t field = body[pos++];
        if (field == 0) break;
        const char *val = (const char *)(body + pos);
        size_t slen = strnlen(val, len - pos);
        if (field == 'M') msg = val;
        else if (field == 'C') code = val;
        else if (field == 'D') detail = val;
        pos += slen + 1;
    }
    if (code && msg && detail)
        snprintf(out, out_cap, "pg [%s]: %s (%s)", code, msg, detail);
    else if (code && msg)
        snprintf(out, out_cap, "pg [%s]: %s", code, msg);
    else if (msg)
        snprintf(out, out_cap, "pg: %s", msg);
    else
        snprintf(out, out_cap, "pg: server returned error");
}

static int pg_send_password_msg(DbSlot *s, const uint8_t *payload, size_t plen) {
    PgBuf b = {0};
    if (pgbuf_u8(&b, 'p') != 0 || pgbuf_u32(&b, (uint32_t)(plen + 4)) != 0 ||
        pgbuf_bytes(&b, payload, plen) != 0) {
        free(b.data);
        return -1;
    }
    int rc = pg_write_all(s, b.data, b.len);
    free(b.data);
    return rc;
}

/* SCRAM-SHA-256 helper: extract attr value `k=` from comma-separated list */
static int scram_get_attr(const char *msg, char key, char *out, size_t out_cap) {
    const char *p = msg;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t seglen = comma ? (size_t)(comma - p) : strlen(p);
        if (seglen >= 2 && p[0] == key && p[1] == '=') {
            size_t vlen = seglen - 2;
            if (vlen >= out_cap) vlen = out_cap - 1;
            memcpy(out, p + 2, vlen);
            out[vlen] = '\0';
            return 0;
        }
        if (!comma) break;
        p = comma + 1;
    }
    return -1;
}

int sub_db_pg_connect(const char *conn_str) {
    PgConnParams params;
    if (pg_parse_conninfo(conn_str, &params) != 0) return -1;

    signal(SIGPIPE, SIG_IGN);

    int slot = db_alloc_slot();
    if (slot < 0) return -1;

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", params.port);
    if (getaddrinfo(params.host, port_str, &hints, &res) != 0 || !res) {
        db_set_errf("pg_connect: failed to resolve host '%s'", params.host);
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *rp = res; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv;
        tv.tv_sec = params.timeout_ms / 1000;
        tv.tv_usec = (params.timeout_ms % 1000) * 1000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int ok = 0;
        for (;;) {
            if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) { ok = 1; break; }
            if (errno == EINTR) continue;
            break;
        }
        if (ok) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        db_set_errf("pg_connect: failed to connect to %s:%d", params.host, params.port);
        return -1;
    }

    DbSlot *s = &g_db_slots[slot];
    s->kind = DB_SLOT_POSTGRES;
    s->pg_fd = fd;
    s->pg_tls = 0;

    /* Optional SSLRequest + TLS upgrade */
    if (params.sslmode != PG_SSL_DISABLE) {
        uint8_t ssl_req[8] = { 0x00, 0x00, 0x00, 0x08, 0x04, 0xd2, 0x16, 0x2f };
        if (pg_write_all(s, ssl_req, 8) != 0) {
            close(fd); s->kind = DB_SLOT_FREE;
            db_set_err("pg_connect: failed to send SSLRequest");
            return -1;
        }
        uint8_t resp = 0;
        if (pg_read_exact(s, &resp, 1) != 0) {
            close(fd); s->kind = DB_SLOT_FREE;
            db_set_err("pg_connect: failed to read SSLRequest response");
            return -1;
        }
        if (resp == 'S') {
            int verify = 0;
            const char *verify_host = params.host;
            const char *ca = params.sslrootcert[0] ? params.sslrootcert : NULL;
            if (params.sslmode == PG_SSL_VERIFY_FULL) {
                verify = 1;
            } else if (params.sslmode == PG_SSL_VERIFY_CA) {
                verify = 1;
                verify_host = NULL; /* verify CA chain only, skip hostname check */
            } else if (ca) {
                verify = 1;
            }
            int tls_h = sub_tls_wrap_client_fd(fd, verify_host, verify, ca);
            if (tls_h < 1) {
                close(fd); s->kind = DB_SLOT_FREE;
                db_set_errf("pg_connect: TLS handshake failed: %s", sub_tls_last_error());
                return -1;
            }
            s->pg_tls = tls_h;
        } else if (resp == 'N') {
            if (params.sslmode >= PG_SSL_REQUIRE) {
                close(fd); s->kind = DB_SLOT_FREE;
                db_set_err("pg_connect: server rejected SSL/TLS but sslmode requires encryption");
                return -1;
            }
        } else {
            close(fd); s->kind = DB_SLOT_FREE;
            db_set_err("pg_connect: unexpected SSLRequest reply from server");
            return -1;
        }
    }

    /* Send StartupMessage (protocol v3.0 = 196608) */
    PgBuf sb = {0};
    if (pgbuf_u32(&sb, 0) != 0 || pgbuf_u32(&sb, 196608u) != 0 ||
        pgbuf_cstr(&sb, "user") != 0 || pgbuf_cstr(&sb, params.user) != 0 ||
        pgbuf_cstr(&sb, "database") != 0 || pgbuf_cstr(&sb, params.dbname) != 0 ||
        pgbuf_cstr(&sb, "client_encoding") != 0 || pgbuf_cstr(&sb, "UTF8") != 0 ||
        pgbuf_cstr(&sb, "application_name") != 0 || pgbuf_cstr(&sb, "sub") != 0 ||
        pgbuf_u8(&sb, 0) != 0) {
        free(sb.data);
        sub_db_close(slot);
        db_set_err("pg_connect: out of memory building startup message");
        return -1;
    }
    pg_put_u32(sb.data, (uint32_t)sb.len);
    if (pg_write_all(s, sb.data, sb.len) != 0) {
        free(sb.data);
        sub_db_close(slot);
        db_set_err("pg_connect: failed to send StartupMessage");
        return -1;
    }
    free(sb.data);

    /* SCRAM-SHA-256 session state */
    char    scram_cnonce[64] = "";
    char    scram_cfirst_bare[128] = "";
    uint8_t scram_expected_srv_sig[32];
    int     scram_have_expected_sig = 0;
    int     scram_verified = 0;

    /* Authentication & Startup handshake loop */
    for (;;) {
        char mtype = 0;
        uint8_t *body = NULL;
        size_t blen = 0;
        if (pg_read_msg(s, &mtype, &body, &blen) != 0) {
            sub_db_close(slot);
            return -1;
        }

        if (mtype == 'R') {
            if (blen < 4) {
                free(body); sub_db_close(slot);
                db_set_err("pg_connect: malformed Authentication message");
                return -1;
            }
            uint32_t auth_code = pg_get_u32(body);
            if (auth_code == 0) {
                /* AuthenticationOk */
                if (scram_have_expected_sig && !scram_verified) {
                    free(body); sub_db_close(slot);
                    db_set_err("pg_connect: SCRAM server did not send final signature");
                    return -1;
                }
            } else if (auth_code == 3) {
                /* CleartextPassword */
                if (pg_send_password_msg(s, (const uint8_t *)params.password, strlen(params.password) + 1) != 0) {
                    free(body); sub_db_close(slot);
                    db_set_err("pg_connect: failed to send cleartext password");
                    return -1;
                }
            } else if (auth_code == 5) {
                /* MD5Password */
                if (blen < 8) {
                    free(body); sub_db_close(slot);
                    db_set_err("pg_connect: missing MD5 salt");
                    return -1;
                }
                const uint8_t *salt = body + 4;
                size_t pu_len = strlen(params.password) + strlen(params.user);
                uint8_t *pu = (uint8_t *)malloc(pu_len + 1);
                if (!pu) { free(body); sub_db_close(slot); return -1; }
                memcpy(pu, params.password, strlen(params.password));
                memcpy(pu + strlen(params.password), params.user, strlen(params.user));
                char h1[33];
                db_md5_hex(pu, pu_len, h1);
                free(pu);

                uint8_t h1s[36];
                memcpy(h1s, h1, 32);
                memcpy(h1s + 32, salt, 4);
                char h2[33];
                db_md5_hex(h1s, 36, h2);

                char md5_resp[40];
                snprintf(md5_resp, sizeof(md5_resp), "md5%s", h2);
                if (pg_send_password_msg(s, (const uint8_t *)md5_resp, strlen(md5_resp) + 1) != 0) {
                    free(body); sub_db_close(slot);
                    db_set_err("pg_connect: failed to send MD5 password");
                    return -1;
                }
            } else if (auth_code == 10) {
                /* AuthenticationSASL: check for SCRAM-SHA-256 */
                int has_scram = 0;
                size_t off = 4;
                while (off < blen && body[off] != 0) {
                    const char *mech = (const char *)(body + off);
                    size_t mlen = strnlen(mech, blen - off);
                    if (strcmp(mech, "SCRAM-SHA-256") == 0) has_scram = 1;
                    off += mlen + 1;
                }
                if (!has_scram) {
                    free(body); sub_db_close(slot);
                    db_set_err("pg_connect: server offered no supported SASL mechanism (need SCRAM-SHA-256)");
                    return -1;
                }
                uint8_t rbytes[18];
                db_random_bytes(rbytes, sizeof(rbytes));
                db_b64_encode(rbytes, sizeof(rbytes), scram_cnonce, sizeof(scram_cnonce));
                snprintf(scram_cfirst_bare, sizeof(scram_cfirst_bare), "n=,r=%s", scram_cnonce);

                char cfirst[160];
                snprintf(cfirst, sizeof(cfirst), "n,,%s", scram_cfirst_bare);
                size_t cfirst_len = strlen(cfirst);

                PgBuf pb = {0};
                if (pgbuf_cstr(&pb, "SCRAM-SHA-256") != 0 ||
                    pgbuf_u32(&pb, (uint32_t)cfirst_len) != 0 ||
                    pgbuf_bytes(&pb, cfirst, cfirst_len) != 0) {
                    free(pb.data); free(body); sub_db_close(slot);
                    return -1;
                }
                int wrc = pg_send_password_msg(s, pb.data, pb.len);
                free(pb.data);
                if (wrc != 0) {
                    free(body); sub_db_close(slot);
                    db_set_err("pg_connect: failed to send SASLInitialResponse");
                    return -1;
                }
            } else if (auth_code == 11) {
                /* AuthenticationSASLContinue: server-first-message */
                const char *sfirst = (const char *)(body + 4);
                char snonce[192] = "", salt_b64[128] = "", iter_str[32] = "";
                if (scram_get_attr(sfirst, 'r', snonce, sizeof(snonce)) != 0 ||
                    scram_get_attr(sfirst, 's', salt_b64, sizeof(salt_b64)) != 0 ||
                    scram_get_attr(sfirst, 'i', iter_str, sizeof(iter_str)) != 0) {
                    free(body); sub_db_close(slot);
                    db_set_err("pg_connect: malformed SCRAM server-first-message");
                    return -1;
                }
                size_t cn_len = strlen(scram_cnonce);
                if (cn_len == 0 || strncmp(snonce, scram_cnonce, cn_len) != 0) {
                    free(body); sub_db_close(slot);
                    db_set_err("pg_connect: SCRAM server nonce does not match client nonce");
                    return -1;
                }
                int iter = atoi(iter_str);
                if (iter < 1 || iter > 1000000) {
                    free(body); sub_db_close(slot);
                    db_set_err("pg_connect: invalid SCRAM iteration count");
                    return -1;
                }
                uint8_t salt_raw[128];
                size_t salt_len = 0;
                if (db_b64_decode(salt_b64, strlen(salt_b64), salt_raw, sizeof(salt_raw), &salt_len) != 0) {
                    free(body); sub_db_close(slot);
                    db_set_err("pg_connect: invalid SCRAM salt encoding");
                    return -1;
                }

                uint8_t salted_pw[32], client_key[32], stored_key[32];
                uint8_t client_sig[32], client_proof[32], server_key[32];
                db_pbkdf2_sha256((const uint8_t *)params.password, strlen(params.password),
                                 salt_raw, salt_len, iter, salted_pw);
                db_hmac_sha256(salted_pw, 32, (const uint8_t *)"Client Key", 10, client_key);
                db_sha256(client_key, 32, stored_key);

                char cfinal_no_proof[256];
                snprintf(cfinal_no_proof, sizeof(cfinal_no_proof), "c=biws,r=%s", snonce);

                size_t am_cap = strlen(scram_cfirst_bare) + strlen(sfirst) + strlen(cfinal_no_proof) + 8;
                char *auth_msg = (char *)malloc(am_cap);
                if (!auth_msg) { free(body); sub_db_close(slot); return -1; }
                snprintf(auth_msg, am_cap, "%s,%s,%s", scram_cfirst_bare, sfirst, cfinal_no_proof);

                db_hmac_sha256(stored_key, 32, (const uint8_t *)auth_msg, strlen(auth_msg), client_sig);
                for (int i = 0; i < 32; i++) client_proof[i] = (uint8_t)(client_key[i] ^ client_sig[i]);

                db_hmac_sha256(salted_pw, 32, (const uint8_t *)"Server Key", 10, server_key);
                db_hmac_sha256(server_key, 32, (const uint8_t *)auth_msg, strlen(auth_msg), scram_expected_srv_sig);
                scram_have_expected_sig = 1;
                free(auth_msg);

                char proof_b64[64];
                db_b64_encode(client_proof, 32, proof_b64, sizeof(proof_b64));
                char cfinal[384];
                snprintf(cfinal, sizeof(cfinal), "%s,p=%s", cfinal_no_proof, proof_b64);

                /* Scrub sensitive intermediate material */
                memset(salted_pw, 0, sizeof(salted_pw));
                memset(client_key, 0, sizeof(client_key));
                memset(stored_key, 0, sizeof(stored_key));

                if (pg_send_password_msg(s, (const uint8_t *)cfinal, strlen(cfinal)) != 0) {
                    free(body); sub_db_close(slot);
                    db_set_err("pg_connect: failed to send SASLResponse");
                    return -1;
                }
            } else if (auth_code == 12) {
                /* AuthenticationSASLFinal: verify server signature v=... */
                const char *sfinal = (const char *)(body + 4);
                char srv_v_b64[128] = "";
                uint8_t srv_v_raw[64];
                size_t srv_v_len = 0;
                if (!scram_have_expected_sig ||
                    scram_get_attr(sfinal, 'v', srv_v_b64, sizeof(srv_v_b64)) != 0 ||
                    db_b64_decode(srv_v_b64, strlen(srv_v_b64), srv_v_raw, sizeof(srv_v_raw), &srv_v_len) != 0 ||
                    srv_v_len != 32 ||
                    !db_ct_equal(srv_v_raw, scram_expected_srv_sig, 32)) {
                    free(body); sub_db_close(slot);
                    db_set_err("pg_connect: SCRAM-SHA-256 server signature verification failed");
                    return -1;
                }
                scram_verified = 1;
            } else {
                free(body); sub_db_close(slot);
                db_set_errf("pg_connect: unsupported PostgreSQL authentication method (%u)", auth_code);
                return -1;
            }
        } else if (mtype == 'E') {
            pg_parse_error_response(body, blen, g_db_err, sizeof(g_db_err));
            free(body);
            sub_db_close(slot);
            return -1;
        } else if (mtype == 'Z') {
            /* ReadyForQuery: startup complete! */
            free(body);
            memset(params.password, 0, sizeof(params.password));
            db_set_err("");
            return slot;
        }
        /* Ignore ParameterStatus ('S'), BackendKeyData ('K'), NoticeResponse ('N') */
        free(body);
    }
}

static long long pg_parse_command_tag_rows(const char *tag) {
    if (!tag || !*tag) return 0;
    /* Command tags: "INSERT oid rows", "UPDATE rows", "DELETE rows", "SELECT rows", etc. */
    const char *last_sp = strrchr(tag, ' ');
    if (!last_sp || !last_sp[1]) return 0;
    char *endp = NULL;
    long long v = strtoll(last_sp + 1, &endp, 10);
    if (endp && *endp == '\0' && v >= 0) return v;
    return 0;
}

static int pg_run_internal(DbSlot *s, const char *sql,
                           const SubDbVal *params, int param_count,
                           int collect_rows,
                           SubDbResult **out_res,
                           SubDbExecInfo *out_info) {
    if (!sql) sql = "";

    /* Build wire message(s):
     *   - param_count == 0: Simple Query ('Q') — supports multi-statement scripts & DDL
     *   - param_count > 0:  Extended Query ('P' Parse, 'B' Bind, 'D' Describe, 'E' Execute, 'S' Sync)
     */
    PgBuf req = {0};
    if (param_count <= 0) {
        size_t slen = strlen(sql);
        if (pgbuf_u8(&req, 'Q') != 0 ||
            pgbuf_u32(&req, (uint32_t)(slen + 5)) != 0 ||
            pgbuf_bytes(&req, sql, slen + 1) != 0) {
            free(req.data);
            db_set_err("pg: out of memory building query");
            return -1;
        }
    } else {
        /* 1. Parse ('P'): unnamed statement "", query, 0 param type OIDs (server infers types) */
        size_t p_start = req.len;
        if (pgbuf_u8(&req, 'P') != 0 || pgbuf_u32(&req, 0) != 0 ||
            pgbuf_cstr(&req, "") != 0 || pgbuf_cstr(&req, sql) != 0 ||
            pgbuf_u16(&req, 0) != 0) {
            free(req.data); return -1;
        }
        pg_put_u32(req.data + p_start + 1, (uint32_t)(req.len - p_start - 1));

        /* 2. Bind ('B'): unnamed portal "", unnamed stmt "", 0 param format codes (all text),
         *    param_count values, 0 result format codes (all text) */
        size_t b_start = req.len;
        if (pgbuf_u8(&req, 'B') != 0 || pgbuf_u32(&req, 0) != 0 ||
            pgbuf_cstr(&req, "") != 0 || pgbuf_cstr(&req, "") != 0 ||
            pgbuf_u16(&req, 0) != 0 ||
            pgbuf_u16(&req, (uint16_t)param_count) != 0) {
            free(req.data); return -1;
        }
        for (int i = 0; i < param_count; i++) {
            char numbuf[64];
            const char *txt = NULL;
            size_t tlen = 0;
            switch (params[i].kind) {
                case SUB_DB_NULL:
                    if (pgbuf_u32(&req, (uint32_t)-1) != 0) { free(req.data); return -1; }
                    continue;
                case SUB_DB_INT:
                    snprintf(numbuf, sizeof(numbuf), "%lld", params[i].iv);
                    txt = numbuf; tlen = strlen(numbuf);
                    break;
                case SUB_DB_FLOAT:
                    snprintf(numbuf, sizeof(numbuf), "%.17g", params[i].fv);
                    txt = numbuf; tlen = strlen(numbuf);
                    break;
                case SUB_DB_BOOL:
                    txt = params[i].bv ? "true" : "false";
                    tlen = strlen(txt);
                    break;
                case SUB_DB_STRING:
                    txt = params[i].sv ? params[i].sv : "";
                    tlen = strlen(txt);
                    break;
            }
            if (pgbuf_u32(&req, (uint32_t)tlen) != 0 || pgbuf_bytes(&req, txt, tlen) != 0) {
                free(req.data); return -1;
            }
        }
        if (pgbuf_u16(&req, 0) != 0) { free(req.data); return -1; }
        pg_put_u32(req.data + b_start + 1, (uint32_t)(req.len - b_start - 1));

        /* 3. Describe ('D') portal "" */
        if (pgbuf_u8(&req, 'D') != 0 || pgbuf_u32(&req, 6) != 0 ||
            pgbuf_u8(&req, 'P') != 0 || pgbuf_u8(&req, 0) != 0) {
            free(req.data); return -1;
        }

        /* 4. Execute ('E') portal "", max_rows = 0 (unlimited) */
        if (pgbuf_u8(&req, 'E') != 0 || pgbuf_u32(&req, 9) != 0 ||
            pgbuf_u8(&req, 0) != 0 || pgbuf_u32(&req, 0) != 0) {
            free(req.data); return -1;
        }

        /* 5. Sync ('S') */
        if (pgbuf_u8(&req, 'S') != 0 || pgbuf_u32(&req, 4) != 0) {
            free(req.data); return -1;
        }
    }

    if (pg_write_all(s, req.data, req.len) != 0) {
        free(req.data);
        db_set_err("pg: failed to send query");
        if (out_info) { out_info->ok = 0; snprintf(out_info->error, sizeof(out_info->error), "%s", g_db_err); }
        return -1;
    }
    free(req.data);

    SubDbResult *res = NULL;
    uint32_t *col_oids = NULL;
    int col_count = 0;
    int had_error = 0;
    char err_msg[512] = "";
    long long rows_affected = 0;

    for (;;) {
        char mtype = 0;
        uint8_t *body = NULL;
        size_t blen = 0;
        if (pg_read_msg(s, &mtype, &body, &blen) != 0) {
            free(col_oids);
            sub_db_result_free(res);
            if (out_info) { out_info->ok = 0; snprintf(out_info->error, sizeof(out_info->error), "%s", g_db_err); }
            return -1;
        }

        if (mtype == 'T' && collect_rows) {
            /* RowDescription */
            if (blen >= 2) {
                uint16_t nc = pg_get_u16(body);
                if (nc <= SUB_DB_PG_MAX_COLS) {
                    sub_db_result_free(res);
                    free(col_oids);
                    col_count = (int)nc;
                    res = db_res_new(col_count);
                    col_oids = (uint32_t *)calloc((size_t)(col_count > 0 ? col_count : 1), sizeof(uint32_t));
                    size_t pos = 2;
                    for (int c = 0; c < col_count && pos < blen; c++) {
                        const char *cname = (const char *)(body + pos);
                        size_t cnlen = strnlen(cname, blen - pos);
                        if (res) res->col_names[c] = db_strndup(cname, cnlen);
                        pos += cnlen + 1;
                        if (pos + 18 <= blen) {
                            /* table_oid(4), col_attnum(2), type_oid(4), type_size(2), type_mod(4), format(2) */
                            col_oids[c] = pg_get_u32(body + pos + 6);
                            pos += 18;
                        } else {
                            pos = blen;
                        }
                    }
                }
            }
        } else if (mtype == 'D' && collect_rows && res) {
            /* DataRow */
            if (blen >= 2) {
                uint16_t nf = pg_get_u16(body);
                SubDbVal *row = db_res_add_row(res);
                if (row) {
                    size_t pos = 2;
                    for (int c = 0; c < (int)nf && c < col_count; c++) {
                        if (pos + 4 > blen) break;
                        int32_t flen = pg_get_i32(body + pos);
                        pos += 4;
                        if (flen < 0) {
                            row[c].kind = SUB_DB_NULL;
                        } else {
                            if ((size_t)flen > blen - pos) {
                                row[c].kind = SUB_DB_NULL;
                                break;
                            }
                            const char *val = (const char *)(body + pos);
                            uint32_t oid = col_oids ? col_oids[c] : 25u;
                            if (oid == 16u) { /* BOOL */
                                row[c].kind = SUB_DB_BOOL;
                                row[c].bv = (flen > 0 && (val[0] == 't' || val[0] == 'T' || val[0] == '1')) ? 1 : 0;
                            } else if (oid == 20u || oid == 21u || oid == 23u || oid == 26u) {
                                /* INT8, INT2, INT4, OID */
                                char tmp[64];
                                size_t cl = (size_t)flen < sizeof(tmp) - 1 ? (size_t)flen : sizeof(tmp) - 1;
                                memcpy(tmp, val, cl); tmp[cl] = '\0';
                                row[c].kind = SUB_DB_INT;
                                row[c].iv = strtoll(tmp, NULL, 10);
                            } else if (oid == 700u || oid == 701u || oid == 1700u) {
                                /* FLOAT4, FLOAT8, NUMERIC */
                                char tmp[128];
                                size_t cl = (size_t)flen < sizeof(tmp) - 1 ? (size_t)flen : sizeof(tmp) - 1;
                                memcpy(tmp, val, cl); tmp[cl] = '\0';
                                row[c].kind = SUB_DB_FLOAT;
                                row[c].fv = strtod(tmp, NULL);
                            } else {
                                row[c].kind = SUB_DB_STRING;
                                row[c].sv = db_strndup(val, (size_t)flen);
                            }
                            pos += (size_t)flen;
                        }
                    }
                }
            }
        } else if (mtype == 'C') {
            /* CommandComplete */
            rows_affected += pg_parse_command_tag_rows((const char *)body);
        } else if (mtype == 'E') {
            had_error = 1;
            pg_parse_error_response(body, blen, err_msg, sizeof(err_msg));
        } else if (mtype == 'Z') {
            /* ReadyForQuery: transaction status in body[0]: 'I', 'T', 'E' */
            if (blen >= 1) s->pg_in_tx = (body[0] == 'T' || body[0] == 'E') ? 1 : 0;
            free(body);
            break;
        }
        /* Ignore ParseComplete '1', BindComplete '2', NoData 'n', EmptyQueryResponse 'I', Notice 'N', ParameterStatus 'S' */
        free(body);
    }

    free(col_oids);

    if (had_error) {
        sub_db_result_free(res);
        db_set_err(err_msg[0] ? err_msg : "pg: query error");
        if (out_info) {
            out_info->ok = 0;
            snprintf(out_info->error, sizeof(out_info->error), "%s", g_db_err);
        }
        return -1;
    }

    db_set_err("");
    if (collect_rows) {
        if (!res) res = db_res_new(0);
        if (out_res) *out_res = res;
        else sub_db_result_free(res);
    }
    if (out_info) {
        out_info->ok = 1;
        out_info->rows_affected = rows_affected;
        out_info->last_insert_id = 0;
        out_info->error[0] = '\0';
    }
    return 0;
}

#else /* _WIN32 PostgreSQL stub (SQLite3 still fully supported via LoadLibraryA) */

int sub_db_pg_connect(const char *conn_str) {
    (void)conn_str;
    db_set_err("pg_connect is not supported on this Windows build (use SQLite or POSIX build)");
    return -1;
}

#endif /* _WIN32 */

/* ============================================================================
 * Unified Public API
 * ============================================================================ */

int sub_db_open(const char *url_or_path) {
    if (!url_or_path || !*url_or_path) return sub_db_sqlite_open(":memory:");
    if (strncmp(url_or_path, "postgres://", 11) == 0 ||
        strncmp(url_or_path, "postgresql://", 13) == 0 ||
        strstr(url_or_path, "host=") != NULL) {
        return sub_db_pg_connect(url_or_path);
    }
    if (strncmp(url_or_path, "sqlite://", 9) == 0) {
        return sub_db_sqlite_open(url_or_path + 9);
    }
    return sub_db_sqlite_open(url_or_path);
}

const char *sub_db_driver(int handle) {
    DbSlot *s = db_get_slot(handle);
    if (!s) return "";
    if (s->kind == DB_SLOT_SQLITE) return "sqlite";
    if (s->kind == DB_SLOT_POSTGRES) return "postgres";
    return "";
}

int sub_db_close(int handle) {
    DbSlot *s = db_get_slot(handle);
    if (!s) return 0;
    if (s->kind == DB_SLOT_SQLITE) {
        if (s->sqlite_db) {
            if (g_sqlite.close_v2) g_sqlite.close_v2(s->sqlite_db);
            else if (g_sqlite.close_v1) g_sqlite.close_v1(s->sqlite_db);
        }
        s->sqlite_db = NULL;
    } else if (s->kind == DB_SLOT_POSTGRES) {
#ifndef _WIN32
        uint8_t term[5] = { 'X', 0, 0, 0, 4 };
        (void)pg_write_all(s, term, 5);
        if (s->pg_tls > 0) {
            sub_tls_close(s->pg_tls);
            s->pg_tls = 0;
            s->pg_fd = -1;
        } else if (s->pg_fd >= 0) {
            close(s->pg_fd);
            s->pg_fd = -1;
        }
#endif
    }
    s->kind = DB_SLOT_FREE;
    return 1;
}

int sub_db_exec(int handle, const char *sql,
                const SubDbVal *params, int param_count,
                SubDbExecInfo *out_info) {
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    DbSlot *s = db_get_slot(handle);
    if (!s) {
        db_set_err("db_exec: invalid database handle");
        if (out_info) snprintf(out_info->error, sizeof(out_info->error), "%s", g_db_err);
        return -1;
    }
    if (s->kind == DB_SLOT_SQLITE) {
        return sqlite_exec_impl(s->sqlite_db, sql, params, param_count, out_info);
    }
#ifndef _WIN32
    if (s->kind == DB_SLOT_POSTGRES) {
        return pg_run_internal(s, sql, params, param_count, 0, NULL, out_info);
    }
#endif
    db_set_err("db_exec: unsupported database driver");
    if (out_info) snprintf(out_info->error, sizeof(out_info->error), "%s", g_db_err);
    return -1;
}

SubDbResult *sub_db_query(int handle, const char *sql,
                          const SubDbVal *params, int param_count) {
    DbSlot *s = db_get_slot(handle);
    if (!s) {
        db_set_err("db_query: invalid database handle");
        return NULL;
    }
    if (s->kind == DB_SLOT_SQLITE) {
        return sqlite_query_impl(s->sqlite_db, sql, params, param_count);
    }
#ifndef _WIN32
    if (s->kind == DB_SLOT_POSTGRES) {
        SubDbResult *res = NULL;
        if (pg_run_internal(s, sql, params, param_count, 1, &res, NULL) != 0) return NULL;
        return res;
    }
#endif
    db_set_err("db_query: unsupported database driver");
    return NULL;
}

int sub_db_begin(int handle) {
    return sub_db_exec(handle, "BEGIN", NULL, 0, NULL) == 0 ? 1 : 0;
}

int sub_db_commit(int handle) {
    return sub_db_exec(handle, "COMMIT", NULL, 0, NULL) == 0 ? 1 : 0;
}

int sub_db_rollback(int handle) {
    return sub_db_exec(handle, "ROLLBACK", NULL, 0, NULL) == 0 ? 1 : 0;
}
