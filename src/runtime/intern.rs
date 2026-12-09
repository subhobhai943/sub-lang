//! O(1) arena-backed string interner mapping unique byte slices to compact u32 IDs.

use crate::map::{hash64, SubFastMap};

pub struct SubInterner {
    map: SubFastMap,
    entries: Vec<Box<[u8]>>,
}

impl SubInterner {
    pub fn with_capacity(initial_cap: usize) -> Self {
        Self {
            map: SubFastMap::with_capacity(initial_cap),
            entries: Vec::with_capacity(initial_cap.max(16)),
        }
    }

    pub fn intern(&mut self, s: &[u8]) -> u32 {
        let h = hash64(s);
        let existing = self.map.get(s, h);
        if existing >= 0 {
            return existing as u32;
        }
        let id = self.entries.len() as u32;
        self.entries.push(s.to_vec().into_boxed_slice());
        self.map.insert(s, h, id as i32);
        id
    }

    pub fn get(&self, id: u32) -> Option<&[u8]> {
        self.entries.get(id as usize).map(|b| &**b)
    }

    pub fn len(&self) -> usize {
        self.entries.len()
    }

    pub fn is_empty(&self) -> bool {
        self.entries.is_empty()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn interner_deduplicates_and_resolves() {
        let mut interner = SubInterner::with_capacity(8);
        let a = interner.intern(b"identifier");
        let b = interner.intern(b"keyword");
        let c = interner.intern(b"identifier");
        assert_eq!(a, c);
        assert_ne!(a, b);
        assert_eq!(interner.len(), 2);
        assert_eq!(interner.get(a), Some(&b"identifier"[..]));
        assert_eq!(interner.get(b), Some(&b"keyword"[..]));
        assert_eq!(interner.get(99), None);
    }
}
