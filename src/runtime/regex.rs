//! Linear-time Thompson NFA regular expression engine (ReDoS-proof).
//!
//! Supports literals, `.`, `^`, `$`, `*`, `+`, `?`, alternation `|`,
//! grouping `(...)`, character classes `[a-z0-9_]` / `[^...]`, and
//! shorthand escapes (`\d`, `\D`, `\w`, `\W`, `\s`, `\S`).

#[derive(Clone, Debug)]
enum Inst {
    Byte(u8, usize),
    Any(usize),
    Class(Box<[u64; 4]>, bool, usize), // 256-bit bitmap, negated, next
    StartAnchor(usize),
    EndAnchor(usize),
    Split(usize, usize),
    Jump(usize),
    Match,
}

#[derive(Clone)]
struct Frag {
    start: usize,
    outs: Vec<Patch>,
}

#[derive(Clone, Copy)]
enum Patch {
    Next(usize),
    Split1(usize),
    Split2(usize),
}

struct Compiler<'a> {
    pat: &'a [u8],
    pos: usize,
    insts: Vec<Inst>,
}

impl<'a> Compiler<'a> {
    fn new(pat: &'a [u8]) -> Self {
        Self {
            pat,
            pos: 0,
            insts: Vec::with_capacity(pat.len() * 2 + 4),
        }
    }

    fn emit(&mut self, inst: Inst) -> usize {
        let id = self.insts.len();
        self.insts.push(inst);
        id
    }

    fn patch(&mut self, outs: &[Patch], target: usize) {
        for &p in outs {
            match p {
                Patch::Next(idx) => match &mut self.insts[idx] {
                    Inst::Byte(_, next)
                    | Inst::Any(next)
                    | Inst::Class(_, _, next)
                    | Inst::StartAnchor(next)
                    | Inst::EndAnchor(next)
                    | Inst::Jump(next) => *next = target,
                    _ => {}
                },
                Patch::Split1(idx) => {
                    if let Inst::Split(a, _) = &mut self.insts[idx] {
                        *a = target;
                    }
                }
                Patch::Split2(idx) => {
                    if let Inst::Split(_, b) = &mut self.insts[idx] {
                        *b = target;
                    }
                }
            }
        }
    }

    fn compile(mut self) -> Result<(Vec<Inst>, usize), ()> {
        let frag = self.parse_alt()?;
        if self.pos != self.pat.len() {
            return Err(());
        }
        let m = self.emit(Inst::Match);
        self.patch(&frag.outs, m);
        Ok((self.insts, frag.start))
    }

    fn parse_alt(&mut self) -> Result<Frag, ()> {
        let mut left = self.parse_concat()?;
        while self.pos < self.pat.len() && self.pat[self.pos] == b'|' {
            self.pos += 1;
            let right = self.parse_concat()?;
            let s = self.emit(Inst::Split(left.start, right.start));
            let mut outs = left.outs;
            outs.extend(right.outs);
            left = Frag { start: s, outs };
        }
        Ok(left)
    }

    fn parse_concat(&mut self) -> Result<Frag, ()> {
        let mut acc: Option<Frag> = None;
        while self.pos < self.pat.len() {
            let b = self.pat[self.pos];
            if b == b'|' || b == b')' {
                break;
            }
            let atom = self.parse_quantified()?;
            acc = match acc {
                None => Some(atom),
                Some(prev) => {
                    self.patch(&prev.outs, atom.start);
                    Some(Frag {
                        start: prev.start,
                        outs: atom.outs,
                    })
                }
            };
        }
        match acc {
            Some(f) => Ok(f),
            None => {
                let j = self.emit(Inst::Jump(0));
                Ok(Frag {
                    start: j,
                    outs: vec![Patch::Next(j)],
                })
            }
        }
    }

    fn parse_quantified(&mut self) -> Result<Frag, ()> {
        let mut frag = self.parse_atom()?;
        while self.pos < self.pat.len() {
            match self.pat[self.pos] {
                b'*' => {
                    self.pos += 1;
                    let s = self.emit(Inst::Split(frag.start, 0));
                    self.patch(&frag.outs, s);
                    frag = Frag {
                        start: s,
                        outs: vec![Patch::Split2(s)],
                    };
                }
                b'+' => {
                    self.pos += 1;
                    let s = self.emit(Inst::Split(frag.start, 0));
                    self.patch(&frag.outs, s);
                    frag = Frag {
                        start: frag.start,
                        outs: vec![Patch::Split2(s)],
                    };
                }
                b'?' => {
                    self.pos += 1;
                    let s = self.emit(Inst::Split(frag.start, 0));
                    let mut outs = frag.outs;
                    outs.push(Patch::Split2(s));
                    frag = Frag { start: s, outs };
                }
                _ => break,
            }
        }
        Ok(frag)
    }

