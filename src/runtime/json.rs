//! Zero-allocation RFC 8259 JSON validator and fast JSON string escaper.

const MAX_DEPTH: usize = 512;

struct Parser<'a> {
    src: &'a [u8],
    pos: usize,
    depth: usize,
}

impl<'a> Parser<'a> {
    fn new(src: &'a [u8]) -> Self {
        Self {
            src,
            pos: 0,
            depth: 0,
        }
    }

    #[inline]
    fn skip_ws(&mut self) {
        while self.pos < self.src.len() {
            match self.src[self.pos] {
                b' ' | b'\t' | b'\r' | b'\n' => self.pos += 1,
                _ => break,
            }
        }
    }

    #[inline]
    fn peek(&self) -> Option<u8> {
        self.src.get(self.pos).copied()
    }

    fn parse_value(&mut self) -> Result<(), usize> {
        self.skip_ws();
        let b = match self.peek() {
            Some(c) => c,
            None => return Err(self.pos),
        };
        match b {
            b'{' => self.parse_object(),
            b'[' => self.parse_array(),
            b'"' => self.parse_string(),
            b't' => self.expect_bytes(b"true"),
            b'f' => self.expect_bytes(b"false"),
            b'n' => self.expect_bytes(b"null"),
            b'-' | b'0'..=b'9' => self.parse_number(),
            _ => Err(self.pos),
        }
    }

    fn expect_bytes(&mut self, lit: &[u8]) -> Result<(), usize> {
        if self.src.len().saturating_sub(self.pos) < lit.len() {
            return Err(self.pos);
        }
        if &self.src[self.pos..self.pos + lit.len()] == lit {
            self.pos += lit.len();
            Ok(())
        } else {
            Err(self.pos)
        }
    }

    fn parse_string(&mut self) -> Result<(), usize> {
        if self.peek() != Some(b'"') {
            return Err(self.pos);
        }
        self.pos += 1;
        while self.pos < self.src.len() {
            let b = self.src[self.pos];
            if b == b'"' {
                self.pos += 1;
                return Ok(());
            }
            if b < 0x20 {
                return Err(self.pos);
            }
            if b == b'\\' {
                self.pos += 1;
                let esc = match self.peek() {
                    Some(c) => c,
                    None => return Err(self.pos),
                };
                match esc {
                    b'"' | b'\\' | b'/' | b'b' | b'f' | b'n' | b'r' | b't' => {
                        self.pos += 1;
                    }
                    b'u' => {
                        self.pos += 1;
                        if self.src.len().saturating_sub(self.pos) < 4 {
                            return Err(self.pos);
                        }
                        for _ in 0..4 {
                            if !self.src[self.pos].is_ascii_hexdigit() {
                                return Err(self.pos);
                            }
                            self.pos += 1;
                        }
                    }
                    _ => return Err(self.pos),
                }
            } else {
                self.pos += 1;
            }
        }
        Err(self.pos)
    }

    fn parse_number(&mut self) -> Result<(), usize> {
        if self.peek() == Some(b'-') {
            self.pos += 1;
        }
        match self.peek() {
            Some(b'0') => {
                self.pos += 1;
            }
            Some(b'1'..=b'9') => {
                self.pos += 1;
                while matches!(self.peek(), Some(b'0'..=b'9')) {
                    self.pos += 1;
                }
            }
            _ => return Err(self.pos),
        }

        if self.peek() == Some(b'.') {
            self.pos += 1;
            if !matches!(self.peek(), Some(b'0'..=b'9')) {
                return Err(self.pos);
            }
            while matches!(self.peek(), Some(b'0'..=b'9')) {
                self.pos += 1;
            }
        }

        if matches!(self.peek(), Some(b'e' | b'E')) {
            self.pos += 1;
            if matches!(self.peek(), Some(b'+' | b'-')) {
                self.pos += 1;
            }
            if !matches!(self.peek(), Some(b'0'..=b'9')) {
                return Err(self.pos);
            }
            while matches!(self.peek(), Some(b'0'..=b'9')) {
                self.pos += 1;
            }
        }
        Ok(())
    }

