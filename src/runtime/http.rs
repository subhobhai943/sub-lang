//! Bounds-checked zero-copy HTTP/1.1 request head parser.
//!
//! Parses untrusted network bytes safely into byte offsets without allocating
//! or mutating the input buffer. Supports both CRLF and LF line endings.

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct HttpHead {
    pub method_off: u32,
    pub method_len: u32,
    pub path_off: u32,
    pub path_len: u32,
    pub query_off: u32,
    pub query_len: u32,
    pub version_minor: u32,
    pub header_end: u32,
    pub content_length: i64,
    pub header_count: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct HttpHeader {
    pub name_off: u32,
    pub name_len: u32,
    pub value_off: u32,
    pub value_len: u32,
}

#[derive(Debug, PartialEq, Eq)]
pub enum ParseStatus {
    Complete,
    Incomplete,
    Malformed,
}

fn find_header_end(buf: &[u8]) -> Option<(usize, usize)> {
    let mut i = 0usize;
    while i < buf.len() {
        if i + 3 < buf.len()
            && buf[i] == b'\r'
            && buf[i + 1] == b'\n'
            && buf[i + 2] == b'\r'
            && buf[i + 3] == b'\n'
        {
            return Some((i, i + 4));
        }
        if i + 1 < buf.len() && buf[i] == b'\n' && buf[i + 1] == b'\n' {
            return Some((i, i + 2));
        }
        i += 1;
    }
    None
}

fn trim_ows(buf: &[u8], mut start: usize, mut end: usize) -> (usize, usize) {
    while start < end && matches!(buf[start], b' ' | b'\t') {
        start += 1;
    }
    while end > start && matches!(buf[end - 1], b' ' | b'\t') {
        end -= 1;
    }
    (start, end)
}

fn eq_ignore_ascii_case(a: &[u8], b: &[u8]) -> bool {
    a.len() == b.len() && a.iter().zip(b.iter()).all(|(&x, &y)| x.eq_ignore_ascii_case(&y))
}

fn parse_u64_decimal(s: &[u8]) -> Option<i64> {
    if s.is_empty() {
        return None;
    }
    let mut val: i64 = 0;
    for &b in s {
        if !b.is_ascii_digit() {
            return None;
        }
        val = val.checked_mul(10)?.checked_add((b - b'0') as i64)?;
    }
    Some(val)
}

/// Parses an HTTP/1.x request head from `buf`.
pub fn parse_head(
    buf: &[u8],
    out_head: &mut HttpHead,
    out_headers: &mut [HttpHeader],
) -> ParseStatus {
    *out_head = HttpHead {
        content_length: -1,
        ..HttpHead::default()
    };

    let (body_sep, header_end) = match find_header_end(buf) {
        Some(pair) => pair,
        None => return ParseStatus::Incomplete,
    };

    if header_end > u32::MAX as usize {
        return ParseStatus::Malformed;
    }
    out_head.header_end = header_end as u32;

    // Extract request line up to first '\n'.
    let head_slice = &buf[..body_sep];
    let first_nl = head_slice
        .iter()
        .position(|&b| b == b'\n')
        .unwrap_or(head_slice.len());
    let req_line_end = if first_nl > 0 && head_slice[first_nl - 1] == b'\r' {
        first_nl - 1
    } else {
        first_nl
    };

    let mut pos = 0usize;
    while pos < req_line_end && head_slice[pos] == b' ' {
        pos += 1;
    }
    let method_start = pos;
    while pos < req_line_end && head_slice[pos] != b' ' {
        if !head_slice[pos].is_ascii_alphabetic() {
            return ParseStatus::Malformed;
        }
        pos += 1;
    }
    let method_end = pos;
    if method_end == method_start {
        return ParseStatus::Malformed;
    }

    while pos < req_line_end && head_slice[pos] == b' ' {
        pos += 1;
    }
    let target_start = pos;
    while pos < req_line_end && head_slice[pos] != b' ' {
        pos += 1;
    }
    let target_end = pos;
    if target_end == target_start {
        return ParseStatus::Malformed;
    }

    while pos < req_line_end && head_slice[pos] == b' ' {
        pos += 1;
    }
    let ver = &head_slice[pos..req_line_end];
    if ver.len() >= 8 && &ver[..7] == b"HTTP/1." && ver[7].is_ascii_digit() {
        out_head.version_minor = (ver[7] - b'0') as u32;
    } else if !ver.is_empty() {
        return ParseStatus::Malformed;
    } else {
        out_head.version_minor = 1;
    }

    out_head.method_off = method_start as u32;
    out_head.method_len = (method_end - method_start) as u32;

    // Split target into path and optional query string at first '?'.
    let target = &head_slice[target_start..target_end];
    if let Some(qrel) = target.iter().position(|&b| b == b'?') {
        out_head.path_off = target_start as u32;
        out_head.path_len = qrel as u32;
        out_head.query_off = (target_start + qrel + 1) as u32;
        out_head.query_len = (target_end - (target_start + qrel + 1)) as u32;
    } else {
        out_head.path_off = target_start as u32;
        out_head.path_len = (target_end - target_start) as u32;
    }

    // Parse headers.
    let mut line_start = if first_nl < head_slice.len() {
        first_nl + 1
    } else {
        head_slice.len()
    };

    let mut hdr_count = 0usize;
    while line_start < head_slice.len() {
        let rel_nl = head_slice[line_start..]
            .iter()
            .position(|&b| b == b'\n')
            .unwrap_or(head_slice.len() - line_start);
        let raw_end = line_start + rel_nl;
        let line_end = if raw_end > line_start && head_slice[raw_end - 1] == b'\r' {
            raw_end - 1
        } else {
            raw_end
        };

        if line_end > line_start {
            let line = &head_slice[line_start..line_end];
            let colon = match line.iter().position(|&b| b == b':') {
                Some(c) if c > 0 => c,
                _ => return ParseStatus::Malformed,
            };
            let (ns, ne) = trim_ows(head_slice, line_start, line_start + colon);
            let (vs, ve) = trim_ows(head_slice, line_start + colon + 1, line_end);

            let name_bytes = &head_slice[ns..ne];
            let val_bytes = &head_slice[vs..ve];
            if eq_ignore_ascii_case(name_bytes, b"content-length") {
                match parse_u64_decimal(val_bytes) {
                    Some(cl) => {
                        // Reject conflicting duplicate Content-Length headers (request smuggling).
                        if out_head.content_length >= 0 && out_head.content_length != cl {
                            return ParseStatus::Malformed;
                        }
                        out_head.content_length = cl;
                    }
                    None => return ParseStatus::Malformed,
                }
            }

            if hdr_count < out_headers.len() {
                out_headers[hdr_count] = HttpHeader {
                    name_off: ns as u32,
                    name_len: (ne - ns) as u32,
                    value_off: vs as u32,
                    value_len: (ve - vs) as u32,
                };
            }
            hdr_count += 1;
        }

        if raw_end >= head_slice.len() {
            break;
        }
        line_start = raw_end + 1;
    }

    out_head.header_count = hdr_count as u32;
    ParseStatus::Complete
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_crlf_and_query_and_headers() {
        let req = b"POST /api/echo?name=sub&v=2 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 14\r\nX-Custom:  ok \r\n\r\n{\"msg\":\"ping\"}";
        let mut head = HttpHead::default();
        let mut hdrs = [HttpHeader::default(); 8];
        assert_eq!(parse_head(req, &mut head, &mut hdrs), ParseStatus::Complete);
        assert_eq!(
            &req[head.method_off as usize..(head.method_off + head.method_len) as usize],
            b"POST"
        );
        assert_eq!(
            &req[head.path_off as usize..(head.path_off + head.path_len) as usize],
            b"/api/echo"
        );
        assert_eq!(
            &req[head.query_off as usize..(head.query_off + head.query_len) as usize],
            b"name=sub&v=2"
        );
        assert_eq!(head.content_length, 14);
        assert_eq!(head.header_count, 3);
        assert_eq!(&req[head.header_end as usize..], br#"{"msg":"ping"}"#);
    }

    #[test]
    fn rejects_smuggled_duplicate_content_length() {
        let bad = b"POST / HTTP/1.1\r\nContent-Length: 5\r\nContent-Length: 10\r\n\r\nhello";
        let mut head = HttpHead::default();
        let mut hdrs = [HttpHeader::default(); 4];
        assert_eq!(parse_head(bad, &mut head, &mut hdrs), ParseStatus::Malformed);
    }
}
