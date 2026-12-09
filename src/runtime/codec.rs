//! Zero-dependency RFC 4648 Base64, Hex, and URL percent-encoding codecs.

const B64_ENC: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
const HEX_ENC: &[u8; 16] = b"0123456789abcdef";

#[inline]
fn b64_val(b: u8) -> i8 {
    match b {
        b'A'..=b'Z' => (b - b'A') as i8,
        b'a'..=b'z' => (b - b'a' + 26) as i8,
        b'0'..=b'9' => (b - b'0' + 52) as i8,
        b'+' | b'-' => 62,
        b'/' | b'_' => 63,
        _ => -1,
    }
}

#[inline]
fn hex_val(b: u8) -> i8 {
    match b {
        b'0'..=b'9' => (b - b'0') as i8,
        b'a'..=b'f' => (b - b'a' + 10) as i8,
        b'A'..=b'F' => (b - b'A' + 10) as i8,
        _ => -1,
    }
}

pub fn base64_encode(src: &[u8], out: Option<&mut [u8]>) -> Option<usize> {
    let needed = src.len().checked_add(2)? / 3 * 4;
    let buf = match out {
        None => return Some(needed),
        Some(b) => {
            if b.len() < needed {
                return None;
            }
            b
        }
    };

    let mut wi = 0usize;
    let chunks = src.chunks_exact(3);
    let rem = chunks.remainder();
    for c in chunks {
        let n = ((c[0] as u32) << 16) | ((c[1] as u32) << 8) | (c[2] as u32);
        buf[wi] = B64_ENC[((n >> 18) & 0x3f) as usize];
        buf[wi + 1] = B64_ENC[((n >> 12) & 0x3f) as usize];
        buf[wi + 2] = B64_ENC[((n >> 6) & 0x3f) as usize];
        buf[wi + 3] = B64_ENC[(n & 0x3f) as usize];
        wi += 4;
    }

    match rem.len() {
        1 => {
            let n = (rem[0] as u32) << 16;
            buf[wi] = B64_ENC[((n >> 18) & 0x3f) as usize];
            buf[wi + 1] = B64_ENC[((n >> 12) & 0x3f) as usize];
            buf[wi + 2] = b'=';
            buf[wi + 3] = b'=';
            wi += 4;
        }
        2 => {
            let n = ((rem[0] as u32) << 16) | ((rem[1] as u32) << 8);
            buf[wi] = B64_ENC[((n >> 18) & 0x3f) as usize];
            buf[wi + 1] = B64_ENC[((n >> 12) & 0x3f) as usize];
            buf[wi + 2] = B64_ENC[((n >> 6) & 0x3f) as usize];
            buf[wi + 3] = b'=';
            wi += 4;
        }
        _ => {}
    }

    Some(wi)
}

pub fn base64_decode(src: &[u8], out: Option<&mut [u8]>) -> Option<usize> {
    // Strip ASCII whitespace while validating length and padding.
    let mut clean: Vec<u8> = Vec::with_capacity(src.len());
    for &b in src {
        if matches!(b, b' ' | b'\t' | b'\r' | b'\n') {
            continue;
        }
        clean.push(b);
    }

    if clean.is_empty() {
        return Some(0);
    }
    if clean.len() % 4 != 0 {
        return None;
    }

    let pad = if clean.ends_with(b"==") {
        2
    } else if clean.ends_with(b"=") {
        1
    } else {
        0
    };
    let needed = (clean.len() / 4) * 3 - pad;

    let mut wi = 0usize;
    if let Some(buf) = out {
        if buf.len() < needed {
            return None;
        }
        for (ci, c) in clean.chunks_exact(4).enumerate() {
            let is_last = (ci + 1) * 4 == clean.len();
            let v0 = b64_val(c[0]);
            let v1 = b64_val(c[1]);
            if v0 < 0 || v1 < 0 {
                return None;
            }
            if is_last && c[2] == b'=' && c[3] == b'=' {
                let n = ((v0 as u32) << 18) | ((v1 as u32) << 12);
                buf[wi] = ((n >> 16) & 0xff) as u8;
                wi += 1;
            } else if is_last && c[3] == b'=' {
                let v2 = b64_val(c[2]);
                if v2 < 0 {
                    return None;
                }
                let n = ((v0 as u32) << 18) | ((v1 as u32) << 12) | ((v2 as u32) << 6);
                buf[wi] = ((n >> 16) & 0xff) as u8;
                buf[wi + 1] = ((n >> 8) & 0xff) as u8;
                wi += 2;
            } else {
                let v2 = b64_val(c[2]);
                let v3 = b64_val(c[3]);
                if v2 < 0 || v3 < 0 {
                    return None;
                }
                let n = ((v0 as u32) << 18)
                    | ((v1 as u32) << 12)
                    | ((v2 as u32) << 6)
                    | (v3 as u32);
                buf[wi] = ((n >> 16) & 0xff) as u8;
                buf[wi + 1] = ((n >> 8) & 0xff) as u8;
                buf[wi + 2] = (n & 0xff) as u8;
                wi += 3;
            }
        }
        return Some(wi);
    }

    // Validation-only pass when out is None.
    for (ci, c) in clean.chunks_exact(4).enumerate() {
        let is_last = (ci + 1) * 4 == clean.len();
        if b64_val(c[0]) < 0 || b64_val(c[1]) < 0 {
            return None;
        }
        if is_last && c[2] == b'=' && c[3] == b'=' {
            continue;
        }
        if is_last && c[3] == b'=' {
            if b64_val(c[2]) < 0 {
                return None;
            }
            continue;
        }
        if b64_val(c[2]) < 0 || b64_val(c[3]) < 0 {
            return None;
        }
    }
    Some(needed)
}

