//! Fast byte search and pattern-defeating numeric sorting kernels for SUB.

#[inline]
pub fn find_bytes(haystack: &[u8], needle: &[u8]) -> i64 {
    let nlen = needle.len();
    if nlen == 0 {
        return 0;
    }
    if nlen > haystack.len() {
        return -1;
    }
    let first = needle[0];
    if nlen == 1 {
        return match haystack.iter().position(|&b| b == first) {
            Some(pos) => pos as i64,
            None => -1,
        };
    }
    let last = needle[nlen - 1];
    let limit = haystack.len() - nlen;
    let mut i = 0usize;
    while i <= limit {
        if haystack[i] == first
            && haystack[i + nlen - 1] == last
            && haystack[i..i + nlen] == *needle
        {
            return i as i64;
        }
        i += 1;
    }
    -1
}

#[inline]
pub fn sort_i64(slice: &mut [i64]) {
    slice.sort_unstable();
}

#[inline]
pub fn sort_f64(slice: &mut [f64]) {
    slice.sort_unstable_by(f64::total_cmp);
}