    fn parse_array(&mut self) -> Result<(), usize> {
        if self.depth >= MAX_DEPTH {
            return Err(self.pos);
        }
        self.depth += 1;
        self.pos += 1; // '['
        self.skip_ws();
        if self.peek() == Some(b']') {
            self.pos += 1;
            self.depth -= 1;
            return Ok(());
        }
        loop {
            self.parse_value()?;
            self.skip_ws();
            match self.peek() {
                Some(b',') => self.pos += 1,
                Some(b']') => {
                    self.pos += 1;
                    self.depth -= 1;
                    return Ok(());
                }
                _ => return Err(self.pos),
            }
        }
    }

    fn parse_object(&mut self) -> Result<(), usize> {
        if self.depth >= MAX_DEPTH {
            return Err(self.pos);
        }
        self.depth += 1;
        self.pos += 1; // '{'
        self.skip_ws();
        if self.peek() == Some(b'}') {
            self.pos += 1;
            self.depth -= 1;
            return Ok(());
        }
        loop {
            self.skip_ws();
            self.parse_string()?;
            self.skip_ws();
            if self.peek() != Some(b':') {
                return Err(self.pos);
            }
            self.pos += 1;
            self.parse_value()?;
            self.skip_ws();
            match self.peek() {
                Some(b',') => self.pos += 1,
                Some(b'}') => {
                    self.pos += 1;
                    self.depth -= 1;
                    return Ok(());
                }
                _ => return Err(self.pos),
            }
        }
    }
}

/// Validates RFC 8259 JSON. Returns `Ok(())` if valid, or `Err(byte_offset)`.
pub fn validate(src: &[u8]) -> Result<(), usize> {
    let mut p = Parser::new(src);
    p.parse_value()?;
    p.skip_ws();
    if p.pos != src.len() {
        return Err(p.pos);
    }
    Ok(())
}

/// Escapes `src` as RFC 8259 JSON string content (without surrounding quotes).
pub fn escape_string(src: &[u8], out: Option<&mut [u8]>) -> Option<usize> {
    let mut needed = 0usize;
    for &b in src {
        let add = match b {
            b'"' | b'\\' | 0x08 | 0x0c | b'\n' | b'\r' | b'\t' => 2,
            0x00..=0x1f => 6,
            _ => 1,
        };
        needed = needed.checked_add(add)?;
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

    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut wi = 0usize;
    for &b in src {
        match b {
            b'"' => {
                buf[wi] = b'\\';
                buf[wi + 1] = b'"';
                wi += 2;
            }
            b'\\' => {
                buf[wi] = b'\\';
                buf[wi + 1] = b'\\';
                wi += 2;
            }
            0x08 => {
                buf[wi] = b'\\';
                buf[wi + 1] = b'b';
                wi += 2;
            }
            0x0c => {
                buf[wi] = b'\\';
                buf[wi + 1] = b'f';
                wi += 2;
            }
            b'\n' => {
                buf[wi] = b'\\';
                buf[wi + 1] = b'n';
                wi += 2;
            }
            b'\r' => {
                buf[wi] = b'\\';
                buf[wi + 1] = b'r';
                wi += 2;
            }
            b'\t' => {
                buf[wi] = b'\\';
                buf[wi + 1] = b't';
                wi += 2;
            }
            0x00..=0x1f => {
                buf[wi] = b'\\';
                buf[wi + 1] = b'u';
                buf[wi + 2] = b'0';
                buf[wi + 3] = b'0';
                buf[wi + 4] = HEX[(b >> 4) as usize];
                buf[wi + 5] = HEX[(b & 0x0f) as usize];
                wi += 6;
            }
            _ => {
                buf[wi] = b;
                wi += 1;
            }
        }
    }
    Some(wi)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn validates_good_and_bad_json() {
        assert!(validate(br#"{"name":"sub","v":[1, -2.5e+3, true, false, null, "\u0041"]}"#).is_ok());
        assert!(validate(b"  [1, 2, 3]  ").is_ok());
        assert!(validate(b"{\"a\": 01}").is_err());
        assert!(validate(b"{\"a\": 1,}").is_err());
        assert!(validate(b"[1, 2] trailing").is_err());
        assert!(validate(b"\"unterminated").is_err());
    }

    #[test]
    fn escapes_control_chars_and_quotes() {
        let raw = b"hi \"sub\"\n\t\\ok\x01";
        let n = escape_string(raw, None).unwrap();
        let mut buf = vec![0u8; n];
        let w = escape_string(raw, Some(&mut buf)).unwrap();
        assert_eq!(&buf[..w], br#"hi \"sub\"\n\t\\ok\u0001"#);
    }
}
