/* ============================================================
   SUB Fast Native Runtime - Portable C11 Fallback (ABI v2)

   Compiled automatically when Cargo/Rust is not enabled so `make`
   continues to build with zero external dependencies on every
   platform. When `make USE_RUST=1` (or auto-detected `cargo`) is
   used, this file is replaced at link time by
   target/release/libsub_runtime.a (from src/runtime/) with the
   exact same C ABI.
   ============================================================ */

#include "sub_fast.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---------- Runtime Metadata ---------- */

const char *sub_fast_backend_name(void) {
    return "c";
}

uint32_t sub_fast_abi_version(void) {
    return SUB_FAST_ABI_VERSION;
}

const char *sub_fast_modules_list(void) {
    return "map,sha256,hmac,bytes,codec,json,http,regex,math,intern";
}

/* ---------- Hashing & Open-Addressed Map ---------- */

uint64_t sub_fast_hash64_seeded(uint64_t seed, const uint8_t *data, size_t len) {
    uint64_t h = 0xcbf29ce484222325ULL ^ seed;
    if (data) {
        for (size_t i = 0; i < len; i++) {
            h ^= (uint64_t)data[i];
            h *= 0x100000001b3ULL;
        }
    }
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebULL;
    h ^= h >> 31;
    return h;
}

uint64_t sub_fast_hash64(const uint8_t *data, size_t len) {
    return sub_fast_hash64_seeded(0ULL, data, len);
}

typedef struct {
    uint64_t hash;
    uint8_t *key;
    size_t   key_len;
    int32_t  index;
} SubFastSlot;

struct SubFastMap {
    SubFastSlot *slots;
    size_t       cap;
    size_t       count;
};

static size_t next_pow2(size_t n) {
    size_t p = 16;
    while (p < n && p < ((size_t)1 << 30)) p <<= 1;
    return p;
}

SubFastMap *sub_fast_map_new(uint32_t initial_cap) {
    SubFastMap *m = calloc(1, sizeof(SubFastMap));
    if (!m) return NULL;
    m->cap = next_pow2((size_t)initial_cap);
    m->slots = calloc(m->cap, sizeof(SubFastSlot));
    if (!m->slots) {
        free(m);
        return NULL;
    }
    return m;
}

void sub_fast_map_free(SubFastMap *map) {
    if (!map) return;
    if (map->slots) {
        for (size_t i = 0; i < map->cap; i++) {
            free(map->slots[i].key);
        }
        free(map->slots);
    }
    free(map);
}

static int fast_map_grow(SubFastMap *map, size_t new_cap) {
    SubFastSlot *ns = calloc(new_cap, sizeof(SubFastSlot));
    if (!ns) return 0;
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < map->cap; i++) {
        if (map->slots[i].key) {
            size_t pos = (size_t)map->slots[i].hash & mask;
            while (ns[pos].key) pos = (pos + 1) & mask;
            ns[pos] = map->slots[i];
        }
    }
    free(map->slots);
    map->slots = ns;
    map->cap = new_cap;
    return 1;
}

int32_t sub_fast_map_get(const SubFastMap *map, const uint8_t *key,
                         size_t key_len, uint64_t hash) {
    if (!map || !map->slots || (!key && key_len > 0)) return -1;
    size_t mask = map->cap - 1;
    size_t pos = (size_t)hash & mask;
    for (;;) {
        const SubFastSlot *s = &map->slots[pos];
        if (!s->key) return -1;
        if (s->hash == hash && s->key_len == key_len &&
            (key_len == 0 || memcmp(s->key, key, key_len) == 0)) {
            return s->index;
        }
        pos = (pos + 1) & mask;
    }
}

void sub_fast_map_insert(SubFastMap *map, const uint8_t *key,
                         size_t key_len, uint64_t hash, int32_t index) {
    if (!map || !map->slots || (!key && key_len > 0)) return;
    if ((map->count + 1) * 10 >= map->cap * 7) {
        if (!fast_map_grow(map, map->cap * 2)) return;
    }
    size_t mask = map->cap - 1;
    size_t pos = (size_t)hash & mask;
    for (;;) {
        SubFastSlot *s = &map->slots[pos];
        if (!s->key) {
            uint8_t *copy = malloc(key_len ? key_len : 1);
            if (!copy) return;
            if (key_len) memcpy(copy, key, key_len);
            else copy[0] = 0;
            s->hash = hash;
            s->key = copy;
            s->key_len = key_len;
            s->index = index;
            map->count++;
            return;
        }
        if (s->hash == hash && s->key_len == key_len &&
            (key_len == 0 || memcmp(s->key, key, key_len) == 0)) {
            s->index = index;
            return;
        }
        pos = (pos + 1) & mask;
    }
}

int32_t sub_fast_map_remove(SubFastMap *map, const uint8_t *key,
                            size_t key_len, uint64_t hash) {
    if (!map || !map->slots || (!key && key_len > 0)) return -1;
    size_t mask = map->cap - 1;
    size_t pos = (size_t)hash & mask;
    for (;;) {
        SubFastSlot *s = &map->slots[pos];
        if (!s->key) return -1;
        if (s->hash == hash && s->key_len == key_len &&
            (key_len == 0 || memcmp(s->key, key, key_len) == 0)) {
            break;
        }
        pos = (pos + 1) & mask;
    }

    int32_t removed = map->slots[pos].index;
    free(map->slots[pos].key);
    memset(&map->slots[pos], 0, sizeof(SubFastSlot));
    map->count--;

    size_t empty = pos;
    size_t cur = (pos + 1) & mask;
    while (map->slots[cur].key) {
        size_t home = (size_t)map->slots[cur].hash & mask;
        size_t dist_cur = (cur - home) & mask;
        size_t dist_empty = (empty - home) & mask;
        if (dist_empty < dist_cur) {
            map->slots[empty] = map->slots[cur];
            memset(&map->slots[cur], 0, sizeof(SubFastSlot));
            empty = cur;
        }
        cur = (cur + 1) & mask;
    }
    return removed;
}

size_t sub_fast_map_len(const SubFastMap *map) {
    return map ? map->count : 0;
}

void sub_fast_map_clear(SubFastMap *map) {
    if (!map || !map->slots) return;
    for (size_t i = 0; i < map->cap; i++) {
        free(map->slots[i].key);
        memset(&map->slots[i], 0, sizeof(SubFastSlot));
    }
    map->count = 0;
}

/* ---------- Streaming SHA-256, HMAC-SHA256 & Constant-Time Eq ---------- */

struct SubFastSha256 {
    uint32_t h[8];
    uint8_t  buf[64];
    size_t   buf_len;
    uint64_t total_bytes;
};

static inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32 - n));
}

static void sha256_init_state(SubFastSha256 *ctx) {
    ctx->h[0] = 0x6a09e667u; ctx->h[1] = 0xbb67ae85u;
    ctx->h[2] = 0x3c6ef372u; ctx->h[3] = 0xa54ff53au;
    ctx->h[4] = 0x510e527fu; ctx->h[5] = 0x9b05688cu;
    ctx->h[6] = 0x1f83d9abu; ctx->h[7] = 0x5be0cd19u;
    ctx->buf_len = 0;
    ctx->total_bytes = 0;
}

