//! Open-addressed hash index mapping string keys to SubObject slot indices.
//!
//! Uses FNV-1a + Murmur3 avalanche hashing with linear probing and
//! tombstone-free backward-shift deletion so lookup, insertion, and removal
//! stay O(1) without degrading probe chains over time.

#[derive(Clone)]
struct Slot {
    hash: u64,
    key: Option<Box<[u8]>>,
    index: i32,
}

impl Slot {
    const fn empty() -> Self {
        Self {
            hash: 0,
            key: None,
            index: -1,
        }
    }
}

pub struct SubFastMap {
    slots: Vec<Slot>,
    count: usize,
}

#[inline(always)]
pub fn hash64_seeded(seed: u64, data: &[u8]) -> u64 {
    let mut h: u64 = 0xcbf29ce484222325u64 ^ seed;
    for &b in data {
        h ^= b as u64;
        h = h.wrapping_mul(0x100000001b3);
    }
    h ^= h >> 30;
    h = h.wrapping_mul(0xbf58476d1ce4e5b9);
    h ^= h >> 27;
    h = h.wrapping_mul(0x94d049bb133111eb);
    h ^= h >> 31;
    h
}

#[inline(always)]
pub fn hash64(data: &[u8]) -> u64 {
    hash64_seeded(0, data)
}

impl SubFastMap {
    pub fn with_capacity(initial_cap: usize) -> Self {
        let cap = initial_cap.max(16).next_power_of_two();
        Self {
            slots: vec![Slot::empty(); cap],
            count: 0,
        }
    }

    #[inline]
    pub fn len(&self) -> usize {
        self.count
    }

    #[inline]
    pub fn is_empty(&self) -> bool {
        self.count == 0
    }

    pub fn clear(&mut self) {
        for slot in &mut self.slots {
            slot.key = None;
            slot.hash = 0;
            slot.index = -1;
        }
        self.count = 0;
    }

    #[inline]
    pub fn get(&self, key: &[u8], hash: u64) -> i32 {
        let mask = self.slots.len() - 1;
        let mut pos = (hash as usize) & mask;
        loop {
            let slot = &self.slots[pos];
            match slot.key.as_deref() {
                None => return -1,
                Some(existing) if slot.hash == hash && existing == key => return slot.index,
                Some(_) => pos = (pos + 1) & mask,
            }
        }
    }

    pub fn insert(&mut self, key: &[u8], hash: u64, index: i32) {
        if (self.count + 1) * 10 >= self.slots.len() * 7 {
            self.grow(self.slots.len() * 2);
        }
        let mask = self.slots.len() - 1;
        let mut pos = (hash as usize) & mask;
        loop {
            let slot = &mut self.slots[pos];
            match slot.key.as_deref() {
                None => {
                    slot.hash = hash;
                    slot.key = Some(key.to_vec().into_boxed_slice());
                    slot.index = index;
                    self.count += 1;
                    return;
                }
                Some(existing) if slot.hash == hash && existing == key => {
                    slot.index = index;
                    return;
                }
                Some(_) => pos = (pos + 1) & mask,
            }
        }
    }

    /// Removes `key` using backward-shift deletion (no tombstones).
    /// Returns the removed slot's `index` (>= 0) or -1 if not found.
    pub fn remove(&mut self, key: &[u8], hash: u64) -> i32 {
        let mask = self.slots.len() - 1;
        let mut pos = (hash as usize) & mask;
        loop {
            let slot = &self.slots[pos];
            match slot.key.as_deref() {
                None => return -1,
                Some(existing) if slot.hash == hash && existing == key => break,
                Some(_) => pos = (pos + 1) & mask,
            }
        }

        let removed_index = self.slots[pos].index;
        self.slots[pos] = Slot::empty();
        self.count -= 1;

        let mut empty = pos;
        let mut cur = (pos + 1) & mask;
        while self.slots[cur].key.is_some() {
            let home = (self.slots[cur].hash as usize) & mask;
            let dist_cur = cur.wrapping_sub(home) & mask;
            let dist_empty = empty.wrapping_sub(home) & mask;
            if dist_empty < dist_cur {
                self.slots.swap(empty, cur);
                empty = cur;
            }
            cur = (cur + 1) & mask;
        }
        removed_index
    }

    fn grow(&mut self, new_cap: usize) {
        let mut new_slots = vec![Slot::empty(); new_cap];
        let mask = new_cap - 1;
        for mut slot in self.slots.drain(..) {
            if slot.key.is_some() {
                let mut pos = (slot.hash as usize) & mask;
                while new_slots[pos].key.is_some() {
                    pos = (pos + 1) & mask;
                }
                std::mem::swap(&mut new_slots[pos], &mut slot);
            }
        }
        self.slots = new_slots;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn remove_preserves_probe_chains() {
        let mut m = SubFastMap::with_capacity(16);
        for i in 0..200i32 {
            let k = format!("prop_{i}");
            let h = hash64(k.as_bytes());
            m.insert(k.as_bytes(), h, i);
        }
        assert_eq!(m.len(), 200);
        for i in (0..200i32).step_by(2) {
            let k = format!("prop_{i}");
            let h = hash64(k.as_bytes());
            assert_eq!(m.remove(k.as_bytes(), h), i);
            assert_eq!(m.remove(k.as_bytes(), h), -1);
        }
        assert_eq!(m.len(), 100);
        for i in 0..200i32 {
            let k = format!("prop_{i}");
            let h = hash64(k.as_bytes());
            let expected = if i % 2 == 0 { -1 } else { i };
            assert_eq!(m.get(k.as_bytes(), h), expected);
        }
        m.clear();
        assert!(m.is_empty());
        assert_eq!(m.get(b"prop_1", hash64(b"prop_1")), -1);
    }

    #[test]
    fn seeded_hash_differs_from_default() {
        let a = hash64(b"sub-lang");
        let b = hash64_seeded(0x9e3779b97f4a7c15, b"sub-lang");
        assert_ne!(a, b);
    }
}
