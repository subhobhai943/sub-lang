//! Open-addressed hash index mapping string keys to SubObject slot indices.
//!
//! Keeps SubObject property lookup and insertion O(1) once an object grows past
//! the linear-scan threshold while owning key copies safely inside Rust.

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
pub fn hash64(data: &[u8]) -> u64 {
    let mut h: u64 = 0xcbf29ce484222325;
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

impl SubFastMap {
    pub fn with_capacity(initial_cap: usize) -> Self {
        let cap = initial_cap.max(16).next_power_of_two();
        Self {
            slots: vec![Slot::empty(); cap],
            count: 0,
        }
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
