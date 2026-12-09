//! Rust runtime components for the SUB programming language.
//!
//! Built directly from `Cargo.toml` at the repository root and linked into
//! `sub`, `subc`, and `subi` via the C ABI declared in `src/include/sub_fast.h`.

pub mod bytes;
pub mod codec;
pub mod http;
pub mod intern;
pub mod json;
pub mod map;
pub mod math;
pub mod regex;
pub mod sha256;

use std::ffi::c_char;
use std::slice;

use http::{HttpHead, HttpHeader, ParseStatus};
use intern::SubInterner;
use map::SubFastMap as FastMapInner;
use math::VecStats;
use sha256::Sha256Hasher;

/// Opaque C ABI handle for SubFastMap.
#[repr(C)]
pub struct SubFastMap {
    _opaque: [u8; 0],
}

/// Opaque C ABI handle for streaming SubFastSha256.
#[repr(C)]
pub struct SubFastSha256 {
    _opaque: [u8; 0],
}

/// Opaque C ABI handle for SubFastInterner.
#[repr(C)]
pub struct SubFastInterner {
    _opaque: [u8; 0],
}

static BACKEND_NAME: &[u8] = b"rust\0";
static MODULES_LIST: &[u8] = b"map,sha256,hmac,bytes,codec,json,http,regex,math,intern\0";

#[inline]
unsafe fn slice_from_raw<'a>(ptr: *const u8, len: usize) -> &'a [u8] {
    if len == 0 || ptr.is_null() {
        &[]
    } else {
        slice::from_raw_parts(ptr, len)
    }
}

#[inline]
unsafe fn slice_from_raw_mut<'a>(ptr: *mut u8, len: usize) -> Option<&'a mut [u8]> {
    if ptr.is_null() {
        None
    } else if len == 0 {
        Some(&mut [])
    } else {
        Some(slice::from_raw_parts_mut(ptr, len))
    }
}

/* ---------- Runtime Metadata ---------- */

#[no_mangle]
pub extern "C" fn sub_fast_backend_name() -> *const c_char {
    BACKEND_NAME.as_ptr() as *const c_char
}

#[no_mangle]
pub extern "C" fn sub_fast_abi_version() -> u32 {
    2
}

#[no_mangle]
pub extern "C" fn sub_fast_modules_list() -> *const c_char {
    MODULES_LIST.as_ptr() as *const c_char
}

/* ---------- Hashing & Open-Addressed Map ---------- */

#[no_mangle]
pub extern "C" fn sub_fast_hash64(data: *const u8, len: usize) -> u64 {
    let s = unsafe { slice_from_raw(data, len) };
    map::hash64(s)
}

#[no_mangle]
pub extern "C" fn sub_fast_hash64_seeded(seed: u64, data: *const u8, len: usize) -> u64 {
    let s = unsafe { slice_from_raw(data, len) };
    map::hash64_seeded(seed, s)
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
    let key_bytes = unsafe { slice_from_raw(key, key_len) };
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
    let key_bytes = unsafe { slice_from_raw(key, key_len) };
    let inner = unsafe { &mut *(m as *mut FastMapInner) };
    inner.insert(key_bytes, hash, index);
}

#[no_mangle]
pub extern "C" fn sub_fast_map_remove(
    m: *mut SubFastMap,
    key: *const u8,
    key_len: usize,
    hash: u64,
) -> i32 {
    if m.is_null() || (key.is_null() && key_len > 0) {
        return -1;
    }
    let key_bytes = unsafe { slice_from_raw(key, key_len) };
    let inner = unsafe { &mut *(m as *mut FastMapInner) };
    inner.remove(key_bytes, hash)
}

#[no_mangle]
pub extern "C" fn sub_fast_map_len(m: *const SubFastMap) -> usize {
    if m.is_null() {
        return 0;
    }
    let inner = unsafe { &*(m as *const FastMapInner) };
    inner.len()
}

#[no_mangle]
pub extern "C" fn sub_fast_map_clear(m: *mut SubFastMap) {
    if !m.is_null() {
        let inner = unsafe { &mut *(m as *mut FastMapInner) };
        inner.clear();
    }
}

/* ---------- Cryptography (SHA-256, Streaming SHA-256, HMAC-SHA256) ---------- */

