//! Encodes decoded batches as the body of an INSERT.
//!
//! All records of one layout form a Native block, which becomes a table row. Their
//! counters are a matrix with one row per observation. It is sent as UInt32 offsets
//! from per-field `origins`, and the table adds the two again on INSERT.
use super::native::{column, uint64, uint64_array, varuint};
use crate::message::saistats::{SAIStatMetadata, SAIStatsBatchMessage, SAIStatsView};
use std::{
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

/// The layouts of these batches, in order of their first record.
pub(super) fn layouts(batches: &[SAIStatsBatchMessage]) -> Vec<Fields> {
    let mut layouts: Vec<Fields> = Vec::new();
    for (_, fields, _) in records(batches) {
        // Records share the allocation that belongs to their template.
        if !layouts.iter().any(|known| Arc::ptr_eq(known, fields)) {
            layouts.push(Arc::clone(fields));
        }
    }
    layouts
}

/// Returns consecutive Zstd frames, one per block, and their number. `layouts` has the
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
    for (layout, layout_id) in layouts {
        let records: Vec<_> = records(batches)
            .filter(|(_, fields, _)| Arc::ptr_eq(fields, layout))
            .map(|(time, _, values)| (time, values))
            .collect();
        let mut rest = &records[..];
        while !rest.is_empty() {
            let ids = (first_block_no + blocks, *layout_id);
            let start = body.len();
            let mut count = rest.len();
            // The length of a block comes first, so start again if it was too long.
            while let Some(fitting) = encode_block(&mut body, &rest[..count], ids, run, level)? {
                body.truncate(start);
                count = fitting;
            }
            rest = &rest[count..];
            blocks += 1;
        }
    }
    Ok((body, blocks))
}

/// Appends a block with all these records, or returns how many of them precede the
/// first one with a value that is out of range. That one has to start another block,
/// so every UInt64 value is stored exactly.
fn encode_block(
    body: &mut Vec<u8>,
    records: &[(u64, &[u64])],
    (block_no, layout_id): (u64, u64),
    run: &[u8],
    level: i32,
) -> io::Result<Option<usize>> {
    // Wrapping arithmetic also covers counters that overflow.
    let first = records[0].1.iter();
    let origins: Vec<_> = first.map(|v| v.wrapping_sub(MAX_DECREASE)).collect();
    let mut chunk = Vec::with_capacity(CHUNK_BYTES + 4 * origins.len());
    varuint(&mut chunk, 7);
    varuint(&mut chunk, 1);
    chunk.extend_from_slice(run);
    column(&mut chunk, "block_no", "UInt64");
    uint64(&mut chunk, block_no);
    column(&mut chunk, "layout_id", "UInt64");
    uint64(&mut chunk, layout_id);
    column(&mut chunk, "timestamps_ns", "Array(UInt64)");
    uint64_array(&mut chunk, records.iter().map(|(time, _)| *time));
    column(&mut chunk, "origins", "Array(UInt64)");
    uint64_array(&mut chunk, origins.iter().copied());
    column(&mut chunk, "offsets32", "Array(Array(UInt32))");
    let ends = (0..records.len()).map(|row| ((row + 1) * origins.len()) as u64);
    uint64_array(&mut chunk, ends);

    let mut frame = Encoder::new(body, level)?;
    for (row, (_, values)) in records.iter().enumerate() {
        if !push_offsets(&mut chunk, values, &origins) {
            return Ok(Some(row));
        }
        if chunk.len() >= CHUNK_BYTES {
            frame.write_all(&chunk)?;
            chunk.clear();
        }
    }
    frame.write_all(&chunk)?;
    frame.finish()?;
    Ok(None)
}

/// Returns false if a value is out of range.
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
    used <= u64::from(u32::MAX)
}