static void sha256_compress_block(uint32_t h[8], const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,
        0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,
        0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,
        0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,
        0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,
        0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,
        0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,
        0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,
        0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               (uint32_t)block[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], q = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = q + s1 + ch + k[i] + w[i];
        uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        q = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += q;
}

static void sha256_update_internal(SubFastSha256 *ctx, const uint8_t *data, size_t len) {
    if (!data || len == 0) return;
    ctx->total_bytes += (uint64_t)len;
    size_t off = 0;
    if (ctx->buf_len > 0) {
        size_t need = 64 - ctx->buf_len;
        if (len < need) {
            memcpy(ctx->buf + ctx->buf_len, data, len);
            ctx->buf_len += len;
            return;
        }
        memcpy(ctx->buf + ctx->buf_len, data, need);
        sha256_compress_block(ctx->h, ctx->buf);
        ctx->buf_len = 0;
        off += need;
    }
    while (off + 64 <= len) {
        sha256_compress_block(ctx->h, data + off);
        off += 64;
    }
    if (off < len) {
        ctx->buf_len = len - off;
        memcpy(ctx->buf, data + off, ctx->buf_len);
    }
}

static void sha256_final_bytes(const SubFastSha256 *ctx, uint8_t digest[32]) {
    uint32_t h[8];
    memcpy(h, ctx->h, sizeof(h));
    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    if (ctx->buf_len > 0) memcpy(tail, ctx->buf, ctx->buf_len);
    tail[ctx->buf_len] = 0x80;
    size_t pad_len = (ctx->buf_len < 56) ? 64 : 128;
    uint64_t bits = ctx->total_bytes * 8ULL;
    for (int i = 0; i < 8; i++) {
        tail[pad_len - 1 - (size_t)i] = (uint8_t)(bits >> (i * 8));
    }
    sha256_compress_block(h, tail);
    if (pad_len == 128) sha256_compress_block(h, tail + 64);
    for (int i = 0; i < 8; i++) {
        digest[i * 4]     = (uint8_t)(h[i] >> 24);
        digest[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        digest[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        digest[i * 4 + 3] = (uint8_t)(h[i]);
    }
}

static void sha256_digest_to_hex(const uint8_t digest[32], char out_hex[65]) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2]     = hex[(digest[i] >> 4) & 0x0fu];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0fu];
    }
    out_hex[64] = '\0';
}

int sub_fast_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]) {
    if (!out_hex || (!data && len > 0)) return -1;
    SubFastSha256 ctx;
    sha256_init_state(&ctx);
    sha256_update_internal(&ctx, data, len);
    uint8_t digest[32];
    sha256_final_bytes(&ctx, digest);
    sha256_digest_to_hex(digest, out_hex);
    return 0;
}

SubFastSha256 *sub_fast_sha256_new(void) {
    SubFastSha256 *ctx = malloc(sizeof(SubFastSha256));
    if (ctx) sha256_init_state(ctx);
    return ctx;
}

void sub_fast_sha256_update(SubFastSha256 *ctx, const uint8_t *data, size_t len) {
    if (!ctx) return;
    sha256_update_internal(ctx, data, len);
}

int sub_fast_sha256_final_hex(SubFastSha256 *ctx, char out_hex[65]) {
    if (!ctx || !out_hex) return -1;
    uint8_t digest[32];
    sha256_final_bytes(ctx, digest);
    sha256_digest_to_hex(digest, out_hex);
    return 0;
}

void sub_fast_sha256_free(SubFastSha256 *ctx) {
    free(ctx);
}

int sub_fast_hmac_sha256_hex(const uint8_t *key, size_t key_len,
                             const uint8_t *msg, size_t msg_len,
                             char out_hex[65]) {
    if (!out_hex || (!key && key_len > 0) || (!msg && msg_len > 0)) return -1;
    uint8_t key_block[64];
    memset(key_block, 0, sizeof(key_block));
    if (key_len > 64) {
        SubFastSha256 kh;
        sha256_init_state(&kh);
        sha256_update_internal(&kh, key, key_len);
        sha256_final_bytes(&kh, key_block);
    } else if (key_len > 0) {
        memcpy(key_block, key, key_len);
    }

    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; i++) {
        ipad[i] = key_block[i] ^ 0x36u;
        opad[i] = key_block[i] ^ 0x5cu;
    }

    SubFastSha256 inner;
    sha256_init_state(&inner);
    sha256_update_internal(&inner, ipad, 64);
    sha256_update_internal(&inner, msg, msg_len);
    uint8_t inner_digest[32];
    sha256_final_bytes(&inner, inner_digest);

    SubFastSha256 outer;
    sha256_init_state(&outer);
    sha256_update_internal(&outer, opad, 64);
    sha256_update_internal(&outer, inner_digest, 32);
    uint8_t final_digest[32];
    sha256_final_bytes(&outer, final_digest);
    sha256_digest_to_hex(final_digest, out_hex);
    return 0;
}

int sub_fast_ct_eq(const uint8_t *a, size_t a_len,
                   const uint8_t *b, size_t b_len) {
    if (a_len != b_len) return 0;
    if (a_len == 0) return 1;
    if (!a || !b) return 0;
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < a_len; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0 ? 1 : 0;
}

/* ---------- Byte Search, Replace & Sorting ---------- */

int64_t sub_fast_find_bytes(const uint8_t *haystack, size_t haystack_len,
                            const uint8_t *needle, size_t needle_len) {
    if (needle_len == 0) return 0;
    if (!haystack || !needle || needle_len > haystack_len) return -1;
    if (needle_len == 1) {
        const uint8_t *p = memchr(haystack, needle[0], haystack_len);
        return p ? (int64_t)(p - haystack) : -1;
    }
    if (needle_len <= 3 || haystack_len < 64) {
        uint8_t first = needle[0];
        uint8_t last = needle[needle_len - 1];
        size_t limit = haystack_len - needle_len;
        for (size_t i = 0; i <= limit; i++) {
            if (haystack[i] == first && haystack[i + needle_len - 1] == last &&
                memcmp(haystack + i, needle, needle_len) == 0) {
                return (int64_t)i;
            }
        }
        return -1;
    }
    size_t skip[256];
    for (int i = 0; i < 256; i++) skip[i] = needle_len;
    for (size_t i = 0; i < needle_len - 1; i++) skip[needle[i]] = needle_len - 1 - i;

    size_t last_idx = needle_len - 1;
    uint8_t last_byte = needle[last_idx];
    size_t limit = haystack_len - needle_len;
    size_t i = 0;
    while (i <= limit) {
        uint8_t tail = haystack[i + last_idx];
        if (tail == last_byte && memcmp(haystack + i, needle, last_idx) == 0) {
            return (int64_t)i;
        }
        i += skip[tail];
    }
    return -1;
}

int64_t sub_fast_rfind_bytes(const uint8_t *haystack, size_t haystack_len,
                             const uint8_t *needle, size_t needle_len) {
    if (needle_len == 0) return (int64_t)haystack_len;
    if (!haystack || !needle || needle_len > haystack_len) return -1;
    uint8_t first = needle[0];
    uint8_t last = needle[needle_len - 1];
    size_t i = haystack_len - needle_len;
    for (;;) {
        if (haystack[i] == first && haystack[i + needle_len - 1] == last &&
            memcmp(haystack + i, needle, needle_len) == 0) {
            return (int64_t)i;
        }
        if (i == 0) break;
        i--;
    }
    return -1;
}

