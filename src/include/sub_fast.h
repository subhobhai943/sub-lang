/* ============================================================
   SUB Fast Native Runtime ABI (Rust src/runtime + C11 Fallback)

   Implemented in Rust in src/runtime/ (Cargo.toml at repo
   root, built into target/release/libsub_runtime.a) whenever
   `cargo` is available or `make USE_RUST=1` is passed, with an
   ABI-identical C11 fallback in src/core/sub_fast_fallback.c
   for C-only environments.
   ============================================================ */

#ifndef SUB_FAST_H
#define SUB_FAST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SUB_FAST_ABI_VERSION 2

typedef struct SubFastMap      SubFastMap;
typedef struct SubFastSha256   SubFastSha256;
typedef struct SubFastInterner SubFastInterner;

/* ---------- Runtime Metadata ---------- */

/* Returns "rust" when linked with libsub_runtime.a, or "c" for the C fallback. */
const char *sub_fast_backend_name(void);

/* Returns ABI version (SUB_FAST_ABI_VERSION) and comma-separated module list. */
uint32_t    sub_fast_abi_version(void);
const char *sub_fast_modules_list(void);

/* ---------- Hashing & Open-Addressed Map ---------- */

/* Fast 64-bit string/byte hash (FNV-1a + Murmur3 avalanche finalizer). */
uint64_t sub_fast_hash64(const uint8_t *data, size_t len);
uint64_t sub_fast_hash64_seeded(uint64_t seed, const uint8_t *data, size_t len);

/* Open-addressed O(1) string -> int32 slot index map for large SubObjects. */
SubFastMap *sub_fast_map_new(uint32_t initial_cap);
void        sub_fast_map_free(SubFastMap *map);
int32_t     sub_fast_map_get(const SubFastMap *map, const uint8_t *key,
                             size_t key_len, uint64_t hash);
void        sub_fast_map_insert(SubFastMap *map, const uint8_t *key,
                                size_t key_len, uint64_t hash, int32_t index);
int32_t     sub_fast_map_remove(SubFastMap *map, const uint8_t *key,
                                size_t key_len, uint64_t hash);
size_t      sub_fast_map_len(const SubFastMap *map);
void        sub_fast_map_clear(SubFastMap *map);

/* ---------- Cryptography (SHA-256, Streaming SHA-256, HMAC-SHA256) ---------- */

/* Streaming zero-allocation SHA-256 returning 64 lowercase hex chars + NUL.
   Returns 0 on success, non-zero on invalid pointers. */
int sub_fast_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]);

/* Incremental streaming SHA-256 hasher. */
SubFastSha256 *sub_fast_sha256_new(void);
void           sub_fast_sha256_update(SubFastSha256 *ctx, const uint8_t *data, size_t len);
int            sub_fast_sha256_final_hex(SubFastSha256 *ctx, char out_hex[65]);
void           sub_fast_sha256_free(SubFastSha256 *ctx);

/* RFC 2104 HMAC-SHA256 returning 64 lowercase hex chars + NUL. */
int sub_fast_hmac_sha256_hex(const uint8_t *key, size_t key_len,
                             const uint8_t *msg, size_t msg_len,
                             char out_hex[65]);

/* Constant-time byte slice comparison (returns 1 if equal, 0 otherwise). */
int sub_fast_ct_eq(const uint8_t *a, size_t a_len,
                   const uint8_t *b, size_t b_len);

/* ---------- Byte Search, Replace & Sorting ---------- */

/* Fast substring search (Boyer-Moore-Horspool) returning byte offset >= 0, or -1. */
int64_t sub_fast_find_bytes(const uint8_t *haystack, size_t haystack_len,
                            const uint8_t *needle, size_t needle_len);
int64_t sub_fast_rfind_bytes(const uint8_t *haystack, size_t haystack_len,
                             const uint8_t *needle, size_t needle_len);
size_t  sub_fast_count_bytes(const uint8_t *haystack, size_t haystack_len,
                             const uint8_t *needle, size_t needle_len);

/* Single-pass byte replacement into caller-provided buffer.
   If out == NULL, returns exact required byte length (excluding NUL).
   Returns written length >= 0 on success, or -1 if out_cap is too small. */
int64_t sub_fast_replace_bytes(const uint8_t *src, size_t src_len,
                               const uint8_t *pat, size_t pat_len,
                               const uint8_t *rep, size_t rep_len,
                               uint8_t *out, size_t out_cap);

/* In-place fast sorting (O(N log N) worst-case). */
void sub_fast_sort_i64(int64_t *data, size_t len);
void sub_fast_sort_f64(double *data, size_t len);

