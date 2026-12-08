//! Rust runtime components for the SUB programming language.
//!
//! Built directly from `Cargo.toml` at the repository root and linked into
//! `sub`, `subc`, and `subi` via the C ABI declared in `src/include/sub_runtime.h`.

pub mod bytes;
pub mod map;
pub mod sha256;

use std::ffi::c_char;
use std::slice;

use map::SubFastMap as FastMapInner;

/// Opaque handle matching `typedef struct SubFastMap SubFastMap;` in C.
#[repr(C)]
pub struct SubFastMap {
    _opaque: [u8; 0],
}

static BACKEND_NAME: &[u8] = b"rust\0";

#[no_mangle]
pub extern "C" fn sub_fast_backend_name() -> *const c_char {
    BACKEND_NAME.as_ptr() as *const c_char
}

#[no_mangle]
pub extern "C" fn sub_fast_hash64(data: *const u8, len: usize) -> u64 {
    let bytes: &[u8] = if len == 0 || data.is_null() {
        &[]
    } else {
        unsafe { slice::from_raw_parts(data, len) }
    };
    map::hash64(bytes)
}

#[no_mangle]
pub extern "C" fn sub_fast_map_new(initial_cap: u32) -> *mut SubFastMap {
    let inner = Box::new(FastMapInner::with_capacity(initial_cap as usize));
    Box::into_raw(inner) as *mut SubFastMap
}

#[no_mangle]
pub extern "C" fn sub_fast_map_free(m: *mut SubFastMap) {
    if !m.is_null() {
        unsafe {
            drop(Box::from_raw(m as *mut FastMapInner));
        }
    }
}

#[no_mangle]
pub extern "C" fn sub_fast_map_get(
    m: *const SubFastMap,
    key: *const u8,
    key_len: usize,
    hash: u64,
) -> i32 {
    if m.is_null() || (key.is_null() && key_len > 0) {
        return -1;
    }
    let key_bytes: &[u8] = if key_len == 0 {
        &[]
    } else {
        unsafe { slice::from_raw_parts(key, key_len) }
    };
    let inner = unsafe { &*(m as *const FastMapInner) };
    inner.get(key_bytes, hash)
}

#[no_mangle]
pub extern "C" fn sub_fast_map_insert(
    m: *mut SubFastMap,
    key: *const u8,
    key_len: usize,
    hash: u64,
    index: i32,
) {
    if m.is_null() || (key.is_null() && key_len > 0) {
        return;
    }
    let key_bytes: &[u8] = if key_len == 0 {
        &[]
    } else {
        unsafe { slice::from_raw_parts(key, key_len) }
    };
    let inner = unsafe { &mut *(m as *mut FastMapInner) };
    inner.insert(key_bytes, hash, index);
}

#[no_mangle]
pub extern "C" fn sub_fast_sha256_hex(
    data: *const u8,
    len: usize,
    out_hex: *mut c_char,
) -> i32 {
    if out_hex.is_null() || (data.is_null() && len > 0) {
        return -1;
    }
    let bytes: &[u8] = if len == 0 {
        &[]
    } else {
        unsafe { slice::from_raw_parts(data, len) }
    };
    let out: &mut [u8; 65] = unsafe { &mut *(out_hex as *mut [u8; 65]) };
    sha256::sha256_hex_into(bytes, out);
    0
}

#[no_mangle]
pub extern "C" fn sub_fast_find_bytes(
    haystack: *const u8,
    haystack_len: usize,
    needle: *const u8,
    needle_len: usize,
) -> i64 {
    if needle_len == 0 {
        return 0;
    }
    if haystack.is_null() || needle.is_null() || needle_len > haystack_len {
        return -1;
    }
    let h = unsafe { slice::from_raw_parts(haystack, haystack_len) };
    let n = unsafe { slice::from_raw_parts(needle, needle_len) };
    bytes::find_bytes(h, n)
}

#[no_mangle]
pub extern "C" fn sub_fast_sort_i64(data: *mut i64, len: usize) {
    if data.is_null() || len <= 1 {
        return;
    }
    let s = unsafe { slice::from_raw_parts_mut(data, len) };
    bytes::sort_i64(s);
}

#[no_mangle]
pub extern "C" fn sub_fast_sort_f64(data: *mut f64, len: usize) {
    if data.is_null() || len <= 1 {
        return;
    }
    let s = unsafe { slice::from_raw_parts_mut(data, len) };
    bytes::sort_f64(s);
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ffi::CStr;

    #[test]
    fn backend_reports_rust() {
        let name = unsafe { CStr::from_ptr(sub_fast_backend_name()) };
        assert_eq!(name.to_str().unwrap(), "rust");
    }

    #[test]
    fn sha256_matches_nist_vectors() {
        let mut out = [0u8; 65];
        sha256::sha256_hex_into(b"", &mut out);
        assert_eq!(
            &out[..64],
            b"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
        );

        sha256::sha256_hex_into(b"abc", &mut out);
        assert_eq!(
            &out[..64],
            b"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        );

        let long = b"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        sha256::sha256_hex_into(long, &mut out);
        assert_eq!(
            &out[..64],
            b"248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"
        );
    }

    #[test]
    fn hash_map_handles_growth_and_updates() {
        let m = sub_fast_map_new(16);
        assert!(!m.is_null());
        for i in 0..2000i32 {
            let k = format!("key_{i}");
            let b = k.as_bytes();
            let h = sub_fast_hash64(b.as_ptr(), b.len());
            sub_fast_map_insert(m, b.as_ptr(), b.len(), h, i);
        }
        for i in 0..2000i32 {
            let k = format!("key_{i}");
            let b = k.as_bytes();
            let h = sub_fast_hash64(b.as_ptr(), b.len());
            assert_eq!(sub_fast_map_get(m, b.as_ptr(), b.len(), h), i);
        }
        let k42 = b"key_42";
        let h42 = sub_fast_hash64(k42.as_ptr(), k42.len());
        sub_fast_map_insert(m, k42.as_ptr(), k42.len(), h42, 9999);
        assert_eq!(sub_fast_map_get(m, k42.as_ptr(), k42.len(), h42), 9999);
        let miss = b"missing";
        let hmiss = sub_fast_hash64(miss.as_ptr(), miss.len());
        assert_eq!(sub_fast_map_get(m, miss.as_ptr(), miss.len(), hmiss), -1);
        sub_fast_map_free(m);
    }

    #[test]
    fn find_bytes_and_numeric_sorts() {
        let hay = b"hello sub language fast rust kernel";
        let needle = b"rust";
        assert_eq!(
            sub_fast_find_bytes(hay.as_ptr(), hay.len(), needle.as_ptr(), needle.len()),
            24
        );
        assert_eq!(
            sub_fast_find_bytes(hay.as_ptr(), hay.len(), b"zzz".as_ptr(), 3),
            -1
        );

        let mut ints = [42i64, -7, 100, 0, 42, -999, 13];
        sub_fast_sort_i64(ints.as_mut_ptr(), ints.len());
        assert_eq!(ints, [-999, -7, 0, 13, 42, 42, 100]);

        let mut floats = [3.5f64, -1.25, 0.0, 2.0, -1.25];
        sub_fast_sort_f64(floats.as_mut_ptr(), floats.len());
        assert_eq!(floats, [-1.25, -1.25, 0.0, 2.0, 3.5]);
    }
}