size_t sub_fast_count_bytes(const uint8_t *haystack, size_t haystack_len,
                            const uint8_t *needle, size_t needle_len) {
    if (needle_len == 0 || !haystack || !needle || needle_len > haystack_len) return 0;
    size_t count = 0;
    size_t pos = 0;
    while (pos <= haystack_len - needle_len) {
        int64_t rel = sub_fast_find_bytes(haystack + pos, haystack_len - pos, needle, needle_len);
        if (rel < 0) break;
        count++;
        pos += (size_t)rel + needle_len;
    }
    return count;
}

int64_t sub_fast_replace_bytes(const uint8_t *src, size_t src_len,
                               const uint8_t *pat, size_t pat_len,
                               const uint8_t *rep, size_t rep_len,
                               uint8_t *out, size_t out_cap) {
    if ((!src && src_len > 0) || (!pat && pat_len > 0) || (!rep && rep_len > 0)) return -1;
    if (pat_len == 0) {
        if (out) {
            if (out_cap < src_len) return -1;
            if (src_len > 0) memcpy(out, src, src_len);
        }
        return (int64_t)src_len;
    }
    size_t matches = sub_fast_count_bytes(src, src_len, pat, pat_len);
    size_t required = src_len - matches * pat_len + matches * rep_len;
    if (!out) return (int64_t)required;
    if (out_cap < required) return -1;
    if (matches == 0) {
        if (src_len > 0) memcpy(out, src, src_len);
        return (int64_t)src_len;
    }
    size_t rpos = 0, wpos = 0;
    while (rpos < src_len) {
        int64_t rel = sub_fast_find_bytes(src + rpos, src_len - rpos, pat, pat_len);
        if (rel < 0) {
            size_t tail = src_len - rpos;
            memcpy(out + wpos, src + rpos, tail);
            wpos += tail;
            break;
        }
        if (rel > 0) {
            memcpy(out + wpos, src + rpos, (size_t)rel);
            wpos += (size_t)rel;
        }
        if (rep_len > 0) {
            memcpy(out + wpos, rep, rep_len);
            wpos += rep_len;
        }
        rpos += (size_t)rel + pat_len;
    }
    return (int64_t)wpos;
}

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a;
    int64_t y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

static int cmp_f64(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;
    int x_nan = (x != x);
    int y_nan = (y != y);
    if (x_nan || y_nan) return x_nan - y_nan;
    return (x > y) - (x < y);
}

void sub_fast_sort_i64(int64_t *data, size_t len) {
    if (!data || len <= 1) return;
    qsort(data, len, sizeof(int64_t), cmp_i64);
}

void sub_fast_sort_f64(double *data, size_t len) {
    if (!data || len <= 1) return;
    qsort(data, len, sizeof(double), cmp_f64);
}

typedef struct {
    const uint8_t *ptr;
    size_t         len;
    size_t         orig_idx;
} StrIdxEntry;

static int cmp_str_idx(const void *a, const void *b) {
    const StrIdxEntry *x = (const StrIdxEntry *)a;
    const StrIdxEntry *y = (const StrIdxEntry *)b;
    size_t m = x->len < y->len ? x->len : y->len;
    int c = (m > 0) ? memcmp(x->ptr, y->ptr, m) : 0;
    if (c != 0) return c;
    return (x->len > y->len) - (x->len < y->len);
}

void sub_fast_sort_str_indices(const uint8_t *const *strs, const size_t *lens,
                               size_t count, size_t *indices) {
    if (!strs || !lens || !indices || count <= 1) return;
    StrIdxEntry *entries = malloc(count * sizeof(StrIdxEntry));
    if (!entries) return;
    for (size_t i = 0; i < count; i++) {
        size_t idx = indices[i];
        entries[i].ptr = strs[idx] ? strs[idx] : (const uint8_t *)"";
        entries[i].len = lens[idx];
        entries[i].orig_idx = idx;
    }
    qsort(entries, count, sizeof(StrIdxEntry), cmp_str_idx);
    for (size_t i = 0; i < count; i++) {
        indices[i] = entries[i].orig_idx;
    }
    free(entries);
}

/* ---------- Codecs (Base64, Hex, URL) ---------- */

static int b64_val(uint8_t b) {
    if (b >= 'A' && b <= 'Z') return b - 'A';
    if (b >= 'a' && b <= 'z') return b - 'a' + 26;
    if (b >= '0' && b <= '9') return b - '0' + 52;
    if (b == '+' || b == '-') return 62;
    if (b == '/' || b == '_') return 63;
    return -1;
}

static int hex_val(uint8_t b) {
    if (b >= '0' && b <= '9') return b - '0';
    if (b >= 'a' && b <= 'f') return b - 'a' + 10;
    if (b >= 'A' && b <= 'F') return b - 'A' + 10;
    return -1;
}

int64_t sub_fast_base64_encode(const uint8_t *src, size_t src_len,
                               uint8_t *out, size_t out_cap) {
    if (!src && src_len > 0) return -1;
    size_t needed = ((src_len + 2) / 3) * 4;
    if (!out) return (int64_t)needed;
    if (out_cap < needed) return -1;

    static const char tbl[64] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t wi = 0, i = 0;
    while (i + 3 <= src_len) {
        uint32_t n = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8) | src[i + 2];
        out[wi++] = (uint8_t)tbl[(n >> 18) & 0x3fu];
        out[wi++] = (uint8_t)tbl[(n >> 12) & 0x3fu];
        out[wi++] = (uint8_t)tbl[(n >> 6) & 0x3fu];
        out[wi++] = (uint8_t)tbl[n & 0x3fu];
        i += 3;
    }
    size_t rem = src_len - i;
    if (rem == 1) {
        uint32_t n = (uint32_t)src[i] << 16;
        out[wi++] = (uint8_t)tbl[(n >> 18) & 0x3fu];
        out[wi++] = (uint8_t)tbl[(n >> 12) & 0x3fu];
        out[wi++] = '=';
        out[wi++] = '=';
    } else if (rem == 2) {
        uint32_t n = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8);
        out[wi++] = (uint8_t)tbl[(n >> 18) & 0x3fu];
        out[wi++] = (uint8_t)tbl[(n >> 12) & 0x3fu];
        out[wi++] = (uint8_t)tbl[(n >> 6) & 0x3fu];
        out[wi++] = '=';
    }
    return (int64_t)wi;
}

