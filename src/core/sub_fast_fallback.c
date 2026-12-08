/* ============================================================
   SUB Fast Native Kernels - Portable C11 Fallback

   Compiled automatically when Cargo/Rust is not enabled so `make`
   continues to build with zero external dependencies on every
   platform. When `make USE_RUST=1` (or auto-detected `cargo`) is
   used, this file is replaced at link time by rust/sub_fast/
   target/release/libsub_fast.a with the exact same C ABI.
   ============================================================ */

#include "sub_fast.h"

#include <stdlib.h>
#include <string.h>

const char *sub_fast_backend_name(void) {
    return "c";
}

uint64_t sub_fast_hash64(const uint8_t *data, size_t len) {
    uint64_t h = 0xcbf29ce484222325ULL;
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

/* ---------- Open-Addressed Hash Index ---------- */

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

/* ---------- Streaming Zero-Allocation SHA-256 ---------- */

static inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32 - n));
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

int sub_fast_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]) {
    if (!out_hex || (!data && len > 0)) return -1;
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    size_t off = 0;
    while (off + 64 <= len) {
        sha256_compress_block(h, data + off);
        off += 64;
    }
    size_t rem = len - off;
    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    if (rem > 0) memcpy(tail, data + off, rem);
    tail[rem] = 0x80;
    size_t pad_len = (rem < 56) ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8ULL;
    for (int i = 0; i < 8; i++) {
        tail[pad_len - 1 - (size_t)i] = (uint8_t)(bits >> (i * 8));
    }
    sha256_compress_block(h, tail);
    if (pad_len == 128) sha256_compress_block(h, tail + 64);

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 8; j++) {
            out_hex[i * 8 + j] = hex[(h[i] >> (28 - j * 4)) & 0x0fu];
        }
    }
    out_hex[64] = '\0';
    return 0;
}

/* ---------- Fast Substring Search & Numeric Sorts ---------- */

int64_t sub_fast_find_bytes(const uint8_t *haystack, size_t haystack_len,
                            const uint8_t *needle, size_t needle_len) {
    if (needle_len == 0) return 0;
    if (!haystack || !needle || needle_len > haystack_len) return -1;
    uint8_t first = needle[0];
    if (needle_len == 1) {
        const uint8_t *p = memchr(haystack, first, haystack_len);
        return p ? (int64_t)(p - haystack) : -1;
    }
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
