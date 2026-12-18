//! Optional lossless, per-field frame-of-reference coding for Native matrices.
//! Retain the original request until every matrix has been checked. The new
//! schema is selected only when the entire replacement is smaller and exact.
use super::{column, offset, words, Payload};
use bytes::Bytes;
use reqwest::Url;

#[derive(Clone, Copy)]
pub(super) struct Block {
    pub(super) prefix: usize,
    pub(super) width: usize,
    pub(super) rows: usize,
}

/// First reason that prevented this request from using the compact schema.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Fallback {
    Layout,
    NoSavings,
    OutOfRange,
}

pub(super) fn endpoint(raw: &Url, database: &str, table: &str) -> Url {
    // Database/table identifiers have already passed Config validation. All
    // other URL options, in particular synchronous completion, are inherited.
    let query = format!(
        "INSERT INTO {database}.{table} (source,run_id,block_no,object_names,type_ids,stat_ids,timestamps_ns,raw_values) \
         SELECT source,run_id,block_no,object_names,type_ids,stat_ids,timestamps_ns,\
         arrayMap(r -> arrayMap((b,d) -> b + toUInt64(d), origins, r), offsets32) \
         FROM input('source String,run_id String,block_no UInt64,object_names Array(String),\
         type_ids Array(UInt32),stat_ids Array(UInt32),timestamps_ns Array(UInt64),\
         origins Array(UInt64),offsets32 Array(Array(UInt32))') FORMAT Native"
    );
    let mut result = raw.clone();
    result.set_query(None);
    for (name, value) in raw.query_pairs() {
        let text = if name == "query" { &query } else { &*value };
        result.query_pairs_mut().append_pair(&name, text);
    }
    result
}

fn word(raw: &[u8]) -> u64 {
    u64::from_le_bytes(raw.try_into().expect("complete UInt64"))
}

struct Offsets(Vec<u32>);
impl AsRef<[u8]> for Offsets {
    fn as_ref(&self) -> &[u8] {
        bytemuck::cast_slice(&self.0)
    }
}

fn encode_matrix(
    raw: &[u8],
    block: Block,
    remaining: usize,
) -> Result<(Vec<u64>, Bytes), Fallback> {
    let stride = block.width.checked_mul(8).ok_or(Fallback::Layout)?;
    if stride == 0 || block.rows == 0 || stride.checked_mul(block.rows) != Some(raw.len()) {
        return Err(Fallback::Layout);
    }
    let minimum = block
        .prefix
        .checked_add(stride)
        .and_then(|n| n.checked_add(raw.len() / 2))
        .ok_or(Fallback::Layout)?;
    if minimum >= remaining {
        return Err(Fallback::NoSavings);
    }
    // Center the representable interval on the first observation, allowing
    // both decreasing gauges and UInt64 counters crossing the wrap boundary.
    let origins: Vec<u64> = raw[..stride]
        .chunks_exact(8)
        .map(|v| word(v).wrapping_sub(1u64 << 31))
        .collect();
    let mut output = Vec::with_capacity(raw.len() / 8);
    for row in raw.chunks_exact(stride) {
        let mut used = 0u64;
        output.extend(row.chunks_exact(8).zip(&origins).map(|(v, &base)| {
            let value = word(v).wrapping_sub(base);
            used |= value;
            (value as u32).to_le()
        }));
        // Discard the entire attempt as soon as any delta needs high bits.
        if used > u32::MAX as u64 {
            return Err(Fallback::OutOfRange);
        }
    }
    Ok((origins, Bytes::from_owner(Offsets(output))))
}