#[no_mangle]
pub extern "C" fn sub_fast_sha256_hex(
    data: *const u8,
    len: usize,
    out_hex: *mut c_char,
) -> i32 {
    if out_hex.is_null() || (data.is_null() && len > 0) {
        return -1;
    }
    let s = unsafe { slice_from_raw(data, len) };
    let out: &mut [u8; 65] = unsafe { &mut *(out_hex as *mut [u8; 65]) };
    sha256::sha256_hex_into(s, out);
    0
}

#[no_mangle]
pub extern "C" fn sub_fast_sha256_new() -> *mut SubFastSha256 {
    let ctx = Box::new(Sha256Hasher::new());
    Box::into_raw(ctx) as *mut SubFastSha256
}

#[no_mangle]
pub extern "C" fn sub_fast_sha256_update(
    ctx: *mut SubFastSha256,
    data: *const u8,
    len: usize,
) {
    if ctx.is_null() || (data.is_null() && len > 0) {
        return;
    }
    let inner = unsafe { &mut *(ctx as *mut Sha256Hasher) };
    let s = unsafe { slice_from_raw(data, len) };
    inner.update(s);
}

#[no_mangle]
pub extern "C" fn sub_fast_sha256_final_hex(
    ctx: *mut SubFastSha256,
    out_hex: *mut c_char,
) -> i32 {
    if ctx.is_null() || out_hex.is_null() {
        return -1;
    }
    let inner = unsafe { &*(ctx as *const Sha256Hasher) };
    let out: &mut [u8; 65] = unsafe { &mut *(out_hex as *mut [u8; 65]) };
    inner.finalize_hex_into(out);
    0
}

#[no_mangle]
pub extern "C" fn sub_fast_sha256_free(ctx: *mut SubFastSha256) {
    if !ctx.is_null() {
        unsafe {
            drop(Box::from_raw(ctx as *mut Sha256Hasher));
        }
    }
}

#[no_mangle]
pub extern "C" fn sub_fast_hmac_sha256_hex(
    key: *const u8,
    key_len: usize,
    msg: *const u8,
    msg_len: usize,
    out_hex: *mut c_char,
) -> i32 {
    if out_hex.is_null() || (key.is_null() && key_len > 0) || (msg.is_null() && msg_len > 0) {
        return -1;
    }
    let k = unsafe { slice_from_raw(key, key_len) };
    let m = unsafe { slice_from_raw(msg, msg_len) };
    let out: &mut [u8; 65] = unsafe { &mut *(out_hex as *mut [u8; 65]) };
    sha256::hmac_sha256_hex_into(k, m, out);
    0
}

#[no_mangle]
pub extern "C" fn sub_fast_ct_eq(
    a: *const u8,
    a_len: usize,
    b: *const u8,
    b_len: usize,
) -> i32 {
    if (a.is_null() && a_len > 0) || (b.is_null() && b_len > 0) {
        return 0;
    }
    let sa = unsafe { slice_from_raw(a, a_len) };
    let sb = unsafe { slice_from_raw(b, b_len) };
    if sha256::ct_eq(sa, sb) {
        1
    } else {
        0
    }
}

/* ---------- Byte Search, Replace & Sorting ---------- */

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
    let h = unsafe { slice_from_raw(haystack, haystack_len) };
    let n = unsafe { slice_from_raw(needle, needle_len) };
    bytes::find_bytes(h, n)
}

#[no_mangle]
pub extern "C" fn sub_fast_rfind_bytes(
    haystack: *const u8,
    haystack_len: usize,
    needle: *const u8,
    needle_len: usize,
) -> i64 {
    if needle_len == 0 {
        return haystack_len as i64;
    }
    if haystack.is_null() || needle.is_null() || needle_len > haystack_len {
        return -1;
    }
    let h = unsafe { slice_from_raw(haystack, haystack_len) };
    let n = unsafe { slice_from_raw(needle, needle_len) };
    bytes::rfind_bytes(h, n)
}

#[no_mangle]
pub extern "C" fn sub_fast_count_bytes(
    haystack: *const u8,
    haystack_len: usize,
    needle: *const u8,
    needle_len: usize,
) -> usize {
    if needle_len == 0 || haystack.is_null() || needle.is_null() || needle_len > haystack_len {
        return 0;
    }
    let h = unsafe { slice_from_raw(haystack, haystack_len) };
    let n = unsafe { slice_from_raw(needle, needle_len) };
    bytes::count_bytes(h, n)
}