int64_t sub_fast_base64_decode(const uint8_t *src, size_t src_len,
                               uint8_t *out, size_t out_cap) {
    if (!src && src_len > 0) return -1;
    uint8_t *clean = src_len ? malloc(src_len) : NULL;
    size_t clen = 0;
    for (size_t i = 0; i < src_len; i++) {
        uint8_t b = src[i];
        if (b == ' ' || b == '\t' || b == '\r' || b == '\n') continue;
        clean[clen++] = b;
    }
    if (clen == 0) { free(clean); return 0; }
    if (clen % 4 != 0) { free(clean); return -1; }

    size_t pad = 0;
    if (clen >= 2 && clean[clen - 1] == '=' && clean[clen - 2] == '=') pad = 2;
    else if (clean[clen - 1] == '=') pad = 1;
    size_t needed = (clen / 4) * 3 - pad;

    if (out && out_cap < needed) { free(clean); return -1; }

    size_t wi = 0;
    for (size_t i = 0; i < clen; i += 4) {
        int is_last = (i + 4 == clen);
        int v0 = b64_val(clean[i]);
        int v1 = b64_val(clean[i + 1]);
        if (v0 < 0 || v1 < 0) { free(clean); return -1; }
        if (is_last && clean[i + 2] == '=' && clean[i + 3] == '=') {
            uint32_t n = ((uint32_t)v0 << 18) | ((uint32_t)v1 << 12);
            if (out) out[wi] = (uint8_t)((n >> 16) & 0xffu);
            wi += 1;
        } else if (is_last && clean[i + 3] == '=') {
            int v2 = b64_val(clean[i + 2]);
            if (v2 < 0) { free(clean); return -1; }
            uint32_t n = ((uint32_t)v0 << 18) | ((uint32_t)v1 << 12) | ((uint32_t)v2 << 6);
            if (out) {
                out[wi]     = (uint8_t)((n >> 16) & 0xffu);
                out[wi + 1] = (uint8_t)((n >> 8) & 0xffu);
            }
            wi += 2;
        } else {
            int v2 = b64_val(clean[i + 2]);
            int v3 = b64_val(clean[i + 3]);
            if (v2 < 0 || v3 < 0) { free(clean); return -1; }
            uint32_t n = ((uint32_t)v0 << 18) | ((uint32_t)v1 << 12) | ((uint32_t)v2 << 6) | (uint32_t)v3;
            if (out) {
                out[wi]     = (uint8_t)((n >> 16) & 0xffu);
                out[wi + 1] = (uint8_t)((n >> 8) & 0xffu);
                out[wi + 2] = (uint8_t)(n & 0xffu);
            }
            wi += 3;
        }
    }
    free(clean);
    return (int64_t)wi;
}

int64_t sub_fast_hex_encode(const uint8_t *src, size_t src_len,
                            uint8_t *out, size_t out_cap) {
    if (!src && src_len > 0) return -1;
    size_t needed = src_len * 2;
    if (!out) return (int64_t)needed;
    if (out_cap < needed) return -1;
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < src_len; i++) {
        out[i * 2]     = (uint8_t)hex[(src[i] >> 4) & 0x0fu];
        out[i * 2 + 1] = (uint8_t)hex[src[i] & 0x0fu];
    }
    return (int64_t)needed;
}