pub(super) fn encode(raw: &Payload) -> Result<Payload, Fallback> {
    if raw.layout.is_empty() || raw.layout.len().checked_mul(2) != Some(raw.pieces.len()) {
        return Err(Fallback::Layout);
    }
    let mut pieces = Vec::with_capacity(raw.pieces.len());
    let mut size = 0usize;
    for (&block, pair) in raw.layout.iter().zip(raw.pieces.chunks_exact(2)) {
        let header = pair[0].get(..block.prefix).ok_or(Fallback::Layout)?;
        if !matches!(header, [6 | 8, 1, ..]) {
            return Err(Fallback::Layout);
        }
        let (origins, deltas) = encode_matrix(&pair[1], block, raw.size - size)?;
        let mut h = Vec::with_capacity(block.prefix + 8 * (block.width + block.rows) + 128);
        h.extend_from_slice(header);
        h[0] += 1; // Replace raw_values with origins and offsets32.
        column(&mut h, "origins", "Array(UInt64)");
        offset(&mut h, block.width);
        words(&mut h, &origins);
        column(&mut h, "offsets32", "Array(Array(UInt32))");
        offset(&mut h, block.rows);
        for i in 1..=block.rows {
            offset(&mut h, i * block.width);
        }
        size = size
            .checked_add(h.len())
            .and_then(|n| n.checked_add(deltas.len()))
            .ok_or(Fallback::Layout)?;
        if size >= raw.size {
            return Err(Fallback::NoSavings);
        }
        pieces.push(Bytes::from(h));
        pieces.push(deltas);
    }
    Ok(Payload {
        pieces,
        size,
        counts: raw.counts,
        layout: Vec::new(),
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::actor::clickhouse_actor::{Batch, Counts, SAIStatMetadata};

    #[test]
    fn wrap_gauges_and_endpoints_remain_exact() {
        let first = [0u64, u64::MAX, 1 << 63, 123, 99];
        let input: Vec<u64> = [0i64, -2147483648, -8, 161, 2147483647]
            .iter()
            .flat_map(|&d| first.map(|x| x.wrapping_add(d as u64)))
            .collect();
        let block = Block {
            prefix: 2,
            width: 5,
            rows: 5,
        };
        let bytes: Vec<u8> = input.iter().flat_map(|v| v.to_le_bytes()).collect();
        let (base, encoded) = encode_matrix(&bytes, block, bytes.len()).unwrap();
        for (i, part) in encoded.chunks_exact(4).enumerate() {
            assert_eq!(
                base[i % 5].wrapping_add(u32::from_le_bytes(part.try_into().unwrap()) as u64),
                input[i]
            );
        }
    }

    #[test]
    fn a_single_outlier_keeps_the_complete_original_request() {
        let mut batch = Batch::default();
        for name in ["first", "second"] {
            let index = batch
                .new_lane(vec![SAIStatMetadata::new(name, 1, 2); 2].into())
                .unwrap();
            let row = &mut batch.lanes[index];
            row.times = (0..64).collect();
            row.values = vec![0; 64 * 2 * 8];
        }
        let mut raw = batch.finish_for_transport("device", "run", &mut 0, true, None);
        let matrix = raw.pieces[3].clone();
        assert!(encode(&raw).is_ok());
        for outlier in [1u64 << 31, 0u64.wrapping_sub((1u64 << 31) + 1), 1u64 << 50] {
            let mut copy = matrix.to_vec();
            let pos = copy.len() - 8;
            copy[pos..].copy_from_slice(&outlier.to_le_bytes());
            raw.pieces[3] = copy.clone().into();
            assert_eq!(encode(&raw).err(), Some(Fallback::OutOfRange));
            assert_eq!(raw.pieces[3].as_ref(), copy);
        }
    }

    #[test]
    fn malformed_or_unprofitable_layout_is_not_sent_as_for32() {
        let mut raw = Payload {
            pieces: vec![Bytes::from_static(&[8, 1]), Bytes::from_static(&[0; 8])],
            size: 10,
            counts: Counts::default(),
            layout: vec![Block {
                prefix: 2,
                width: 1,
                rows: 1,
            }],
        };
        assert_eq!(encode(&raw).err(), Some(Fallback::NoSavings));
        raw.layout[0].width = usize::MAX;
        assert_eq!(encode(&raw).err(), Some(Fallback::Layout));
        raw.layout[0].width = 0;
        assert_eq!(encode(&raw).err(), Some(Fallback::Layout));
        raw.layout[0].width = 9;
        raw.layout[0].rows = 6;
        assert_eq!(encode(&raw).err(), Some(Fallback::Layout));
    }
}