#[no_mangle]
pub extern "C" fn sub_fast_replace_bytes(
    src: *const u8,
    src_len: usize,
    pat: *const u8,
    pat_len: usize,
    rep: *const u8,
    rep_len: usize,
    out: *mut u8,
    out_cap: usize,
) -> i64 {
    if (src.is_null() && src_len > 0)
        || (pat.is_null() && pat_len > 0)
        || (rep.is_null() && rep_len > 0)
    {
        return -1;
    }
    let s = unsafe { slice_from_raw(src, src_len) };
    let p = unsafe { slice_from_raw(pat, pat_len) };
    let r = unsafe { slice_from_raw(rep, rep_len) };
    let o = unsafe { slice_from_raw_mut(out, out_cap) };
    match bytes::replace_bytes(s, p, r, o) {
        Some(n) => n as i64,
        None => -1,
    }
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

#[no_mangle]
pub extern "C" fn sub_fast_sort_str_indices(
    strs: *const *const u8,
    lens: *const usize,
    count: usize,
    indices: *mut usize,
) {
    if strs.is_null() || lens.is_null() || indices.is_null() || count <= 1 {
        return;
    }
    let ptrs = unsafe { slice::from_raw_parts(strs, count) };
    let lengths = unsafe { slice::from_raw_parts(lens, count) };
    let idx = unsafe { slice::from_raw_parts_mut(indices, count) };
    let mut slices: Vec<&[u8]> = Vec::with_capacity(count);
    for i in 0..count {
        slices.push(unsafe { slice_from_raw(ptrs[i], lengths[i]) });
    }
    bytes::sort_str_indices(&slices, idx);
}

/* ---------- Codecs (Base64, Hex, URL) ---------- */

#[no_mangle]
pub extern "C" fn sub_fast_base64_encode(
    src: *const u8,
    src_len: usize,
    out: *mut u8,
    out_cap: usize,
) -> i64 {
    if src.is_null() && src_len > 0 {
        return -1;
    }
    let s = unsafe { slice_from_raw(src, src_len) };
    let o = unsafe { slice_from_raw_mut(out, out_cap) };
    match codec::base64_encode(s, o) {
        Some(n) => n as i64,
        None => -1,
    }
}

#[no_mangle]
pub extern "C" fn sub_fast_base64_decode(
    src: *const u8,
    src_len: usize,
    out: *mut u8,
    out_cap: usize,
) -> i64 {
    if src.is_null() && src_len > 0 {
        return -1;
    }
    let s = unsafe { slice_from_raw(src, src_len) };
    let o = unsafe { slice_from_raw_mut(out, out_cap) };
    match codec::base64_decode(s, o) {
        Some(n) => n as i64,
        None => -1,
    }
}

#[no_mangle]
pub extern "C" fn sub_fast_hex_encode(
    src: *const u8,
    src_len: usize,
    out: *mut u8,
    out_cap: usize,
) -> i64 {
    if src.is_null() && src_len > 0 {
        return -1;
    }
    let s = unsafe { slice_from_raw(src, src_len) };
    let o = unsafe { slice_from_raw_mut(out, out_cap) };
    match codec::hex_encode(s, o) {
        Some(n) => n as i64,
        None => -1,
    }
}

#[no_mangle]
pub extern "C" fn sub_fast_hex_decode(
    src: *const u8,
    src_len: usize,
    out: *mut u8,
    out_cap: usize,
) -> i64 {
    if src.is_null() && src_len > 0 {
        return -1;
    }
    let s = unsafe { slice_from_raw(src, src_len) };
    let o = unsafe { slice_from_raw_mut(out, out_cap) };
    match codec::hex_decode(s, o) {
        Some(n) => n as i64,
        None => -1,
    }
}

#[no_mangle]
pub extern "C" fn sub_fast_url_encode(
    src: *const u8,
    src_len: usize,
    out: *mut u8,
    out_cap: usize,
) -> i64 {
    if src.is_null() && src_len > 0 {
        return -1;
    }
    let s = unsafe { slice_from_raw(src, src_len) };
    let o = unsafe { slice_from_raw_mut(out, out_cap) };
    match codec::url_encode(s, o) {
        Some(n) => n as i64,
        None => -1,
    }
}

#[no_mangle]
pub extern "C" fn sub_fast_url_decode(
    src: *const u8,
    src_len: usize,
    out: *mut u8,
    out_cap: usize,
) -> i64 {
    if src.is_null() && src_len > 0 {
        return -1;
    }
    let s = unsafe { slice_from_raw(src, src_len) };
    let o = unsafe { slice_from_raw_mut(out, out_cap) };
    match codec::url_decode(s, o) {
        Some(n) => n as i64,
        None => -1,
    }
}

/* ---------- RFC 8259 JSON Validation & Escaping ---------- */

#[no_mangle]
pub extern "C" fn sub_fast_json_validate(
    src: *const u8,
    src_len: usize,
    out_err_pos: *mut usize,
) -> i32 {
    if src.is_null() && src_len > 0 {
        if !out_err_pos.is_null() {
            unsafe { *out_err_pos = 0 };
        }
        return 0;
    }
    let s = unsafe { slice_from_raw(src, src_len) };
    match json::validate(s) {
        Ok(()) => 1,
        Err(pos) => {
            if !out_err_pos.is_null() {
                unsafe { *out_err_pos = pos };
            }
            0
        }
    }
}

#[no_mangle]
pub extern "C" fn sub_fast_json_escape(
    src: *const u8,
    src_len: usize,
    out: *mut u8,
    out_cap: usize,
) -> i64 {
    if src.is_null() && src_len > 0 {
        return -1;
    }
    let s = unsafe { slice_from_raw(src, src_len) };
    let o = unsafe { slice_from_raw_mut(out, out_cap) };
    match json::escape_string(s, o) {
        Some(n) => n as i64,
        None => -1,
    }
}

/* ---------- HTTP/1.1 Zero-Copy Head Parser ---------- */

#[no_mangle]
pub extern "C" fn sub_fast_http_parse_head(
    buf: *const u8,
    len: usize,
    out_head: *mut HttpHead,
    out_headers: *mut HttpHeader,
    max_headers: usize,
) -> i32 {
    if out_head.is_null() || (buf.is_null() && len > 0) {
        return -1;
    }
    let s = unsafe { slice_from_raw(buf, len) };
    let head = unsafe { &mut *out_head };
    let hdrs: &mut [HttpHeader] = if out_headers.is_null() || max_headers == 0 {
        &mut []
    } else {
        unsafe { slice::from_raw_parts_mut(out_headers, max_headers) }
    };
    match http::parse_head(s, head, hdrs) {
        ParseStatus::Complete => 1,
        ParseStatus::Incomplete => 0,
        ParseStatus::Malformed => -1,
    }
}

/* ---------- Linear-Time Thompson NFA Regex Engine ---------- */

#[no_mangle]
pub extern "C" fn sub_fast_regex_match(
    pattern: *const u8,
    pat_len: usize,
    text: *const u8,
    text_len: usize,
) -> i32 {
    if (pattern.is_null() && pat_len > 0) || (text.is_null() && text_len > 0) {
        return -1;
    }
    let p = unsafe { slice_from_raw(pattern, pat_len) };
    let t = unsafe { slice_from_raw(text, text_len) };
    match regex::is_match(p, t) {
        Ok(true) => 1,
        Ok(false) => 0,
        Err(()) => -1,
    }
}

#[no_mangle]
pub extern "C" fn sub_fast_regex_find(
    pattern: *const u8,
    pat_len: usize,
    text: *const u8,
    text_len: usize,
    out_start: *mut usize,
    out_end: *mut usize,
) -> i32 {
    if (pattern.is_null() && pat_len > 0) || (text.is_null() && text_len > 0) {
        return -1;
    }
    let p = unsafe { slice_from_raw(pattern, pat_len) };
    let t = unsafe { slice_from_raw(text, text_len) };
    match regex::find(p, t) {
        Ok(Some((s, e))) => {
            if !out_start.is_null() {
                unsafe { *out_start = s };
            }
            if !out_end.is_null() {
                unsafe { *out_end = e };
            }
            1
        }
        Ok(None) => 0,
        Err(()) => -1,
    }
}

/* ---------- Numeric Vector & Matrix Math Kernels ---------- */

#[no_mangle]
pub extern "C" fn sub_fast_vec_dot(a: *const f64, b: *const f64, len: usize) -> f64 {
    if a.is_null() || b.is_null() || len == 0 {
        return 0.0;
    }
    let sa = unsafe { slice::from_raw_parts(a, len) };
    let sb = unsafe { slice::from_raw_parts(b, len) };
    math::vec_dot(sa, sb)
}

#[no_mangle]
pub extern "C" fn sub_fast_vec_norm(a: *const f64, len: usize) -> f64 {
    if a.is_null() || len == 0 {
        return 0.0;
    }
    let sa = unsafe { slice::from_raw_parts(a, len) };
    math::vec_norm(sa)
}

#[no_mangle]
pub extern "C" fn sub_fast_vec_cosine(a: *const f64, b: *const f64, len: usize) -> f64 {
    if a.is_null() || b.is_null() || len == 0 {
        return 0.0;
    }
    let sa = unsafe { slice::from_raw_parts(a, len) };
    let sb = unsafe { slice::from_raw_parts(b, len) };
    math::vec_cosine(sa, sb)
}

#[no_mangle]
pub extern "C" fn sub_fast_vec_softmax(src: *const f64, dst: *mut f64, len: usize) {
    if src.is_null() || dst.is_null() || len == 0 {
        return;
    }
    let s = unsafe { slice::from_raw_parts(src, len) };
    let d = unsafe { slice::from_raw_parts_mut(dst, len) };
    math::vec_softmax(s, d);
}

#[no_mangle]
pub extern "C" fn sub_fast_vec_stats(a: *const f64, len: usize, out: *mut VecStats) {
    if out.is_null() {
        return;
    }
    let s = if a.is_null() || len == 0 {
        &[]
    } else {
        unsafe { slice::from_raw_parts(a, len) }
    };
    unsafe {
        *out = math::vec_stats(s);
    }
}

#[no_mangle]
pub extern "C" fn sub_fast_matmul(
    a: *const f64,
    b: *const f64,
    c: *mut f64,
    m: usize,
    k: usize,
    n: usize,
) {
    if a.is_null() || b.is_null() || c.is_null() || m == 0 || k == 0 || n == 0 {
        return;
    }
    let mk = match m.checked_mul(k) {
        Some(v) => v,
        None => return,
    };
    let kn = match k.checked_mul(n) {
        Some(v) => v,
        None => return,
    };
    let mn = match m.checked_mul(n) {
        Some(v) => v,
        None => return,
    };
    let sa = unsafe { slice::from_raw_parts(a, mk) };
    let sb = unsafe { slice::from_raw_parts(b, kn) };
    let sc = unsafe { slice::from_raw_parts_mut(c, mn) };
    math::matmul(sa, sb, sc, m, k, n);
}

/* ---------- O(1) Arena String Interner ---------- */

#[no_mangle]
pub extern "C" fn sub_fast_intern_new(initial_cap: u32) -> *mut SubFastInterner {
    let inner = Box::new(SubInterner::with_capacity(initial_cap as usize));
    Box::into_raw(inner) as *mut SubFastInterner
}

#[no_mangle]
pub extern "C" fn sub_fast_intern_free(intern: *mut SubFastInterner) {
    if !intern.is_null() {
        unsafe {
            drop(Box::from_raw(intern as *mut SubInterner));
        }
    }
}

#[no_mangle]
pub extern "C" fn sub_fast_intern_put(
    intern: *mut SubFastInterner,
    s: *const u8,
    len: usize,
) -> u32 {
    if intern.is_null() || (s.is_null() && len > 0) {
        return u32::MAX;
    }
    let inner = unsafe { &mut *(intern as *mut SubInterner) };
    let bytes = unsafe { slice_from_raw(s, len) };
    inner.intern(bytes)
}

#[no_mangle]
pub extern "C" fn sub_fast_intern_get(
    intern: *const SubFastInterner,
    id: u32,
    out_len: *mut usize,
) -> *const u8 {
    if intern.is_null() {
        return std::ptr::null();
    }
    let inner = unsafe { &*(intern as *const SubInterner) };
    match inner.get(id) {
        Some(bytes) => {
            if !out_len.is_null() {
                unsafe { *out_len = bytes.len() };
            }
            bytes.as_ptr()
        }
        None => {
            if !out_len.is_null() {
                unsafe { *out_len = 0 };
            }
            std::ptr::null()
        }
    }
}

#[no_mangle]
pub extern "C" fn sub_fast_intern_len(intern: *const SubFastInterner) -> usize {
    if intern.is_null() {
        return 0;
    }
    let inner = unsafe { &*(intern as *const SubInterner) };
    inner.len()
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ffi::CStr;

    #[test]
    fn backend_reports_rust_and_v2_abi() {
        let name = unsafe { CStr::from_ptr(sub_fast_backend_name()) };
        assert_eq!(name.to_str().unwrap(), "rust");
        assert_eq!(sub_fast_abi_version(), 2);
        let mods = unsafe { CStr::from_ptr(sub_fast_modules_list()) };
        assert!(mods.to_str().unwrap().contains("regex"));
        assert!(mods.to_str().unwrap().contains("math"));
    }

    #[test]
    fn sha256_and_hmac_c_abi() {
        let mut out = [0 as c_char; 65];
        assert_eq!(sub_fast_sha256_hex(b"abc".as_ptr(), 3, out.as_mut_ptr()), 0);
        let s = unsafe { CStr::from_ptr(out.as_ptr()) }.to_str().unwrap();
        assert_eq!(
            s,
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        );

        let key = b"Jefe";
        let msg = b"what do ya want for nothing?";
        assert_eq!(
            sub_fast_hmac_sha256_hex(key.as_ptr(), key.len(), msg.as_ptr(), msg.len(), out.as_mut_ptr()),
            0
        );
        let hs = unsafe { CStr::from_ptr(out.as_ptr()) }.to_str().unwrap();
        assert_eq!(
            hs,
            "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"
        );
    }

    #[test]
    fn hash_map_growth_updates_and_removal_c_abi() {
        let m = sub_fast_map_new(16);
        assert!(!m.is_null());
        for i in 0..500i32 {
            let k = format!("key_{i}");
            let b = k.as_bytes();
            let h = sub_fast_hash64(b.as_ptr(), b.len());
            sub_fast_map_insert(m, b.as_ptr(), b.len(), h, i);
        }
        assert_eq!(sub_fast_map_len(m), 500);
        let k42 = b"key_42";
        let h42 = sub_fast_hash64(k42.as_ptr(), k42.len());
        assert_eq!(sub_fast_map_remove(m, k42.as_ptr(), k42.len(), h42), 42);
        assert_eq!(sub_fast_map_get(m, k42.as_ptr(), k42.len(), h42), -1);
        assert_eq!(sub_fast_map_len(m), 499);
        sub_fast_map_free(m);
    }

    #[test]
    fn regex_json_codec_math_and_intern_c_abi() {
        let pat = b"sub-[0-9]+";
        let txt = b"hello sub-2026 world";
        let mut s = 0usize;
        let mut e = 0usize;
        assert_eq!(
            sub_fast_regex_find(pat.as_ptr(), pat.len(), txt.as_ptr(), txt.len(), &mut s, &mut e),
            1
        );
        assert_eq!((s, e), (6, 14));

        let good_json = br#"{"ok":true,"n":42}"#;
        let mut err_pos = 0usize;
        assert_eq!(
            sub_fast_json_validate(good_json.as_ptr(), good_json.len(), &mut err_pos),
            1
        );

        let raw = b"sub-rust";
        let need = sub_fast_base64_encode(raw.as_ptr(), raw.len(), std::ptr::null_mut(), 0);
        let mut b64 = vec![0u8; need as usize];
        assert_eq!(
            sub_fast_base64_encode(raw.as_ptr(), raw.len(), b64.as_mut_ptr(), b64.len()),
            need
        );
        let mut dec = vec![0u8; raw.len()];
        assert_eq!(
            sub_fast_base64_decode(b64.as_ptr(), b64.len(), dec.as_mut_ptr(), dec.len()),
            raw.len() as i64
        );
        assert_eq!(&dec, raw);

        let intern = sub_fast_intern_new(8);
        let id1 = sub_fast_intern_put(intern, b"alpha".as_ptr(), 5);
        let id2 = sub_fast_intern_put(intern, b"alpha".as_ptr(), 5);
        assert_eq!(id1, id2);
        let mut out_len = 0usize;
        let ptr = sub_fast_intern_get(intern, id1, &mut out_len);
        assert_eq!(out_len, 5);
        assert!(!ptr.is_null());
        sub_fast_intern_free(intern);
    }
}