    fn parse_atom(&mut self) -> Result<Frag, ()> {
        if self.pos >= self.pat.len() {
            return Err(());
        }
        let b = self.pat[self.pos];
        match b {
            b'(' => {
                self.pos += 1;
                let inner = self.parse_alt()?;
                if self.pos >= self.pat.len() || self.pat[self.pos] != b')' {
                    return Err(());
                }
                self.pos += 1;
                Ok(inner)
            }
            b'[' => self.parse_class(),
            b'.' => {
                self.pos += 1;
                let id = self.emit(Inst::Any(0));
                Ok(Frag {
                    start: id,
                    outs: vec![Patch::Next(id)],
                })
            }
            b'^' => {
                self.pos += 1;
                let id = self.emit(Inst::StartAnchor(0));
                Ok(Frag {
                    start: id,
                    outs: vec![Patch::Next(id)],
                })
            }
            b'$' => {
                self.pos += 1;
                let id = self.emit(Inst::EndAnchor(0));
                Ok(Frag {
                    start: id,
                    outs: vec![Patch::Next(id)],
                })
            }
            b'\\' => {
                self.pos += 1;
                if self.pos >= self.pat.len() {
                    return Err(());
                }
                let esc = self.pat[self.pos];
                self.pos += 1;
                self.emit_escape(esc)
            }
            b'*' | b'+' | b'?' | b')' | b'|' => Err(()),
            lit => {
                self.pos += 1;
                let id = self.emit(Inst::Byte(lit, 0));
                Ok(Frag {
                    start: id,
                    outs: vec![Patch::Next(id)],
                })
            }
        }
    }

    fn emit_escape(&mut self, esc: u8) -> Result<Frag, ()> {
        let mut bits = [0u64; 4];
        match esc {
            b'd' | b'D' => {
                for c in b'0'..=b'9' {
                    set_bit(&mut bits, c);
                }
                let id = self.emit(Inst::Class(Box::new(bits), esc == b'D', 0));
                Ok(Frag {
                    start: id,
                    outs: vec![Patch::Next(id)],
                })
            }
            b'w' | b'W' => {
                for c in b'0'..=b'9' {
                    set_bit(&mut bits, c);
                }
                for c in b'A'..=b'Z' {
                    set_bit(&mut bits, c);
                }
                for c in b'a'..=b'z' {
                    set_bit(&mut bits, c);
                }
                set_bit(&mut bits, b'_');
                let id = self.emit(Inst::Class(Box::new(bits), esc == b'W', 0));
                Ok(Frag {
                    start: id,
                    outs: vec![Patch::Next(id)],
                })
            }
            b's' | b'S' => {
                for &c in &[b' ', b'\t', b'\n', b'\r', 0x0b, 0x0c] {
                    set_bit(&mut bits, c);
                }
                let id = self.emit(Inst::Class(Box::new(bits), esc == b'S', 0));
                Ok(Frag {
                    start: id,
                    outs: vec![Patch::Next(id)],
                })
            }
            b'n' => {
                let id = self.emit(Inst::Byte(b'\n', 0));
                Ok(Frag {
                    start: id,
                    outs: vec![Patch::Next(id)],
                })
            }
            b'r' => {
                let id = self.emit(Inst::Byte(b'\r', 0));
                Ok(Frag {
                    start: id,
                    outs: vec![Patch::Next(id)],
                })
            }
            b't' => {
                let id = self.emit(Inst::Byte(b'\t', 0));
                Ok(Frag {
                    start: id,
                    outs: vec![Patch::Next(id)],
                })
            }
            other => {
                let id = self.emit(Inst::Byte(other, 0));
                Ok(Frag {
                    start: id,
                    outs: vec![Patch::Next(id)],
                })
            }
        }
    }

    fn parse_class(&mut self) -> Result<Frag, ()> {
        self.pos += 1; // '['
        if self.pos >= self.pat.len() {
            return Err(());
        }
        let negated = if self.pat[self.pos] == b'^' {
            self.pos += 1;
            true
        } else {
            false
        };
        let mut bits = [0u64; 4];
        let mut first = true;
        while self.pos < self.pat.len() {
            if self.pat[self.pos] == b']' && !first {
                self.pos += 1;
                let id = self.emit(Inst::Class(Box::new(bits), negated, 0));
                return Ok(Frag {
                    start: id,
                    outs: vec![Patch::Next(id)],
                });
            }
            first = false;
            let c1 = self.next_class_byte()?;
            if self.pos + 1 < self.pat.len()
                && self.pat[self.pos] == b'-'
                && self.pat[self.pos + 1] != b']'
            {
                self.pos += 1;
                let c2 = self.next_class_byte()?;
                if c2 < c1 {
                    return Err(());
                }
                for c in c1..=c2 {
                    set_bit(&mut bits, c);
                }
            } else {
                set_bit(&mut bits, c1);
            }
        }
        Err(())
    }

