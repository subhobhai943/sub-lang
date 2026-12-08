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

typedef struct SubFastMap SubFastMap;

/* Returns "rust" when linked with libsub_fast.a, or "c" for the C fallback. */
const char *sub_fast_backend_name(void);

/* Fast 64-bit string/byte hash (FNV-1a + avalanche finalizer). */
uint64_t sub_fast_hash64(const uint8_t *data, size_t len);

/* Open-addressed O(1) string -> int32 slot index map for large SubObjects. */
SubFastMap *sub_fast_map_new(uint32_t initial_cap);
void        sub_fast_map_free(SubFastMap *map);
int32_t     sub_fast_map_get(const SubFastMap *map, const uint8_t *key,
                             size_t key_len, uint64_t hash);
void        sub_fast_map_insert(SubFastMap *map, const uint8_t *key,
                                size_t key_len, uint64_t hash, int32_t index);

/* Streaming zero-allocation SHA-256 returning 64 lowercase hex chars + NUL.
   Returns 0 on success, non-zero on invalid pointers. */
int sub_fast_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]);

/* Fast substring search returning byte offset >= 0, or -1 if not found. */
int64_t sub_fast_find_bytes(const uint8_t *haystack, size_t haystack_len,
                            const uint8_t *needle, size_t needle_len);

/* In-place fast sorting for numeric arrays (O(N log N) worst-case). */
void sub_fast_sort_i64(int64_t *data, size_t len);
void sub_fast_sort_f64(double *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* SUB_FAST_H */