pub fn hex_encode(src: &[u8], out: Option<&mut [u8]>) -> Option<usize> {
    let needed = src.len().checked_mul(2)?;
    let buf = match out {
        None => return Some(needed),
        Some(b) => {
            if b.len() < needed {
                return None;
            }
            b
        }
    };
    for (i, &b) in src.iter().enumerate() {
        buf[i * 2] = HEX_ENC[(b >> 4) as usize];
        buf[i * 2 + 1] = HEX_ENC[(b & 0x0f) as usize];
    }
    Some(needed)
}

pub fn hex_decode(src: &[u8], out: Option<&mut [u8]>) -> Option<usize> {
    if src.len() % 2 != 0 {
        return None;
    }
    let needed = src.len() / 2;
    if let Some(buf) = out {
        if buf.len() < needed {
            return None;
        }
        for i in 0..needed {
            let hi = hex_val(src[i * 2]);
            let lo = hex_val(src[i * 2 + 1]);
            if hi < 0 || lo < 0 {
                return None;
            }
            buf[i] = ((hi as u8) << 4) | (lo as u8);
        }
        return Some(needed);
    }
    for &b in src {
        if hex_val(b) < 0 {
            return None;
        }
    }
    Some(needed)
}

#[inline]
fn is_url_unreserved(b: u8) -> bool {
    b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.' | b'~')
}

pub fn url_encode(src: &[u8], out: Option<&mut [u8]>) -> Option<usize> {
    let mut needed = 0usize;
    for &b in src {
        needed = needed.checked_add(if is_url_unreserved(b) { 1 } else { 3 })?;
    }
    let buf = match out {
        None => return Some(needed),
        Some(b) => {
            if b.len() < needed {
                return None;
            }
            b
        }
    };
    const HEX_UP: &[u8; 16] = b"0123456789ABCDEF";
    let mut wi = 0usize;
    for &b in src {
        if is_url_unreserved(b) {
            buf[wi] = b;
            wi += 1;
        } else {
            buf[wi] = b'%';
            buf[wi + 1] = HEX_UP[(b >> 4) as usize];
            buf[wi + 2] = HEX_UP[(b & 0x0f) as usize];
            wi += 3;
        }
    }
    Some(wi)
}

pub fn url_decode(src: &[u8], out: Option<&mut [u8]>) -> Option<usize> {
    let mut needed = 0usize;
    let mut i = 0usize;
    while i < src.len() {
        if src[i] == b'%' {
            if i + 2 >= src.len() || hex_val(src[i + 1]) < 0 || hex_val(src[i + 2]) < 0 {
                return None;
            }
            i += 3;
        } else {
            i += 1;
        }
        needed += 1;
    }

    let buf = match out {
        None => return Some(needed),
        Some(b) => {
            if b.len() < needed {
                return None;
            }
            b
        }
    };

    let mut wi = 0usize;
    i = 0;
    while i < src.len() {
        if src[i] == b'%' {
            let hi = hex_val(src[i + 1]) as u8;
            let lo = hex_val(src[i + 2]) as u8;
            buf[wi] = (hi << 4) | lo;
            i += 3;
        } else if src[i] == b'+' {
            buf[wi] = b' ';
            i += 1;
        } else {
            buf[wi] = src[i];
            i += 1;
        }
        wi += 1;
    }
    Some(wi)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn base64_rfc4648_vectors() {
        let cases: &[(&[u8], &[u8])] = &[
            (b"", b""),
            (b"f", b"Zg=="),
            (b"fo", b"Zm8="),
            (b"foo", b"Zm9v"),
            (b"foobar", b"Zm9vYmFy"),
        ];
        for &(raw, enc) in cases {
            let n = base64_encode(raw, None).unwrap();
            let mut out = vec![0u8; n];
            assert_eq!(base64_encode(raw, Some(&mut out)).unwrap(), n);
            assert_eq!(&out, enc);

            let dn = base64_decode(enc, None).unwrap();
            let mut dec = vec![0u8; dn];
            assert_eq!(base64_decode(enc, Some(&mut dec)).unwrap(), dn);
            assert_eq!(&dec, raw);
        }
        assert!(base64_decode(b"!!!", None).is_none());
    }

    #[test]
    fn hex_and_url_roundtrip() {
        let mut h = [0u8; 8];
        assert_eq!(hex_encode(b"\xde\xad\xbe\xef", Some(&mut h)).unwrap(), 8);
        assert_eq!(&h, b"deadbeef");
        let mut raw = [0u8; 4];
        assert_eq!(hex_decode(b"DeAdBeEf", Some(&mut raw)).unwrap(), 4);
        assert_eq!(&raw, b"\xde\xad\xbe\xef");

        let mut u = [0u8; 32];
        let un = url_encode(b"hello world/sub?", Some(&mut u)).unwrap();
        assert_eq!(&u[..un], b"hello%20world%2Fsub%3F");
        let mut dec = [0u8; 32];
        let dn = url_decode(&u[..un], Some(&mut dec)).unwrap();
        assert_eq!(&dec[..dn], b"hello world/sub?");
    }
}
