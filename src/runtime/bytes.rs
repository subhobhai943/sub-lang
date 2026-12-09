//! Fast byte search (Boyer-Moore-Horspool), counting, single-pass replacement,
//! and pattern-defeating sorting kernels for SUB.

/// Sublinear Boyer-Moore-Horspool forward byte search.
#[inline]
pub fn find_bytes(haystack: &[u8], needle: &[u8]) -> i64 {
    let nlen = needle.len();
    if nlen == 0 {
        return 0;
    }
    if nlen > haystack.len() {
        return -1;
    }
    if nlen == 1 {
        let first = needle[0];
        return match haystack.iter().position(|&b| b == first) {
            Some(pos) => pos as i64,
            None => -1,
        };
    }

    // For short needles (<= 3 bytes), direct first+last check avoids shift table overhead.
    if nlen <= 3 || haystack.len() < 64 {
        let first = needle[0];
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
        return -1;
    }

    // Boyer-Moore-Horspool bad-character shift table.
    let mut skip = [nlen; 256];
    for i in 0..(nlen - 1) {
        skip[needle[i] as usize] = nlen - 1 - i;
    }

    let last_idx = nlen - 1;
    let last_byte = needle[last_idx];
    let limit = haystack.len() - nlen;
    let mut i = 0usize;
    while i <= limit {
        let tail = haystack[i + last_idx];
        if tail == last_byte && haystack[i..i + last_idx] == needle[..last_idx] {
            return i as i64;
        }
        i += skip[tail as usize];
    }
    -1
}

/// Reverse substring search returning the last byte offset >= 0, or -1.
#[inline]
pub fn rfind_bytes(haystack: &[u8], needle: &[u8]) -> i64 {
    let nlen = needle.len();
    if nlen == 0 {
        return haystack.len() as i64;
    }
    if nlen > haystack.len() {
        return -1;
    }
    let first = needle[0];
    if nlen == 1 {
        return match haystack.iter().rposition(|&b| b == first) {
            Some(pos) => pos as i64,
            None => -1,
        };
    }
    let last = needle[nlen - 1];
    let mut i = haystack.len() - nlen;
    loop {
        if haystack[i] == first
            && haystack[i + nlen - 1] == last
            && haystack[i..i + nlen] == *needle
        {
            return i as i64;
        }
        if i == 0 {
            break;
        }
        i -= 1;
    }
    -1
}

/// Counts non-overlapping occurrences of `needle` in `haystack`.
pub fn count_bytes(haystack: &[u8], needle: &[u8]) -> usize {
    if needle.is_empty() || needle.len() > haystack.len() {
        return 0;
    }
    let mut count = 0usize;
    let mut pos = 0usize;
    while pos <= haystack.len() - needle.len() {
        let found = find_bytes(&haystack[pos..], needle);
        if found < 0 {
            break;
        }
        count += 1;
        pos += (found as usize) + needle.len();
    }
    count
}

/// Single-pass byte replacement into a caller-provided buffer.
/// If `out` is `None`, computes and returns the exact required output byte length.
/// Returns `Some(written)` on success or `None` if `out` is too small.
pub fn replace_bytes(
    src: &[u8],
    pat: &[u8],
    rep: &[u8],
    out: Option<&mut [u8]>,
) -> Option<usize> {
    if pat.is_empty() {
        if let Some(buf) = out {
            if buf.len() < src.len() {
                return None;
            }
            buf[..src.len()].copy_from_slice(src);
        }
        return Some(src.len());
    }

    let matches = count_bytes(src, pat);
    let required = src
        .len()
        .checked_sub(matches.checked_mul(pat.len())?)?
        .checked_add(matches.checked_mul(rep.len())?)?;

    let buf = match out {
        None => return Some(required),
        Some(b) => {
            if b.len() < required {
                return None;
            }
            b
        }
    };

    if matches == 0 {
        buf[..src.len()].copy_from_slice(src);
        return Some(src.len());
    }

    let mut read_pos = 0usize;
    let mut write_pos = 0usize;
    while read_pos < src.len() {
        let rel = find_bytes(&src[read_pos..], pat);
        if rel < 0 {
            let tail = src.len() - read_pos;
            buf[write_pos..write_pos + tail].copy_from_slice(&src[read_pos..]);
            write_pos += tail;
            break;
        }
        let rel = rel as usize;
        if rel > 0 {
            buf[write_pos..write_pos + rel].copy_from_slice(&src[read_pos..read_pos + rel]);
            write_pos += rel;
        }
        if !rep.is_empty() {
            buf[write_pos..write_pos + rep.len()].copy_from_slice(rep);
            write_pos += rep.len();
        }
        read_pos += rel + pat.len();
    }
    Some(write_pos)
}

#[inline]
pub fn sort_i64(slice: &mut [i64]) {
    slice.sort_unstable();
}

#[inline]
pub fn sort_f64(slice: &mut [f64]) {
    slice.sort_unstable_by(f64::total_cmp);
}

/// Sorts `indices` so that `slices[indices[i]]` is in lexicographical ascending order.
pub fn sort_str_indices(slices: &[&[u8]], indices: &mut [usize]) {
    indices.sort_unstable_by(|&a, &b| slices[a].cmp(slices[b]));
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn horspool_and_reverse_search() {
        let hay = b"aaaa_sub_runtime_rust_kernel_sub_runtime_end";
        assert_eq!(find_bytes(hay, b"sub_runtime"), 5);
        assert_eq!(rfind_bytes(hay, b"sub_runtime"), 29);
        assert_eq!(count_bytes(hay, b"sub_runtime"), 2);
        assert_eq!(count_bytes(b"aaaa", b"aa"), 2);
        assert_eq!(find_bytes(hay, b"missing_token"), -1);
    }

    #[test]
    fn replace_bytes_roundtrip() {
        let src = b"foo bar foo baz foo";
        let needed = replace_bytes(src, b"foo", b"RUST", None).unwrap();
        let mut out = vec![0u8; needed];
        let written = replace_bytes(src, b"foo", b"RUST", Some(&mut out)).unwrap();
        assert_eq!(written, needed);
        assert_eq!(&out, b"RUST bar RUST baz RUST");
    }

    #[test]
    fn sort_string_indices_order() {
        let words: [&[u8]; 4] = [b"zebra", b"apple", b"mango", b"banana"];
        let mut idx = [0usize, 1, 2, 3];
        sort_str_indices(&words, &mut idx);
        assert_eq!(idx, [1, 3, 2, 0]);
    }
}
