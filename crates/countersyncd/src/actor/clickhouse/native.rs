//! The parts of ClickHouse's Native format that this sink writes. A block starts with
//! its numbers of columns and rows. Every array column starts with the end position of
//! each array. All blocks here have one row.

pub(super) fn varuint(out: &mut Vec<u8>, mut n: usize) {
    while n >= 128 {
        out.push(n as u8 | 0x80);
        n >>= 7;
    }
    out.push(n as u8);
}

pub(super) fn string(out: &mut Vec<u8>, value: &str) {
    varuint(out, value.len());
    out.extend_from_slice(value.as_bytes());
}

/// Name and type. The values follow.
pub(super) fn column(out: &mut Vec<u8>, name: &str, kind: &str) {
    string(out, name);
    string(out, kind);
}

pub(super) fn uint64(out: &mut Vec<u8>, value: u64) {
    out.extend_from_slice(&value.to_le_bytes());
}

pub(super) fn uint64_array(out: &mut Vec<u8>, values: impl ExactSizeIterator<Item = u64>) {
    uint64(out, values.len() as u64);
    values.for_each(|value| uint64(out, value));
}

/// Reads what the functions above write.
#[cfg(test)]
pub(super) struct Reader<'a>(pub(super) &'a [u8]);

#[cfg(test)]
impl<'a> Reader<'a> {
    fn take(&mut self, n: usize) -> &'a [u8] {
        let (value, rest) = self.0.split_at(n);
        self.0 = rest;
        value
    }

    pub(super) fn varuint(&mut self) -> usize {
        let byte = usize::from(self.take(1)[0]);
        if byte < 128 {
            byte
        } else {
            byte - 128 + 128 * self.varuint()
        }
    }

    pub(super) fn string(&mut self) -> &'a str {
        let n = self.varuint();
        std::str::from_utf8(self.take(n)).unwrap()
    }

    pub(super) fn expect_column(&mut self, name: &str, kind: &str) {
        assert_eq!((self.string(), self.string()), (name, kind));
    }

    pub(super) fn uint32(&mut self) -> u32 {
        u32::from_le_bytes(self.take(4).try_into().unwrap())
    }

    pub(super) fn uint64(&mut self) -> u64 {
        u64::from_le_bytes(self.take(8).try_into().unwrap())
    }

    pub(super) fn uint64_array(&mut self) -> Vec<u64> {
        (0..self.uint64()).map(|_| self.uint64()).collect()
    }
}