    fn next_class_byte(&mut self) -> Result<u8, ()> {
        if self.pos >= self.pat.len() {
            return Err(());
        }
        let b = self.pat[self.pos];
        self.pos += 1;
        if b == b'\\' {
            if self.pos >= self.pat.len() {
                return Err(());
            }
            let e = self.pat[self.pos];
            self.pos += 1;
            Ok(match e {
                b'n' => b'\n',
                b'r' => b'\r',
                b't' => b'\t',
                other => other,
            })
        } else {
            Ok(b)
        }
    }
}

#[inline]
fn set_bit(bits: &mut [u64; 4], b: u8) {
    bits[(b >> 6) as usize] |= 1u64 << (b & 63);
}

#[inline]
fn test_bit(bits: &[u64; 4], b: u8) -> bool {
    (bits[(b >> 6) as usize] & (1u64 << (b & 63))) != 0
}

fn add_state(
    insts: &[Inst],
    state: usize,
    pos: usize,
    text_len: usize,
    generation: u32,
    visited: &mut [u32],
    out: &mut Vec<usize>,
) {
    let mut stack = vec![state];
    while let Some(s) = stack.pop() {
        if visited[s] == generation {
            continue;
        }
        visited[s] = generation;
        match &insts[s] {
            &Inst::Split(a, b) => {
                stack.push(b);
                stack.push(a);
            }
            &Inst::Jump(next) => {
                stack.push(next);
            }
            &Inst::StartAnchor(next) => {
                if pos == 0 {
                    stack.push(next);
                }
            }
            &Inst::EndAnchor(next) => {
                if pos == text_len {
                    stack.push(next);
                }
            }
            _ => out.push(s),
        }
    }
}

/// Finds the leftmost longest match starting at `start_pos`.
fn match_from(insts: &[Inst], start_state: usize, text: &[u8], start_pos: usize) -> Option<usize> {
    let mut cur = Vec::with_capacity(insts.len());
    let mut next = Vec::with_capacity(insts.len());
    let mut visited = vec![0u32; insts.len()];
    let mut generation = 1u32;

    add_state(
        insts,
        start_state,
        start_pos,
        text.len(),
        generation,
        &mut visited,
        &mut cur,
    );

    let mut best_end: Option<usize> = None;
    for pos in start_pos..=text.len() {
        if cur.iter().any(|&s| matches!(&insts[s], Inst::Match)) {
            best_end = Some(pos);
        }
        if pos == text.len() || cur.is_empty() {
            break;
        }
        let ch = text[pos];
        generation = generation.wrapping_add(1);
        if generation == 0 {
            visited.fill(0);
            generation = 1;
        }
        next.clear();
        for &s in &cur {
            match &insts[s] {
                Inst::Byte(b, n) if *b == ch => {
                    add_state(
                        insts,
                        *n,
                        pos + 1,
                        text.len(),
                        generation,
                        &mut visited,
                        &mut next,
                    );
                }
                Inst::Any(n) if ch != b'\n' => {
                    add_state(
                        insts,
                        *n,
                        pos + 1,
                        text.len(),
                        generation,
                        &mut visited,
                        &mut next,
                    );
                }
                Inst::Class(bits, neg, n) => {
                    let hit = test_bit(bits, ch) ^ *neg;
                    if hit {
                        add_state(
                            insts,
                            *n,
                            pos + 1,
                            text.len(),
                            generation,
                            &mut visited,
                            &mut next,
                        );
                    }
                }
                _ => {}
            }
        }
        std::mem::swap(&mut cur, &mut next);
    }
    best_end
}

/// Finds the leftmost match `(start, end)` of `pattern` in `text`.
/// Returns `Ok(Some((start, end)))`, `Ok(None)`, or `Err(())` for invalid regex.
pub fn find(pattern: &[u8], text: &[u8]) -> Result<Option<(usize, usize)>, ()> {
    let (insts, start_state) = Compiler::new(pattern).compile()?;
    for start in 0..=text.len() {
        if let Some(end) = match_from(&insts, start_state, text, start) {
            return Ok(Some((start, end)));
        }
    }
    Ok(None)
}

pub fn is_match(pattern: &[u8], text: &[u8]) -> Result<bool, ()> {
    Ok(find(pattern, text)?.is_some())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn regex_features_and_redos_safety() {
        assert_eq!(find(br"\d+", b"ver 2026!").unwrap(), Some((4, 8)));
        assert_eq!(
            find(br"^[a-z_][a-z0-9_]*$", b"sub_lang_2").unwrap(),
            Some((0, 10))
        );
        assert_eq!(find(br"^[a-z_][a-z0-9_]*$", b"9invalid").unwrap(), None);
        assert_eq!(
            find(br"(cat|dog|rust)+", b"love rustdog!").unwrap(),
            Some((5, 12))
        );
        assert!(find(b"[unclosed", b"abc").is_err());

        // Classic ReDoS pattern that hangs backtracking engines: finishes instantly in Thompson NFA.
        let evil = vec![b'a'; 40];
        assert_eq!(is_match(b"^(a+)+b$", &evil).unwrap(), false);
    }
}