int64_t sub_fast_hex_decode(const uint8_t *src, size_t src_len,
                            uint8_t *out, size_t out_cap) {
    if (!src && src_len > 0) return -1;
    if (src_len % 2 != 0) return -1;
    size_t needed = src_len / 2;
    if (out && out_cap < needed) return -1;
    for (size_t i = 0; i < needed; i++) {
        int hi = hex_val(src[i * 2]);
        int lo = hex_val(src[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        if (out) out[i] = (uint8_t)((hi << 4) | lo);
    }
    return (int64_t)needed;
}

static int is_url_unreserved(uint8_t b) {
    return (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') ||
           (b >= '0' && b <= '9') || b == '-' || b == '_' || b == '.' || b == '~';
}

int64_t sub_fast_url_encode(const uint8_t *src, size_t src_len,
                            uint8_t *out, size_t out_cap) {
    if (!src && src_len > 0) return -1;
    size_t needed = 0;
    for (size_t i = 0; i < src_len; i++) needed += is_url_unreserved(src[i]) ? 1 : 3;
    if (!out) return (int64_t)needed;
    if (out_cap < needed) return -1;
    static const char hex[] = "0123456789ABCDEF";
    size_t wi = 0;
    for (size_t i = 0; i < src_len; i++) {
        if (is_url_unreserved(src[i])) {
            out[wi++] = src[i];
        } else {
            out[wi++] = '%';
            out[wi++] = (uint8_t)hex[(src[i] >> 4) & 0x0fu];
            out[wi++] = (uint8_t)hex[src[i] & 0x0fu];
        }
    }
    return (int64_t)wi;
}

int64_t sub_fast_url_decode(const uint8_t *src, size_t src_len,
                            uint8_t *out, size_t out_cap) {
    if (!src && src_len > 0) return -1;
    size_t needed = 0;
    for (size_t i = 0; i < src_len; ) {
        if (src[i] == '%') {
            if (i + 2 >= src_len || hex_val(src[i + 1]) < 0 || hex_val(src[i + 2]) < 0) return -1;
            i += 3;
        } else {
            i += 1;
        }
        needed++;
    }
    if (!out) return (int64_t)needed;
    if (out_cap < needed) return -1;
    size_t wi = 0;
    for (size_t i = 0; i < src_len; ) {
        if (src[i] == '%') {
            out[wi++] = (uint8_t)((hex_val(src[i + 1]) << 4) | hex_val(src[i + 2]));
            i += 3;
        } else if (src[i] == '+') {
            out[wi++] = ' ';
            i += 1;
        } else {
            out[wi++] = src[i++];
        }
    }
    return (int64_t)wi;
}

/* ---------- RFC 8259 JSON Validation & Escaping ---------- */

typedef struct {
    const uint8_t *src;
    size_t len;
    size_t pos;
    size_t depth;
} JsonValParser;

static void jvp_ws(JsonValParser *p) {
    while (p->pos < p->len) {
        uint8_t c = p->src[p->pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') p->pos++;
        else break;
    }
}

static int jvp_value(JsonValParser *p);

static int jvp_string(JsonValParser *p) {
    if (p->pos >= p->len || p->src[p->pos] != '"') return 0;
    p->pos++;
    while (p->pos < p->len) {
        uint8_t c = p->src[p->pos];
        if (c == '"') { p->pos++; return 1; }
        if (c < 0x20) return 0;
        if (c == '\\') {
            p->pos++;
            if (p->pos >= p->len) return 0;
            uint8_t e = p->src[p->pos];
            if (e == '"' || e == '\\' || e == '/' || e == 'b' || e == 'f' || e == 'n' || e == 'r' || e == 't') {
                p->pos++;
            } else if (e == 'u') {
                p->pos++;
                if (p->len - p->pos < 4) return 0;
                for (int i = 0; i < 4; i++) {
                    if (hex_val(p->src[p->pos]) < 0) return 0;
                    p->pos++;
                }
            } else {
                return 0;
            }
        } else {
            p->pos++;
        }
    }
    return 0;
}

static int jvp_number(JsonValParser *p) {
    if (p->pos < p->len && p->src[p->pos] == '-') p->pos++;
    if (p->pos >= p->len) return 0;
    if (p->src[p->pos] == '0') {
        p->pos++;
    } else if (p->src[p->pos] >= '1' && p->src[p->pos] <= '9') {
        p->pos++;
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') p->pos++;
    } else {
        return 0;
    }
    if (p->pos < p->len && p->src[p->pos] == '.') {
        p->pos++;
        if (p->pos >= p->len || p->src[p->pos] < '0' || p->src[p->pos] > '9') return 0;
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') p->pos++;
    }
    if (p->pos < p->len && (p->src[p->pos] == 'e' || p->src[p->pos] == 'E')) {
        p->pos++;
        if (p->pos < p->len && (p->src[p->pos] == '+' || p->src[p->pos] == '-')) p->pos++;
        if (p->pos >= p->len || p->src[p->pos] < '0' || p->src[p->pos] > '9') return 0;
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') p->pos++;
    }
    return 1;
}

static int jvp_array(JsonValParser *p) {
    if (p->depth >= 512) return 0;
    p->depth++;
    p->pos++;
    jvp_ws(p);
    if (p->pos < p->len && p->src[p->pos] == ']') { p->pos++; p->depth--; return 1; }
    for (;;) {
        if (!jvp_value(p)) return 0;
        jvp_ws(p);
        if (p->pos < p->len && p->src[p->pos] == ',') { p->pos++; continue; }
        if (p->pos < p->len && p->src[p->pos] == ']') { p->pos++; p->depth--; return 1; }
        return 0;
    }
}

static int jvp_object(JsonValParser *p) {
    if (p->depth >= 512) return 0;
    p->depth++;
    p->pos++;
    jvp_ws(p);
    if (p->pos < p->len && p->src[p->pos] == '}') { p->pos++; p->depth--; return 1; }
    for (;;) {
        jvp_ws(p);
        if (!jvp_string(p)) return 0;
        jvp_ws(p);
        if (p->pos >= p->len || p->src[p->pos] != ':') return 0;
        p->pos++;
        if (!jvp_value(p)) return 0;
        jvp_ws(p);
        if (p->pos < p->len && p->src[p->pos] == ',') { p->pos++; continue; }
        if (p->pos < p->len && p->src[p->pos] == '}') { p->pos++; p->depth--; return 1; }
        return 0;
    }
}

static int jvp_value(JsonValParser *p) {
    jvp_ws(p);
    if (p->pos >= p->len) return 0;
    uint8_t c = p->src[p->pos];
    if (c == '{') return jvp_object(p);
    if (c == '[') return jvp_array(p);
    if (c == '"') return jvp_string(p);
    if (c == 't' && p->len - p->pos >= 4 && memcmp(p->src + p->pos, "true", 4) == 0) { p->pos += 4; return 1; }
    if (c == 'f' && p->len - p->pos >= 5 && memcmp(p->src + p->pos, "false", 5) == 0) { p->pos += 5; return 1; }
    if (c == 'n' && p->len - p->pos >= 4 && memcmp(p->src + p->pos, "null", 4) == 0) { p->pos += 4; return 1; }
    if (c == '-' || (c >= '0' && c <= '9')) return jvp_number(p);
    return 0;
}

int sub_fast_json_validate(const uint8_t *src, size_t src_len, size_t *out_err_pos) {
    if (!src && src_len > 0) {
        if (out_err_pos) *out_err_pos = 0;
        return 0;
    }
    JsonValParser p = { src, src_len, 0, 0 };
    if (!jvp_value(&p)) {
        if (out_err_pos) *out_err_pos = p.pos;
        return 0;
    }
    jvp_ws(&p);
    if (p.pos != src_len) {
        if (out_err_pos) *out_err_pos = p.pos;
        return 0;
    }
    return 1;
}

int64_t sub_fast_json_escape(const uint8_t *src, size_t src_len,
                             uint8_t *out, size_t out_cap) {
    if (!src && src_len > 0) return -1;
    size_t needed = 0;
    for (size_t i = 0; i < src_len; i++) {
        uint8_t b = src[i];
        if (b == '"' || b == '\\' || b == '\b' || b == '\f' || b == '\n' || b == '\r' || b == '\t') needed += 2;
        else if (b < 0x20) needed += 6;
        else needed += 1;
    }
    if (!out) return (int64_t)needed;
    if (out_cap < needed) return -1;
    static const char hex[] = "0123456789abcdef";
    size_t wi = 0;
    for (size_t i = 0; i < src_len; i++) {
        uint8_t b = src[i];
        switch (b) {
            case '"':  out[wi++] = '\\'; out[wi++] = '"';  break;
            case '\\': out[wi++] = '\\'; out[wi++] = '\\'; break;
            case '\b': out[wi++] = '\\'; out[wi++] = 'b';  break;
            case '\f': out[wi++] = '\\'; out[wi++] = 'f';  break;
            case '\n': out[wi++] = '\\'; out[wi++] = 'n';  break;
            case '\r': out[wi++] = '\\'; out[wi++] = 'r';  break;
            case '\t': out[wi++] = '\\'; out[wi++] = 't';  break;
            default:
                if (b < 0x20) {
                    out[wi++] = '\\'; out[wi++] = 'u'; out[wi++] = '0'; out[wi++] = '0';
                    out[wi++] = (uint8_t)hex[(b >> 4) & 0x0fu];
                    out[wi++] = (uint8_t)hex[b & 0x0fu];
                } else {
                    out[wi++] = b;
                }
                break;
        }
    }
    return (int64_t)wi;
}

/* ---------- HTTP/1.1 Zero-Copy Head Parser ---------- */

static int ascii_ieq(const uint8_t *a, size_t alen, const char *lit) {
    size_t blen = strlen(lit);
    if (alen != blen) return 0;
    for (size_t i = 0; i < alen; i++) {
        if (tolower(a[i]) != tolower((unsigned char)lit[i])) return 0;
    }
    return 1;
}

int sub_fast_http_parse_head(const uint8_t *buf, size_t len,
                             SubFastHttpHead *out_head,
                             SubFastHttpHeader *out_headers,
                             size_t max_headers) {
    if (!out_head || (!buf && len > 0)) return -1;
    memset(out_head, 0, sizeof(*out_head));
    out_head->content_length = -1;

    size_t body_sep = 0, header_end = 0;
    int found = 0;
    for (size_t i = 0; i < len; i++) {
        if (i + 3 < len && buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            body_sep = i; header_end = i + 4; found = 1; break;
        }
        if (i + 1 < len && buf[i] == '\n' && buf[i + 1] == '\n') {
            body_sep = i; header_end = i + 2; found = 1; break;
        }
    }
    if (!found) return 0;
    out_head->header_end = (uint32_t)header_end;

    size_t first_nl = body_sep;
    for (size_t i = 0; i < body_sep; i++) {
        if (buf[i] == '\n') { first_nl = i; break; }
    }
    size_t req_end = (first_nl > 0 && buf[first_nl - 1] == '\r') ? first_nl - 1 : first_nl;
    size_t pos = 0;
    while (pos < req_end && buf[pos] == ' ') pos++;
    size_t ms = pos;
    while (pos < req_end && buf[pos] != ' ') {
        if (!isalpha(buf[pos])) return -1;
        pos++;
    }
    size_t me = pos;
    if (me == ms) return -1;

    while (pos < req_end && buf[pos] == ' ') pos++;
    size_t ts = pos;
    while (pos < req_end && buf[pos] != ' ') pos++;
    size_t te = pos;
    if (te == ts) return -1;

    while (pos < req_end && buf[pos] == ' ') pos++;
    size_t vlen = req_end - pos;
    if (vlen >= 8 && memcmp(buf + pos, "HTTP/1.", 7) == 0 && isdigit(buf[pos + 7])) {
        out_head->version_minor = (uint32_t)(buf[pos + 7] - '0');
    } else if (vlen > 0) {
        return -1;
    } else {
        out_head->version_minor = 1;
    }

    out_head->method_off = (uint32_t)ms;
    out_head->method_len = (uint32_t)(me - ms);

    size_t qpos = te;
    for (size_t i = ts; i < te; i++) {
        if (buf[i] == '?') { qpos = i; break; }
    }
    out_head->path_off = (uint32_t)ts;
    out_head->path_len = (uint32_t)(qpos - ts);
    if (qpos < te) {
        out_head->query_off = (uint32_t)(qpos + 1);
        out_head->query_len = (uint32_t)(te - (qpos + 1));
    }

    size_t line_start = (first_nl < body_sep) ? first_nl + 1 : body_sep;
    uint32_t hcount = 0;
    while (line_start < body_sep) {
        size_t raw_end = body_sep;
        for (size_t i = line_start; i < body_sep; i++) {
            if (buf[i] == '\n') { raw_end = i; break; }
        }
        size_t line_end = (raw_end > line_start && buf[raw_end - 1] == '\r') ? raw_end - 1 : raw_end;
        if (line_end > line_start) {
            size_t colon = line_end;
            for (size_t i = line_start; i < line_end; i++) {
                if (buf[i] == ':') { colon = i; break; }
            }
            if (colon == line_end || colon == line_start) return -1;
            size_t ns = line_start, ne = colon;
            while (ns < ne && (buf[ns] == ' ' || buf[ns] == '\t')) ns++;
            while (ne > ns && (buf[ne - 1] == ' ' || buf[ne - 1] == '\t')) ne--;
            size_t vs = colon + 1, ve = line_end;
            while (vs < ve && (buf[vs] == ' ' || buf[vs] == '\t')) vs++;
            while (ve > vs && (buf[ve - 1] == ' ' || buf[ve - 1] == '\t')) ve--;

            if (ascii_ieq(buf + ns, ne - ns, "content-length")) {
                if (ve == vs) return -1;
                int64_t cl = 0;
                for (size_t i = vs; i < ve; i++) {
                    if (!isdigit(buf[i])) return -1;
                    if (cl > (INT64_MAX - 9) / 10) return -1;
                    cl = cl * 10 + (buf[i] - '0');
                }
                if (out_head->content_length >= 0 && out_head->content_length != cl) return -1;
                out_head->content_length = cl;
            }
            if (out_headers && hcount < max_headers) {
                out_headers[hcount].name_off = (uint32_t)ns;
                out_headers[hcount].name_len = (uint32_t)(ne - ns);
                out_headers[hcount].value_off = (uint32_t)vs;
                out_headers[hcount].value_len = (uint32_t)(ve - vs);
            }
            hcount++;
        }
        if (raw_end >= body_sep) break;
        line_start = raw_end + 1;
    }
    out_head->header_count = hcount;
    return 1;
}

/* ---------- Linear-Time Thompson NFA Regex Engine ---------- */

typedef enum {
    RX_BYTE, RX_ANY, RX_CLASS, RX_START, RX_END, RX_SPLIT, RX_JUMP, RX_MATCH
} RxOp;

typedef struct {
    RxOp     op;
    uint8_t  byte;
    uint8_t  negated;
    uint64_t bits[4];
    size_t   out1;
    size_t   out2;
} RxInst;

typedef struct {
    size_t  idx;
    uint8_t field; /* 1 = out1, 2 = out2 */
} RxPatch;

typedef struct {
    size_t   start;
    RxPatch *outs;
    size_t   out_count;
    size_t   out_cap;
} RxFrag;

typedef struct {
    const uint8_t *pat;
    size_t   len;
    size_t   pos;
    RxInst  *insts;
    size_t   count;
    size_t   cap;
} RxComp;

static void rx_set_bit(uint64_t bits[4], uint8_t b) {
    bits[b >> 6] |= (1ULL << (b & 63));
}

static int rx_test_bit(const uint64_t bits[4], uint8_t b) {
    return (bits[b >> 6] & (1ULL << (b & 63))) != 0;
}

static size_t rx_emit(RxComp *c, RxInst inst) {
    if (c->count >= c->cap) {
        size_t ncap = c->cap ? c->cap * 2 : 32;
        RxInst *ni = realloc(c->insts, ncap * sizeof(RxInst));
        if (!ni) return 0;
        c->insts = ni;
        c->cap = ncap;
    }
    size_t id = c->count++;
    c->insts[id] = inst;
    return id;
}

static void rx_frag_push(RxFrag *f, size_t idx, uint8_t field) {
    if (f->out_count >= f->out_cap) {
        size_t ncap = f->out_cap ? f->out_cap * 2 : 4;
        RxPatch *np = realloc(f->outs, ncap * sizeof(RxPatch));
        if (!np) return;
        f->outs = np;
        f->out_cap = ncap;
    }
    f->outs[f->out_count].idx = idx;
    f->outs[f->out_count].field = field;
    f->out_count++;
}

static void rx_patch(RxComp *c, const RxFrag *f, size_t target) {
    for (size_t i = 0; i < f->out_count; i++) {
        if (f->outs[i].field == 1) c->insts[f->outs[i].idx].out1 = target;
        else c->insts[f->outs[i].idx].out2 = target;
    }
}

static int rx_parse_alt(RxComp *c, RxFrag *out);

static int rx_next_class_byte(RxComp *c, uint8_t *out) {
    if (c->pos >= c->len) return 0;
    uint8_t b = c->pat[c->pos++];
    if (b == '\\') {
        if (c->pos >= c->len) return 0;
        uint8_t e = c->pat[c->pos++];
        if (e == 'n') *out = '\n';
        else if (e == 'r') *out = '\r';
        else if (e == 't') *out = '\t';
        else *out = e;
        return 1;
    }
    *out = b;
    return 1;
}

static int rx_parse_class(RxComp *c, RxFrag *out) {
    c->pos++; /* '[' */
    if (c->pos >= c->len) return 0;
    uint8_t neg = 0;
    if (c->pat[c->pos] == '^') { neg = 1; c->pos++; }
    RxInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op = RX_CLASS;
    inst.negated = neg;
    int first = 1;
    while (c->pos < c->len) {
        if (c->pat[c->pos] == ']' && !first) {
            c->pos++;
            size_t id = rx_emit(c, inst);
            memset(out, 0, sizeof(*out));
            out->start = id;
            rx_frag_push(out, id, 1);
            return 1;
        }
        first = 0;
        uint8_t c1 = 0;
        if (!rx_next_class_byte(c, &c1)) return 0;
        if (c->pos + 1 < c->len && c->pat[c->pos] == '-' && c->pat[c->pos + 1] != ']') {
            c->pos++;
            uint8_t c2 = 0;
            if (!rx_next_class_byte(c, &c2) || c2 < c1) return 0;
            for (int v = c1; v <= c2; v++) rx_set_bit(inst.bits, (uint8_t)v);
        } else {
            rx_set_bit(inst.bits, c1);
        }
    }
    return 0;
}

static int rx_parse_atom(RxComp *c, RxFrag *out) {
    if (c->pos >= c->len) return 0;
    uint8_t b = c->pat[c->pos];
    memset(out, 0, sizeof(*out));
    if (b == '(') {
        c->pos++;
        if (!rx_parse_alt(c, out)) return 0;
        if (c->pos >= c->len || c->pat[c->pos] != ')') { free(out->outs); return 0; }
        c->pos++;
        return 1;
    }
    if (b == '[') return rx_parse_class(c, out);
    RxInst inst;
    memset(&inst, 0, sizeof(inst));
    if (b == '.') {
        c->pos++; inst.op = RX_ANY;
    } else if (b == '^') {
        c->pos++; inst.op = RX_START;
    } else if (b == '$') {
        c->pos++; inst.op = RX_END;
    } else if (b == '\\') {
        c->pos++;
        if (c->pos >= c->len) return 0;
        uint8_t e = c->pat[c->pos++];
        if (e == 'd' || e == 'D') {
            inst.op = RX_CLASS; inst.negated = (e == 'D');
            for (uint8_t v = '0'; v <= '9'; v++) rx_set_bit(inst.bits, v);
        } else if (e == 'w' || e == 'W') {
            inst.op = RX_CLASS; inst.negated = (e == 'W');
            for (uint8_t v = '0'; v <= '9'; v++) rx_set_bit(inst.bits, v);
            for (uint8_t v = 'A'; v <= 'Z'; v++) rx_set_bit(inst.bits, v);
            for (uint8_t v = 'a'; v <= 'z'; v++) rx_set_bit(inst.bits, v);
            rx_set_bit(inst.bits, '_');
        } else if (e == 's' || e == 'S') {
            inst.op = RX_CLASS; inst.negated = (e == 'S');
            rx_set_bit(inst.bits, ' '); rx_set_bit(inst.bits, '\t');
            rx_set_bit(inst.bits, '\n'); rx_set_bit(inst.bits, '\r');
            rx_set_bit(inst.bits, 0x0b); rx_set_bit(inst.bits, 0x0c);
        } else if (e == 'n') {
            inst.op = RX_BYTE; inst.byte = '\n';
        } else if (e == 'r') {
            inst.op = RX_BYTE; inst.byte = '\r';
        } else if (e == 't') {
            inst.op = RX_BYTE; inst.byte = '\t';
        } else {
            inst.op = RX_BYTE; inst.byte = e;
        }
    } else if (b == '*' || b == '+' || b == '?' || b == ')' || b == '|') {
        return 0;
    } else {
        c->pos++; inst.op = RX_BYTE; inst.byte = b;
    }
    size_t id = rx_emit(c, inst);
    out->start = id;
    rx_frag_push(out, id, 1);
    return 1;
}

static int rx_parse_quant(RxComp *c, RxFrag *out) {
    if (!rx_parse_atom(c, out)) return 0;
    while (c->pos < c->len) {
        uint8_t q = c->pat[c->pos];
        if (q == '*' || q == '+' || q == '?') {
            c->pos++;
            RxInst sp;
            memset(&sp, 0, sizeof(sp));
            sp.op = RX_SPLIT;
            sp.out1 = out->start;
            size_t sid = rx_emit(c, sp);
            if (q == '*') {
                rx_patch(c, out, sid);
                free(out->outs);
                memset(out, 0, sizeof(*out));
                out->start = sid;
                rx_frag_push(out, sid, 2);
            } else if (q == '+') {
                rx_patch(c, out, sid);
                size_t st = out->start;
                free(out->outs);
                memset(out, 0, sizeof(*out));
                out->start = st;
                rx_frag_push(out, sid, 2);
            } else {
                out->start = sid;
                rx_frag_push(out, sid, 2);
            }
        } else {
            break;
        }
    }
    return 1;
}

static int rx_parse_concat(RxComp *c, RxFrag *out) {
    int has_acc = 0;
    memset(out, 0, sizeof(*out));
    while (c->pos < c->len && c->pat[c->pos] != '|' && c->pat[c->pos] != ')') {
        RxFrag atom;
        if (!rx_parse_quant(c, &atom)) {
            if (has_acc) free(out->outs);
            return 0;
        }
        if (!has_acc) {
            *out = atom;
            has_acc = 1;
        } else {
            rx_patch(c, out, atom.start);
            free(out->outs);
            out->outs = atom.outs;
            out->out_count = atom.out_count;
            out->out_cap = atom.out_cap;
        }
    }
    if (!has_acc) {
        RxInst j;
        memset(&j, 0, sizeof(j));
        j.op = RX_JUMP;
        size_t id = rx_emit(c, j);
        out->start = id;
        rx_frag_push(out, id, 1);
    }
    return 1;
}

static int rx_parse_alt(RxComp *c, RxFrag *out) {
    if (!rx_parse_concat(c, out)) return 0;
    while (c->pos < c->len && c->pat[c->pos] == '|') {
        c->pos++;
        RxFrag right;
        if (!rx_parse_concat(c, &right)) {
            free(out->outs);
            return 0;
        }
        RxInst sp;
        memset(&sp, 0, sizeof(sp));
        sp.op = RX_SPLIT;
        sp.out1 = out->start;
        sp.out2 = right.start;
        size_t sid = rx_emit(c, sp);
        out->start = sid;
        for (size_t i = 0; i < right.out_count; i++) {
            rx_frag_push(out, right.outs[i].idx, right.outs[i].field);
        }
        free(right.outs);
    }
    return 1;
}

static void rx_add_state(const RxInst *insts, size_t state, size_t pos, size_t text_len,
                         uint32_t gen, uint32_t *visited, size_t *stack,
                         size_t *out, size_t *out_len) {
    size_t sp = 0;
    stack[sp++] = state;
    while (sp > 0) {
        size_t s = stack[--sp];
        if (visited[s] == gen) continue;
        visited[s] = gen;
        switch (insts[s].op) {
            case RX_SPLIT:
                stack[sp++] = insts[s].out2;
                stack[sp++] = insts[s].out1;
                break;
            case RX_JUMP:
                stack[sp++] = insts[s].out1;
                break;
            case RX_START:
                if (pos == 0) stack[sp++] = insts[s].out1;
                break;
            case RX_END:
                if (pos == text_len) stack[sp++] = insts[s].out1;
                break;
            default:
                out[(*out_len)++] = s;
                break;
        }
    }
}

int sub_fast_regex_find(const uint8_t *pattern, size_t pat_len,
                        const uint8_t *text, size_t text_len,
                        size_t *out_start, size_t *out_end) {
    if ((!pattern && pat_len > 0) || (!text && text_len > 0)) return -1;
    RxComp c;
    memset(&c, 0, sizeof(c));
    c.pat = pattern;
    c.len = pat_len;
    RxFrag frag;
    if (!rx_parse_alt(&c, &frag) || c.pos != pat_len) {
        free(c.insts);
        return -1;
    }
    RxInst m;
    memset(&m, 0, sizeof(m));
    m.op = RX_MATCH;
    size_t mid = rx_emit(&c, m);
    rx_patch(&c, &frag, mid);
    size_t start_state = frag.start;
    free(frag.outs);

    size_t n = c.count;
    size_t   *cur     = malloc(n * sizeof(size_t));
    size_t   *nxt     = malloc(n * sizeof(size_t));
    size_t   *stack   = malloc((n * 2 + 4) * sizeof(size_t));
    uint32_t *visited = calloc(n, sizeof(uint32_t));
    uint32_t gen = 1;
    int result = 0;

    for (size_t start = 0; start <= text_len; start++) {
        size_t cur_len = 0;
        gen++;
        if (gen == 0) { memset(visited, 0, n * sizeof(uint32_t)); gen = 1; }
        rx_add_state(c.insts, start_state, start, text_len, gen, visited, stack, cur, &cur_len);

        int matched = 0;
        size_t best_end = start;
        for (size_t pos = start; pos <= text_len; pos++) {
            for (size_t i = 0; i < cur_len; i++) {
                if (c.insts[cur[i]].op == RX_MATCH) {
                    matched = 1;
                    best_end = pos;
                    break;
                }
            }
            if (pos == text_len || cur_len == 0) break;
            uint8_t ch = text[pos];
            gen++;
            if (gen == 0) { memset(visited, 0, n * sizeof(uint32_t)); gen = 1; }
            size_t nxt_len = 0;
            for (size_t i = 0; i < cur_len; i++) {
                const RxInst *in = &c.insts[cur[i]];
                if ((in->op == RX_BYTE && in->byte == ch) ||
                    (in->op == RX_ANY && ch != '\n') ||
                    (in->op == RX_CLASS && (rx_test_bit(in->bits, ch) ^ (in->negated != 0)))) {
                    rx_add_state(c.insts, in->out1, pos + 1, text_len, gen, visited, stack, nxt, &nxt_len);
                }
            }
            size_t *tmp = cur; cur = nxt; nxt = tmp;
            cur_len = nxt_len;
        }
        if (matched) {
            if (out_start) *out_start = start;
            if (out_end) *out_end = best_end;
            result = 1;
            break;
        }
    }

    free(cur);
    free(nxt);
    free(stack);
    free(visited);
    free(c.insts);
    return result;
}

int sub_fast_regex_match(const uint8_t *pattern, size_t pat_len,
                         const uint8_t *text, size_t text_len) {
    return sub_fast_regex_find(pattern, pat_len, text, text_len, NULL, NULL);
}

/* ---------- Numeric Vector & Matrix Math Kernels ---------- */

double sub_fast_vec_dot(const double *a, const double *b, size_t len) {
    if (!a || !b || len == 0) return 0.0;
    double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
    size_t i = 0;
    while (i + 4 <= len) {
        s0 += a[i] * b[i];
        s1 += a[i + 1] * b[i + 1];
        s2 += a[i + 2] * b[i + 2];
        s3 += a[i + 3] * b[i + 3];
        i += 4;
    }
    double sum = (s0 + s1) + (s2 + s3);
    while (i < len) { sum += a[i] * b[i]; i++; }
    return sum;
}

double sub_fast_vec_norm(const double *a, size_t len) {
    if (!a || len == 0) return 0.0;
    double max_abs = 0.0;
    for (size_t i = 0; i < len; i++) {
        double ax = fabs(a[i]);
        if (ax > max_abs) max_abs = ax;
    }
    if (max_abs == 0.0 || !isfinite(max_abs)) return max_abs;
    double inv = 1.0 / max_abs;
    double acc = 0.0;
    for (size_t i = 0; i < len; i++) {
        double sc = a[i] * inv;
        acc += sc * sc;
    }
    return max_abs * sqrt(acc);
}

double sub_fast_vec_cosine(const double *a, const double *b, size_t len) {
    if (!a || !b || len == 0) return 0.0;
    double dot = sub_fast_vec_dot(a, b, len);
    double denom = sub_fast_vec_norm(a, len) * sub_fast_vec_norm(b, len);
    return denom == 0.0 ? 0.0 : dot / denom;
}

void sub_fast_vec_softmax(const double *src, double *dst, size_t len) {
    if (!src || !dst || len == 0) return;
    double max_v = src[0];
    for (size_t i = 1; i < len; i++) if (src[i] > max_v) max_v = src[i];
    double sum = 0.0;
    for (size_t i = 0; i < len; i++) {
        double e = exp(src[i] - max_v);
        dst[i] = e;
        sum += e;
    }
    if (sum > 0.0) {
        double inv = 1.0 / sum;
        for (size_t i = 0; i < len; i++) dst[i] *= inv;
    }
}

void sub_fast_vec_stats(const double *a, size_t len, SubFastVecStats *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!a || len == 0) return;
    double mn = a[0], mx = a[0], sum = 0.0, mean = 0.0, m2 = 0.0;
    for (size_t i = 0; i < len; i++) {
        double x = a[i];
        if (x < mn) mn = x;
        if (x > mx) mx = x;
        sum += x;
        double delta = x - mean;
        mean += delta / (double)(i + 1);
        double delta2 = x - mean;
        m2 += delta * delta2;
    }
    double var = m2 / (double)len;
    out->min = mn;
    out->max = mx;
    out->sum = sum;
    out->mean = mean;
    out->stddev = var > 0.0 ? sqrt(var) : 0.0;
    out->count = len;
}

void sub_fast_matmul(const double *a, const double *b, double *c,
                     size_t m, size_t k, size_t n) {
    if (!a || !b || !c || m == 0 || k == 0 || n == 0) return;
    memset(c, 0, m * n * sizeof(double));
    for (size_t i = 0; i < m; i++) {
        const double *arow = a + i * k;
        double *crow = c + i * n;
        for (size_t p = 0; p < k; p++) {
            double aip = arow[p];
            if (aip == 0.0) continue;
            const double *brow = b + p * n;
            for (size_t j = 0; j < n; j++) {
                crow[j] += aip * brow[j];
            }
        }
    }
}

/* ---------- O(1) Arena String Interner ---------- */

struct SubFastInterner {
    SubFastMap *map;
    uint8_t   **strs;
    size_t     *lens;
    size_t      count;
    size_t      cap;
};

SubFastInterner *sub_fast_intern_new(uint32_t initial_cap) {
    SubFastInterner *it = calloc(1, sizeof(SubFastInterner));
    if (!it) return NULL;
    it->map = sub_fast_map_new(initial_cap);
    if (!it->map) { free(it); return NULL; }
    return it;
}

void sub_fast_intern_free(SubFastInterner *intern) {
    if (!intern) return;
    sub_fast_map_free(intern->map);
    for (size_t i = 0; i < intern->count; i++) free(intern->strs[i]);
    free(intern->strs);
    free(intern->lens);
    free(intern);
}

uint32_t sub_fast_intern_put(SubFastInterner *intern, const uint8_t *s, size_t len) {
    if (!intern || (!s && len > 0)) return UINT32_MAX;
    uint64_t h = sub_fast_hash64(s, len);
    int32_t existing = sub_fast_map_get(intern->map, s, len, h);
    if (existing >= 0) return (uint32_t)existing;
    if (intern->count >= intern->cap) {
        size_t ncap = intern->cap ? intern->cap * 2 : 16;
        uint8_t **ns = realloc(intern->strs, ncap * sizeof(uint8_t *));
        size_t   *nl = realloc(intern->lens, ncap * sizeof(size_t));
        if (!ns || !nl) {
            if (ns) intern->strs = ns;
            if (nl) intern->lens = nl;
            return UINT32_MAX;
        }
        intern->strs = ns;
        intern->lens = nl;
        intern->cap = ncap;
    }
    uint8_t *copy = malloc(len + 1);
    if (!copy) return UINT32_MAX;
    if (len > 0) memcpy(copy, s, len);
    copy[len] = 0;
    uint32_t id = (uint32_t)intern->count++;
    intern->strs[id] = copy;
    intern->lens[id] = len;
    sub_fast_map_insert(intern->map, copy, len, h, (int32_t)id);
    return id;
}

const uint8_t *sub_fast_intern_get(const SubFastInterner *intern, uint32_t id, size_t *out_len) {
    if (!intern || id >= intern->count) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    if (out_len) *out_len = intern->lens[id];
    return intern->strs[id];
}

size_t sub_fast_intern_len(const SubFastInterner *intern) {
    return intern ? intern->count : 0;
}
