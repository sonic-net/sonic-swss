//! Encodes decoded batches as the body of an INSERT.
//!
//! All records of one layout form a Native block, which becomes a table row. Their
//! counters are a matrix with one row per observation. It is sent as UInt32 offsets
//! from per-field `origins`, and the table adds the two again on INSERT.
use super::native::{column, uint64, uint64_array, varuint};
use crate::message::saistats::{SAIStatMetadata, SAIStatsBatchMessage, SAIStatsView};
use std::{
    collections::{HashMap, HashSet},
    io::{self, Write},
    sync::Arc,
};
use zstd::stream::write::Encoder;

pub(super) type Fields = Arc<[SAIStatMetadata]>;

/// Bytes passed to Zstd at a time. They stay in the L2 cache of one core.
const CHUNK_BYTES: usize = 128 * 1024;
/// How far a gauge may fall below the first record. Counters may grow by the rest of
/// the range, 4 GB, which takes an 800 Gb/s port about 40 ms.
const MAX_DECREASE: u64 = 1 << 28;

fn records(batches: &[SAIStatsBatchMessage]) -> impl Iterator<Item = (u64, &Fields, &[u64])> {
    batches.iter().flat_map(|batch| batch.iter()).map(|record| {
        let SAIStatsView::Shared { metadata, values } = record.stats else {
            unreachable!("the IPFIX actor only sends records with a template");
        };
        (record.observation_time, metadata, values)
    })
}

/// Identifies a layout. All its records share the allocation that belongs to their template.
pub(super) fn address(fields: &Fields) -> usize {
    Arc::as_ptr(fields).cast::<()>() as usize
}

/// The layouts of these batches, in order of their first record.
pub(super) fn layouts(batches: &[SAIStatsBatchMessage]) -> Vec<Fields> {
    let mut known = HashSet::new();
    records(batches)
        .filter(|(_, fields, _)| known.insert(address(fields)))
        .map(|(_, fields, _)| Arc::clone(fields))
        .collect()
}

/// Returns the blocks, as consecutive Zstd frames, and their number. `layouts` has the
/// ID of every layout, and blocks are numbered from `first_block_no`.
pub(super) fn encode(
    batches: &[SAIStatsBatchMessage],
    layouts: &[(Fields, u64)],
    first_block_no: u64,
    run: &[u8],
    level: i32,
) -> io::Result<(Vec<u8>, u64)> {
    // Reserve two thirds of the offsets. To grow in steps costs a quarter more time.
    let points: usize = batches.iter().map(|batch| batch.counter_count()).sum();
    let mut body = Vec::with_capacity(4 * points / 3 * 2);
    let mut blocks = 0;
    let mut by_layout: HashMap<_, Vec<_>> = HashMap::new();
    for (time, fields, values) in records(batches) {
        let records = by_layout.entry(address(fields)).or_default();
        records.push((time, values));
    }
    for (fields, layout_id) in layouts {
        let mut rest = &by_layout[&address(fields)][..];
        while !rest.is_empty() {
            let ids = (first_block_no + blocks, *layout_id);
            let count = encode_block(&mut body, rest, ids, run, level)?;
            rest = &rest[count..];
            blocks += 1;
        }
    }
    Ok((body, blocks))
}

/// Appends a block with as many of these records as possible, and returns their number.
/// It ends before a value that is out of range, so every UInt64 value is stored exactly.
/// It also ends before a record that is older than the last one, because the table finds
/// blocks by the times of their first and last record.
fn encode_block(
    body: &mut Vec<u8>,
    records: &[(u64, &[u64])],
    (block_no, layout_id): (u64, u64),
    run: &[u8],
    level: i32,
) -> io::Result<usize> {
    // Wrapping arithmetic also covers counters that overflow.
    let first = records[0].1.iter();
    let origins: Vec<_> = first.map(|v| v.wrapping_sub(MAX_DECREASE)).collect();
    let start = body.len();
    let mut offsets = Encoder::new(&mut *body, level)?;
    let mut chunk = Vec::with_capacity(CHUNK_BYTES + 4 * origins.len());
    let (mut count, mut last) = (0, 0);
    for (time, values) in records {
        if *time < last || !push_offsets(&mut chunk, values, &origins) {
            break;
        }
        (count, last) = (count + 1, *time);
        if chunk.len() >= CHUNK_BYTES {
            offsets.write_all(&chunk)?;
            chunk.clear();
        }
    }
    offsets.write_all(&chunk)?;
    offsets.finish()?;

    // The rest of the block depends on the number of records, but precedes the offsets.
    let mut head = Vec::new();
    varuint(&mut head, 6);
    varuint(&mut head, 1);
    head.extend_from_slice(run);
    column(&mut head, "block_no", "UInt64");
    uint64(&mut head, block_no);
    column(&mut head, "layout_id", "UInt64");
    uint64(&mut head, layout_id);
    column(&mut head, "timestamps_ns", "Array(UInt64)");
    uint64_array(&mut head, records[..count].iter().map(|(time, _)| *time));
    column(&mut head, "origins", "Array(UInt64)");
    uint64_array(&mut head, origins.iter().copied());
    column(&mut head, "offsets32", "Array(Array(UInt32))");
    let ends = (0..count).map(|row| ((row + 1) * origins.len()) as u64);
    uint64_array(&mut head, ends);
    body.splice(start..start, zstd::bulk::compress(&head, level)?);
    Ok(count)
}

/// Appends nothing and returns false if a value is out of range.
fn push_offsets(chunk: &mut Vec<u8>, values: &[u64], origins: &[u64]) -> bool {
    let start = chunk.len();
    chunk.resize(start + 4 * values.len(), 0);
    let mut used = 0;
    let output = chunk[start..].chunks_exact_mut(4);
    for ((bytes, value), origin) in output.zip(values).zip(origins) {
        let offset = value.wrapping_sub(*origin);
        used |= offset;
        bytes.copy_from_slice(&(offset as u32).to_le_bytes());
    }
    let fits = used <= u64::from(u32::MAX);
    if !fits {
        chunk.truncate(start);
    }
    fits
}