/* Sorts index array `indices[0..count]` lexicographically by `strs[idx][0..lens[idx]]`. */
void sub_fast_sort_str_indices(const uint8_t *const *strs, const size_t *lens,
                               size_t count, size_t *indices);

/* ---------- Codecs (Base64, Hex, URL) ---------- */

/* Returns required/written byte length >= 0, or -1 on invalid input / small buffer.
   When out == NULL, returns exact required output length (excluding NUL). */
int64_t sub_fast_base64_encode(const uint8_t *src, size_t src_len,
                               uint8_t *out, size_t out_cap);
int64_t sub_fast_base64_decode(const uint8_t *src, size_t src_len,
                               uint8_t *out, size_t out_cap);
int64_t sub_fast_hex_encode(const uint8_t *src, size_t src_len,
                            uint8_t *out, size_t out_cap);
int64_t sub_fast_hex_decode(const uint8_t *src, size_t src_len,
                            uint8_t *out, size_t out_cap);
int64_t sub_fast_url_encode(const uint8_t *src, size_t src_len,
                            uint8_t *out, size_t out_cap);
int64_t sub_fast_url_decode(const uint8_t *src, size_t src_len,
                            uint8_t *out, size_t out_cap);

/* ---------- RFC 8259 JSON Validation & Escaping ---------- */

/* Returns 1 if valid RFC 8259 JSON, 0 if invalid.
   If out_err_pos != NULL and invalid, writes byte offset of the first error. */
int sub_fast_json_validate(const uint8_t *src, size_t src_len, size_t *out_err_pos);

/* Escapes raw bytes as JSON string contents (without outer quotes).
   When out == NULL, returns exact required length. */
int64_t sub_fast_json_escape(const uint8_t *src, size_t src_len,
                             uint8_t *out, size_t out_cap);

/* ---------- HTTP/1.1 Zero-Copy Head Parser ---------- */

typedef struct {
    uint32_t method_off, method_len;
    uint32_t path_off, path_len;
    uint32_t query_off, query_len;
    uint32_t version_minor;
    uint32_t header_end;      /* byte offset immediately after \r\n\r\n or \n\n */
    int64_t  content_length;  /* >= 0 if Content-Length present, -1 otherwise */
    uint32_t header_count;
} SubFastHttpHead;

typedef struct {
    uint32_t name_off, name_len;
    uint32_t value_off, value_len;
} SubFastHttpHeader;

/* Parses HTTP/1.1 request head into offsets within `buf[0..len]`.
   Returns 1 on complete valid head, 0 if incomplete (need more bytes), -1 on malformed. */
int sub_fast_http_parse_head(const uint8_t *buf, size_t len,
                             SubFastHttpHead *out_head,
                             SubFastHttpHeader *out_headers,
                             size_t max_headers);

/* ---------- Linear-Time Thompson NFA Regex Engine ---------- */

/* Returns 1 if pattern matches anywhere in text, 0 if no match, -1 on invalid pattern. */
int sub_fast_regex_match(const uint8_t *pattern, size_t pat_len,
                         const uint8_t *text, size_t text_len);

/* Finds first leftmost match of pattern in text.
   Returns 1 (with out_start/out_end set), 0 if no match, -1 on invalid pattern. */
int sub_fast_regex_find(const uint8_t *pattern, size_t pat_len,
                        const uint8_t *text, size_t text_len,
                        size_t *out_start, size_t *out_end);

/* ---------- Numeric Vector & Matrix Math Kernels ---------- */

double sub_fast_vec_dot(const double *a, const double *b, size_t len);
double sub_fast_vec_norm(const double *a, size_t len);
double sub_fast_vec_cosine(const double *a, const double *b, size_t len);
void   sub_fast_vec_softmax(const double *src, double *dst, size_t len);

typedef struct {
    double min;
    double max;
    double sum;
    double mean;
    double stddev;
    size_t count;
} SubFastVecStats;

void sub_fast_vec_stats(const double *a, size_t len, SubFastVecStats *out);

/* Row-major dense matrix multiply: C[m x n] = A[m x k] * B[k x n]. */
void sub_fast_matmul(const double *a, const double *b, double *c,
                     size_t m, size_t k, size_t n);

/* ---------- O(1) Arena String Interner ---------- */

SubFastInterner *sub_fast_intern_new(uint32_t initial_cap);
void             sub_fast_intern_free(SubFastInterner *intern);
uint32_t         sub_fast_intern_put(SubFastInterner *intern, const uint8_t *s, size_t len);
const uint8_t   *sub_fast_intern_get(const SubFastInterner *intern, uint32_t id, size_t *out_len);
size_t           sub_fast_intern_len(const SubFastInterner *intern);

#ifdef __cplusplus
}
#endif

#endif /* SUB_FAST_H */
