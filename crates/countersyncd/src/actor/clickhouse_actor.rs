//! Value-preserving, bounded ClickHouse sink. One Native block (one row) contains one
//! ordered record layout, its exact observation times and a time-major u64 matrix.
//! Layouts can be sent inline or registered once in a separate layout table.
//! All sink work runs on a private, CPU-pinned runtime. The only ingress is the
//! standard SAI stats channel shared with the other IPFIX recipients.
#[cfg(feature = "benchmark")]
pub mod benchmark;
mod catalog;
mod compression;
mod for32;
mod transport;
mod window;

use crate::message::saistats::{SAIStatMetadata, SAIStatsBatchMessage, SAIStatsRef, SAIStatsView};
use bytes::Bytes;
use reqwest::Url;
use serde::Deserialize;
use std::{
    collections::{hash_map::RandomState, HashMap},
    fmt, fs,
    hash::BuildHasher,
    io::{self, Read},
    net::SocketAddr,
    path::{Path, PathBuf},
    sync::Arc,
    thread,
    time::Duration,
};
use tokio::{
    sync::{mpsc, oneshot, Semaphore},
    task::{JoinError, JoinSet},
    time::{sleep_until, Instant},
};
use transport::{basic_auth, HttpClient, MAX_SEND_BUFFER_BYTES};

const MAX_CONFIG_BYTES: u64 = 1024 * 1024;
const MIB: usize = 1024 * 1024;
const MAX_LAYOUT_BYTES: usize = 16 * MIB;
// Keep server-side matrix transforms bounded even when many blocks share one INSERT.
const MAX_MATRIX_BYTES: usize = 64 * MIB;
const FIRST_RECONNECT_MS: u64 = 1_000;
const MAX_RECONNECT_MS: u64 = 30_000;
const MAX_COMPRESSORS: usize = 4;
const EXCEPTION_CODE: &str = "x-clickhouse-exception-code";

#[derive(Clone, Copy, Debug, Default, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
enum RequestCompression {
    None,
    Zstd,
    #[serde(rename = "zstd_fast")]
    ZstdFast,
    #[serde(rename = "for32")]
    For32,
    #[default]
    #[serde(rename = "for32_zstd")]
    For32Zstd,
    #[serde(rename = "for32_zstd_fast")]
    For32ZstdFast,
}
impl RequestCompression {
    fn has_offsets(self) -> bool {
        matches!(self, Self::For32 | Self::For32Zstd | Self::For32ZstdFast)
    }

    fn default_zstd_level(self) -> Option<i32> {
        match self {
            Self::Zstd => Some(1),
            Self::ZstdFast => Some(-3),
            Self::For32Zstd | Self::For32ZstdFast => Some(-14),
            Self::None | Self::For32 => None,
        }
    }
}

#[derive(Clone, Copy, Debug, Default, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
enum TransportErrorPolicy {
    #[default]
    Stop,
    DropAndReconnect,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Config {
    endpoint: String,
    database: String,
    table: String,
    /// Optional immutable named layouts, registered before their first data INSERT.
    layout_table: Option<String>,
    /// Use installed, table-specific HTTP handlers instead of sending SQL.
    #[serde(default)]
    predefined_queries: bool,
    source: String,
    user: String,
    password_file: PathBuf,
    ca_file: Option<PathBuf>,
    /// Optional scoped data address for the endpoint DNS name (TLS name is unchanged).
    connect_addr: Option<SocketAddr>,
    /// Effective Linux SO_SNDBUF for each outbound ClickHouse TCP socket (bytes).
    /// Omit to keep TCP send-buffer autotuning.
    tcp_send_buffer_bytes: Option<usize>,
    /// Limit the bodies handed to HTTP, independently of unacknowledged INSERTs.
    max_streaming_bodies: Option<usize>,
    /// Unsent TCP bytes per ClickHouse socket; omitted retains the kernel policy.
    tcp_notsent_lowat_bytes: Option<u32>,
    /// Per-connection SO_MAX_PACING_RATE. Omit to retain Linux's normal pacing.
    tcp_max_pacing_rate_bytes_per_second: Option<u32>,
    /// Optional ciphertext coalescing capacity per connection.
    tls_write_buffer_bytes: Option<usize>,
    cpus: Vec<usize>,
    #[serde(default = "batch_default")]
    batch_bytes: usize,
    #[serde(default = "flush_default")]
    flush_ms: u64,
    #[serde(default = "flight_default")]
    in_flight: usize,
    #[serde(default)]
    warmup_connections: usize,
    /// Defaults to for32_zstd. Use none to send raw Native blocks.
    #[serde(default)]
    compression: RequestCompression,
    /// Override the HTTP compressor's preset, independently of FOR32.
    zstd_level: Option<i32>,
    #[serde(default = "queue_default")]
    capacity: usize,
    #[serde(default = "report_default")]
    report_seconds: u64,
    #[serde(default)]
    transport_error_policy: TransportErrorPolicy,
    #[serde(default = "connect_timeout_default")]
    connect_timeout_seconds: u64,
    #[serde(default = "request_timeout_default")]
    request_timeout_seconds: u64,
}
fn batch_default() -> usize {
    32 * MIB
}
fn flush_default() -> u64 {
    100
}
fn flight_default() -> usize {
    4
}
fn queue_default() -> usize {
    64
}
fn report_default() -> u64 {
    60
}
fn connect_timeout_default() -> u64 {
    5
}
fn request_timeout_default() -> u64 {
    45
}

fn read_limited(path: &Path, limit: u64) -> Result<Vec<u8>, String> {
    let mut bytes = Vec::new();
    fs::File::open(path)
        .and_then(|f| f.take(limit + 1).read_to_end(&mut bytes))
        .map_err(|e| format!("{}: {e}", path.display()))?;
    if bytes.len() as u64 > limit {
        return Err(format!("{} exceeds {limit} bytes", path.display()));
    }
    Ok(bytes)
}

fn ident(s: &str) -> bool {
    !s.is_empty()
        && s.len() <= 128
        && !s.as_bytes()[0].is_ascii_digit()
        && s.bytes().all(|c| c.is_ascii_alphanumeric() || c == b'_')
}

fn cpu_mask(cpus: &[usize]) -> Result<libc::cpu_set_t, String> {
    // SAFETY: allowed is a writable cpu_set_t; PID 0 selects the calling thread.
    unsafe {
        let mut allowed: libc::cpu_set_t = std::mem::zeroed();
        if libc::sched_getaffinity(0, std::mem::size_of_val(&allowed), &mut allowed) != 0 {
            return Err(io::Error::last_os_error().to_string());
        }
        select_cpus(cpus, &allowed)
    }
}

fn select_cpus(cpus: &[usize], allowed: &libc::cpu_set_t) -> Result<libc::cpu_set_t, String> {
    if cpus.is_empty() {
        return Err("clickhouse cpus must contain at least one logical CPU ID".into());
    }
    // SAFETY: selected starts as an empty bitset. Every index is checked before use.
    unsafe {
        let mut selected: libc::cpu_set_t = std::mem::zeroed();
        for &cpu in cpus {
            if cpu >= libc::CPU_SETSIZE as usize || !libc::CPU_ISSET(cpu, allowed) {
                return Err(format!(
                    "clickhouse CPU {cpu} is outside the allowed affinity mask"
                ));
            }
            if libc::CPU_ISSET(cpu, &selected) {
                return Err(format!("duplicate clickhouse CPU {cpu}"));
            }
            libc::CPU_SET(cpu, &mut selected);
        }
        Ok(selected)
    }
}

#[derive(Clone)]
struct Endpoint {
    client: HttpClient,
    url: Url,
    layout_url: Option<Url>,
    auth: hyper::header::HeaderValue,
    compressors: Arc<Semaphore>,
    zstd_level: Option<i32>,
    /// Present only when the sender should attempt FOR32 before HTTP compression.
    offsets_url: Option<Url>,
}
impl Config {
    fn compression_workers(&self) -> usize {
        match self.compression {
            RequestCompression::None => 0,
            _ => self.cpus.len().min(self.in_flight).min(MAX_COMPRESSORS),
        }
    }

    fn validate(&self) -> Result<libc::cpu_set_t, String> {
        if !ident(&self.database)
            || !ident(&self.table)
            || self.source.is_empty()
            || self.source.len() > 256
            || self.user.is_empty()
        {
            return Err("invalid ClickHouse database, table, source or user".into());
        }
        if let Some(table) = &self.layout_table {
            if !ident(table) || *table == self.table {
                return Err("ClickHouse layout_table must be a distinct table identifier".into());
            }
        } else if self.predefined_queries {
            return Err("ClickHouse predefined_queries requires layout_table".into());
        }
        if let Some(level) = self.zstd_level {
            if self.compression.default_zstd_level().is_none() {
                return Err("ClickHouse zstd_level requires a Zstd compression mode".into());
            }
            let range = zstd::compression_level_range();
            if !range.contains(&level) {
                return Err(format!("ClickHouse zstd_level must be in {range:?}"));
            }
        }
        if self.warmup_connections > self.in_flight {
            return Err("ClickHouse warmup_connections must not exceed in_flight".into());
        }
        if !(MIB..=512 * MIB).contains(&self.batch_bytes)
            || !(1..=5000).contains(&self.flush_ms)
            || !(1..=16).contains(&self.in_flight)
            || self.batch_bytes as u64 * self.in_flight as u64 > 4 * 1024u64.pow(3)
            || !(1..=64).contains(&self.capacity)
            || !(1..=3600).contains(&self.report_seconds)
        {
            return Err(
                "invalid ClickHouse batch_bytes, flush_ms, in_flight, capacity or report_seconds"
                    .into(),
            );
        }
        if !(1..=300).contains(&self.connect_timeout_seconds)
            || !(self.connect_timeout_seconds..=900).contains(&self.request_timeout_seconds)
        {
            return Err("invalid ClickHouse timeouts: connect 1–300 s, request at least connect and at most 900 s".into());
        }
        if self
            .tcp_send_buffer_bytes
            .is_some_and(|n| !(4096..=MAX_SEND_BUFFER_BYTES).contains(&n))
        {
            return Err("ClickHouse tcp_send_buffer_bytes must be 4096–268435456 bytes, or omitted for autotuning".into());
        }
        window::validate(self)?;
        cpu_mask(&self.cpus)
    }
    fn endpoint(&self) -> Result<Endpoint, String> {
        let url = Url::parse(&self.endpoint).map_err(|_| "invalid ClickHouse endpoint")?;
        if url.scheme() != "https"
            || url.host_str().is_none()
            || !url.username().is_empty()
            || url.password().is_some()
            || url.query().is_some()
            || url.fragment().is_some()
        {
            return Err(
                "ClickHouse endpoint must be HTTPS without embedded credentials, query or fragment"
                    .into(),
            );
        }
        let client = HttpClient::new(self)?;
        let pw = String::from_utf8(read_limited(&self.password_file, 64 * 1024)?)
            .map_err(|_| "ClickHouse password must be UTF-8")?;
        let insert = |table: &str, columns: &str, route: &str| {
            let mut dest = url.clone();
            if self.predefined_queries {
                // Bind each route to the configured destination. Never fall back
                // to posting dynamic SQL on a missing or failed route.
                dest.path_segments_mut()
                    .expect("HTTPS URL with a host")
                    .pop_if_empty()
                    .extend([self.database.as_str(), table, route]);
            } else {
                let query = format!(
                    "INSERT INTO {}.{table} ({columns}) FORMAT Native",
                    self.database
                );
                dest.query_pairs_mut().append_pair("query", &query);
            }
            dest.query_pairs_mut()
                .append_pair("async_insert", "0")
                .append_pair("wait_end_of_query", "1");
            dest
        };
        let layout_url = self
            .layout_table
            .as_ref()
            .map(|table| insert(table, "source,run_id,layout_id,fields", "layouts"));
        let identity = if layout_url.is_some() {
            "layout_id"
        } else {
            "object_names,type_ids,stat_ids"
        };
        let samples = |values: &str, route: &str| {
            let cols = format!("source,run_id,block_no,{identity},timestamps_ns,{values}");
            let mut dest = insert(&self.table, &cols, route);
            if self.batch_bytes > 256 * MIB {
                // Allow server-side block coalescing without changing synchronous completion.
                dest.query_pairs_mut()
                    .append_pair("min_insert_block_size_bytes", &self.batch_bytes.to_string());
            }
            dest
        };
        let data_url = samples("raw_values", "raw");
        let workers = self.compression_workers();
        let offsets_url = self.compression.has_offsets().then(|| {
            if layout_url.is_some() {
                // The registered-layout table owns the restoration expression.
                samples("origins,offsets32", "for32")
            } else {
                for32::endpoint(&data_url, &self.database, &self.table)
            }
        });
        Ok(Endpoint {
            zstd_level: self
                .zstd_level
                .or_else(|| self.compression.default_zstd_level()),
            offsets_url,
            client,
            url: data_url,
            layout_url,
            auth: basic_auth(&self.user, pw.trim_end_matches(['\r', '\n'])),
            compressors: Arc::new(Semaphore::new(workers)),
        })
    }
}

fn varuint(buf: &mut Vec<u8>, mut n: usize) {
    while n >= 128 {
        buf.push(n as u8 | 0x80);
        n >>= 7;
    }
    buf.push(n as u8);
}
fn string(buf: &mut Vec<u8>, s: &str) {
    varuint(buf, s.len());
    buf.extend_from_slice(s.as_bytes());
}
fn column(header: &mut Vec<u8>, name: &str, ty: &str) {
    string(header, name);
    string(header, ty);
}
// Native serializes Array offsets as cumulative UInt64 values, not varints.
fn offset(header: &mut Vec<u8>, n: usize) {
    header.extend_from_slice(&(n as u64).to_le_bytes());
}
fn words(buf: &mut Vec<u8>, v: &[u64]) {
    #[cfg(target_endian = "little")]
    buf.extend_from_slice(bytemuck::cast_slice(v));
    #[cfg(target_endian = "big")]
    for x in v {
        buf.extend_from_slice(&x.to_le_bytes());
    }
}

// Native UInt64 and a decoded row have the same representation on little-endian
// hosts. Bytes keeps the immutable batch alive for exactly the lifetime of the
// body fragment. Re-borrow by index rather than storing a self-reference.
#[cfg(target_endian = "little")]
struct SharedRow {
    batch: SAIStatsBatchMessage,
    index: usize,
}

#[cfg(target_endian = "little")]
impl AsRef<[u8]> for SharedRow {
    fn as_ref(&self) -> &[u8] {
        let record = self.batch.iter().nth(self.index).expect("retained row");
        match record.stats {
            SAIStatsView::Shared { values, .. } => bytemuck::cast_slice(values),
            SAIStatsView::Owned(_) => unreachable!("only shared rows are retained"),
        }
    }
}

#[cfg(target_endian = "little")]
fn can_retain(batch: &SAIStatsBatchMessage) -> bool {
    // Bound index walks, fragment count per MiB and the sibling rows a single
    // slice may pin. Never pin a mixed batch for one eligible record.
    batch.record_count() <= 8
        && batch.counter_count() <= 8192
        && batch.iter().all(
            |row| matches!(row.stats, SAIStatsView::Shared { values, .. } if values.len() >= 1024),
        )
}

struct Lane {
    metadata: Arc<[SAIStatMetadata]>,
    times: Vec<u64>,
    // Completed runs, then the contiguous tail of copied values. Changing
    // between owned and shared input must not reorder samples or split blocks.
    fragments: Vec<Bytes>,
    frozen_bytes: usize,
    values: Vec<u8>,
}

impl Lane {
    fn value_bytes(&self) -> usize {
        self.frozen_bytes + self.values.len()
    }

    fn retain(&mut self, row: Bytes) {
        self.frozen_bytes += self.values.len() + row.len();
        if !self.values.is_empty() {
            self.fragments.push(std::mem::take(&mut self.values).into());
        }
        self.fragments.push(row);
    }
}

#[derive(Default)]
struct Batch {
    lanes: Vec<Lane>,
    shared: HashMap<usize, usize>,
    bytes: usize,
}
impl Batch {
    fn add(&mut self, r: SAIStatsRef<'_>) -> Result<(), String> {
        self.add_row(r, None)
    }

    fn add_row(&mut self, r: SAIStatsRef<'_>, fragment: Option<Bytes>) -> Result<(), String> {
        if r.stats.len() > MAX_LAYOUT_BYTES / 8 {
            return Err("ClickHouse record exceeds size limit".into());
        }
        let index = match r.stats {
            SAIStatsView::Shared { metadata, .. } => {
                let key = Arc::as_ptr(metadata).cast::<SAIStatMetadata>() as usize;
                match self.shared.get(&key) {
                    Some(&i) if self.lanes[i].value_bytes() < MAX_MATRIX_BYTES => i,
                    _ => {
                        let i = self.new_lane(Arc::clone(metadata))?;
                        self.shared.insert(key, i);
                        i
                    }
                }
            }
            SAIStatsView::Owned(stats) => {
                // Manual records have no template generation. Reuse an identical
                // last layout; retain distinct and duplicate fields in input order.
                if self.lanes.last().is_some_and(|l| {
                    l.value_bytes() < MAX_MATRIX_BYTES
                        && l.metadata.len() == stats.len()
                        && l.metadata.iter().zip(stats).all(|(m, s)| {
                            m.object_name == s.object_name
                                && m.type_id == s.type_id
                                && m.stat_id == s.stat_id
                        })
                }) {
                    self.lanes.len() - 1
                } else {
                    self.new_lane(
                        stats
                            .iter()
                            .map(|s| {
                                SAIStatMetadata::new(
                                    Arc::clone(&s.object_name),
                                    s.type_id,
                                    s.stat_id,
                                )
                            })
                            .collect(),
                    )?
                }
            }
        };
        let lane = &mut self.lanes[index];
        lane.times.push(r.observation_time);
        match r.stats {
            SAIStatsView::Shared { values, .. } => match fragment {
                Some(bytes) => lane.retain(bytes),
                None => words(&mut lane.values, values),
            },
            SAIStatsView::Owned(stats) => {
                for s in stats {
                    lane.values.extend_from_slice(&s.counter.to_le_bytes());
                }
            }
        }
        // One timestamp and one nested Native offset per observation.
        self.bytes += 16 + 8 * r.stats.len();
        Ok(())
    }
    fn new_lane(&mut self, metadata: Arc<[SAIStatMetadata]>) -> Result<usize, String> {
        // A template can refer to the same long name many times. Its expanded
        // wire layout must fit, independently of the size of the upstream Arc.
        let size = metadata
            .iter()
            .try_fold(0usize, |n, m| {
                n.checked_add(m.object_name.len())?.checked_add(18)
            })
            .filter(|&n| n <= MAX_LAYOUT_BYTES)
            .ok_or("ClickHouse layout exceeds 16 MiB")?;
        // Covers the largest allowed source (256 B), run UUID, Native type
        // descriptors and outer offsets. A size flush may overshoot by one record.
        self.bytes += 640 + size;
        self.lanes.push(Lane {
            metadata,
            times: Vec::new(),
            fragments: Vec::new(),
            frozen_bytes: 0,
            values: Vec::new(),
        });
        Ok(self.lanes.len() - 1)
    }
    #[cfg(test)]
    fn finish(self, source: &str, run: &str, next: &mut u64) -> Payload {
        self.finish_for_transport(source, run, next, false, None)
    }
    fn finish_for_transport(
        self,
        source: &str,
        run: &str,
        next: &mut u64,
        track_layout: bool,
        layout_ids: Option<&[u64]>,
    ) -> Payload {
        let mut p = Payload {
            layout: Vec::new(),
            pieces: Vec::with_capacity(self.lanes.len() * 2),
            size: 0,
            counts: Counts {
                inserts: 1,
                ..Default::default()
            },
        };
        for (index, lane) in self.lanes.into_iter().enumerate() {
            let mut h = Vec::new();
            // Revision 0: a registered layout replaces three arrays with one ID.
            varuint(&mut h, if layout_ids.is_some() { 6 } else { 8 });
            varuint(&mut h, 1);
            column(&mut h, "source", "String");
            string(&mut h, source);
            column(&mut h, "run_id", "String");
            string(&mut h, run);
            column(&mut h, "block_no", "UInt64");
            h.extend_from_slice(&next.to_le_bytes());
            *next += 1;
            let m = &lane.metadata;
            if let Some(ids) = layout_ids {
                column(&mut h, "layout_id", "UInt64");
                h.extend_from_slice(&ids[index].to_le_bytes());
            } else {
                column(&mut h, "object_names", "Array(String)");
                offset(&mut h, m.len());
                for f in m.iter() {
                    string(&mut h, &f.object_name);
                }
                column(&mut h, "type_ids", "Array(UInt32)");
                offset(&mut h, m.len());
                for f in m.iter() {
                    h.extend_from_slice(&f.type_id.to_le_bytes());
                }
                column(&mut h, "stat_ids", "Array(UInt32)");
                offset(&mut h, m.len());
                for f in m.iter() {
                    h.extend_from_slice(&f.stat_id.to_le_bytes());
                }
            }
            column(&mut h, "timestamps_ns", "Array(UInt64)");
            offset(&mut h, lane.times.len());
            words(&mut h, &lane.times);
            if track_layout {
                p.layout.push(for32::Block {
                    prefix: h.len(),
                    width: m.len(),
                    rows: lane.times.len(),
                });
            }
            column(&mut h, "raw_values", "Array(Array(UInt64))");
            offset(&mut h, lane.times.len());
            for t in 1..=lane.times.len() {
                offset(&mut h, t * m.len());
            }
            p.counts.blocks += 1;
            p.counts.records += lane.times.len() as u64;
            p.counts.points += (lane.value_bytes() / 8) as u64;
            p.size += h.len() + lane.value_bytes();
            p.pieces.push(h.into());
            debug_assert!(!track_layout || lane.fragments.is_empty());
            p.pieces.extend(lane.fragments);
            if !lane.values.is_empty() || lane.frozen_bytes == 0 {
                // FOR32 needs a header/matrix pair even for an empty record.
                p.pieces.push(lane.values.into());
            }
        }
        p
    }
}

#[derive(Default, Debug, Clone, Copy)]
pub struct Counts {
    pub inserts: u64,
    pub blocks: u64,
    pub records: u64,
    pub points: u64,
    pub last_ack_ns: u64,
    pub native_bytes: u64,
    pub body_bytes: u64,
    pub fallbacks: FallbackStats,
    pub delivery: DeliveryStats,
}
impl Counts {
    fn add(&mut self, c: Counts) {
        self.inserts += c.inserts;
        self.blocks += c.blocks;
        self.records += c.records;
        self.points += c.points;
        self.last_ack_ns = self.last_ack_ns.max(c.last_ack_ns);
        self.native_bytes += c.native_bytes;
        self.body_bytes += c.body_bytes;
    }

    // Pending tasks only have a shape, not an ACK timestamp or wire sizes.
    fn retire(&mut self, c: Counts) {
        self.inserts -= c.inserts;
        self.blocks -= c.blocks;
        self.records -= c.records;
        self.points -= c.points;
    }
}

/// Only count stages requested but bypassed on acknowledged INSERTs. An
/// INSERT can be in both sets, so the two point counts must not be summed.
#[derive(Default, Debug, Clone, Copy)]
pub struct FallbackStats {
    pub for32_inserts: u64,
    pub for32_points: u64,
    pub for32_out_of_range: u64,
    pub for32_no_savings: u64,
    pub for32_layout: u64,
    pub zstd_inserts: u64,
    pub zstd_points: u64,
}
impl FallbackStats {
    fn record(&mut self, receipt: &InsertReceipt, points: u64) {
        if let Some(reason) = receipt.for32_fallback {
            self.for32_inserts += 1;
            self.for32_points += points;
            match reason {
                for32::Fallback::OutOfRange => self.for32_out_of_range += 1,
                for32::Fallback::NoSavings => self.for32_no_savings += 1,
                for32::Fallback::Layout => self.for32_layout += 1,
            }
        }
        if receipt.zstd_fallback {
            self.zstd_inserts += 1;
            self.zstd_points += points;
        }
    }
}
impl fmt::Display for FallbackStats {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "for32_fallback_inserts={} for32_fallback_points={} for32_out_of_range={} for32_no_savings={} for32_layout={} zstd_fallback_inserts={} zstd_fallback_points={}",
            self.for32_inserts, self.for32_points, self.for32_out_of_range, self.for32_no_savings,
            self.for32_layout, self.zstd_inserts, self.zstd_points)
    }
}

/// Discarded observations never entered an HTTP request. Unconfirmed INSERTs
/// may have committed or been cancelled at shutdown. Neither contributes to ACKs.
#[derive(Default, Debug, Clone, Copy)]
pub struct DeliveryStats {
    pub discarded_records: u64,
    pub discarded_points: u64,
    pub unconfirmed_inserts: u64,
    pub unconfirmed_blocks: u64,
    pub unconfirmed_records: u64,
    pub unconfirmed_points: u64,
    pub reconnects: u64,
}
impl DeliveryStats {
    fn discard(&mut self, records: usize, points: usize) {
        self.discarded_records += records as u64;
        self.discarded_points += points as u64;
    }
    fn unconfirmed(&mut self, c: Counts) {
        self.unconfirmed_inserts += c.inserts;
        self.unconfirmed_blocks += c.blocks;
        self.unconfirmed_records += c.records;
        self.unconfirmed_points += c.points;
    }
}
impl fmt::Display for DeliveryStats {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "discarded_records={} discarded_points={} unconfirmed_inserts={} unconfirmed_blocks={} unconfirmed_records={} unconfirmed_points={} reconnects={}",
            self.discarded_records, self.discarded_points, self.unconfirmed_inserts, self.unconfirmed_blocks,
            self.unconfirmed_records, self.unconfirmed_points, self.reconnects)
    }
}

#[derive(Clone, Debug)]
enum InsertError {
    NotSent(String),
    Unavailable(String),
    Fatal(String),
}
impl InsertError {
    fn transport(e: reqwest::Error) -> Self {
        if e.is_builder() {
            return Self::Fatal(e.without_url().to_string());
        }
        let reason = if e.is_timeout() {
            "timeout"
        } else if e.is_connect() {
            "connection"
        } else {
            "transport"
        };
        Self::Unavailable(format!("ClickHouse {reason}: {}", e.without_url()))
    }
    fn response(status: reqwest::StatusCode, exception: Option<u16>, detail: &str) -> Self {
        let message = match exception {
            Some(code) => format!("ClickHouse INSERT ({status}) exception_code={code}: {detail}"),
            None => format!("ClickHouse INSERT ({status}): {detail}"),
        };
        match (status.as_u16(), exception) {
            (408 | 429 | 502 | 503 | 504, _) => Self::Unavailable(message),
            // TOO_MANY_SIMULTANEOUS_QUERIES, MEMORY_LIMIT_EXCEEDED, TOO_MANY_PARTS,
            // QUERY_WAS_CANCELLED (including shutdown during an INSERT).
            (500, Some(202 | 241 | 252 | 394)) => Self::Unavailable(message),
            _ => Self::Fatal(message),
        }
    }
}

// ClickHouse also returns 500 for permanent schema errors. Require one
// unambiguous numeric exception header. Never infer it from the body.
fn exception_code(headers: &reqwest::header::HeaderMap) -> Option<u16> {
    let mut codes = headers.get_all(EXCEPTION_CODE).iter();
    let code = codes.next()?.to_str().ok()?;
    if codes.next().is_some() || code.starts_with(['+', '0']) {
        return None;
    }
    code.parse().ok()
}

struct Payload {
    layout: Vec<for32::Block>,
    pieces: Vec<Bytes>,
    size: usize,
    counts: Counts,
}
struct InsertReceipt {
    stamp: u64,
    native_bytes: u64,
    body_bytes: u64,
    for32_fallback: Option<for32::Fallback>,
    zstd_fallback: bool,
}

async fn upload(endpoint: Arc<Endpoint>, p: Payload) -> Result<InsertReceipt, InsertError> {
    let native_bytes = p.size as u64;
    // Compression is CPU work. Bound competing compressors without consuming
    // the runtime's network workers or its remaining blocking slot for DNS.
    let use_offsets = endpoint.offsets_url.is_some();
    let zstd_level = endpoint.zstd_level;
    let (p, compressed, fallback) = if use_offsets || zstd_level.is_some() {
        let permit = Arc::clone(&endpoint.compressors)
            .acquire_owned()
            .await
            .map_err(|e| InsertError::Fatal(format!("ClickHouse compression unavailable: {e}")))?;
        tokio::task::spawn_blocking(move || {
            let _permit = permit;
            let (p, fallback) = if use_offsets {
                match for32::encode(&p) {
                    Ok(small) => {
                        drop(p);
                        (small, None)
                    }
                    Err(reason) => (p, Some(reason)),
                }
            } else {
                (p, None)
            };
            let (wire, zstd) = match zstd_level {
                Some(level) => compression::encode(p, level)?,
                None => (p, false),
            };
            Ok::<_, io::Error>((wire, zstd, fallback))
        })
        .await
        .map_err(|e| InsertError::Fatal(format!("ClickHouse compression worker: {e}")))?
        .map_err(|e| InsertError::Fatal(format!("ClickHouse compression: {e}")))?
    } else {
        (p, false, None)
    };
    let body_bytes = p.size as u64;
    let url = match &endpoint.offsets_url {
        Some(url) if fallback.is_none() => url,
        _ => &endpoint.url,
    };
    let stamp = send_body(&endpoint, url, p.pieces, p.size, compressed).await?;
    Ok(InsertReceipt {
        stamp,
        native_bytes,
        body_bytes,
        for32_fallback: fallback,
        zstd_fallback: zstd_level.is_some() && !compressed,
    })
}

async fn send_body(
    endpoint: &Endpoint,
    url: &Url,
    pieces: Vec<Bytes>,
    size: usize,
    compressed: bool,
) -> Result<u64, InsertError> {
    // Waiting for a body slot and performing HTTP share one deadline. Until
    // the permit is granted, HTTP has never seen this request.
    let deadline = Instant::now() + endpoint.client.request_timeout;
    let chunks = tokio::time::timeout_at(deadline, endpoint.client.send_window.acquire(pieces))
        .await
        .map_err(|_| InsertError::NotSent("ClickHouse timeout waiting for body slot".into()))??;
    let body = reqwest::Body::wrap_stream(tokio_stream::iter(chunks));
    tokio::time::timeout_at(deadline, upload_once(endpoint, url, body, size, compressed))
        .await
        .map_err(|_| {
            InsertError::Unavailable(
                "ClickHouse timeout: INSERT did not finish before its deadline".into(),
            )
        })?
}

async fn upload_once(
    endpoint: &Endpoint,
    url: &Url,
    body: reqwest::Body,
    size: usize,
    compressed: bool,
) -> Result<u64, InsertError> {
    let mut response = endpoint
        .client
        .post(url, &endpoint.auth, body, size, compressed)
        .await?;
    let status = response.status();
    let exception = exception_code(response.headers());
    let success =
        status == reqwest::StatusCode::OK && !response.headers().contains_key(EXCEPTION_CODE);
    let mut diagnostic = Vec::new();
    while let Some(bytes) = response.chunk().await.map_err(|e| {
        if success {
            InsertError::transport(e)
        } else {
            InsertError::response(status, exception, "incomplete error response")
        }
    })? {
        diagnostic.extend_from_slice(&bytes[..bytes.len().min(1024 - diagnostic.len())]);
        if diagnostic.len() == 1024 {
            break;
        }
    }
    if !success || !diagnostic.is_empty() {
        return Err(InsertError::response(
            status,
            exception,
            &String::from_utf8_lossy(&diagnostic),
        ));
    }
    let mut stamp = libc::timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    // SAFETY: stamp is valid writable storage for CLOCK_MONOTONIC on Linux.
    if unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut stamp) } != 0 {
        return Err(InsertError::Fatal(io::Error::last_os_error().to_string()));
    }
    Ok(stamp.tv_sec as u64 * 1_000_000_000 + stamp.tv_nsec as u64)
}

type Attempt = (Counts, Result<InsertReceipt, InsertError>);

#[derive(Clone, Copy)]
enum Link {
    Online,
    Waiting(Instant),
    Probing,
}
impl Link {
    fn name(self) -> &'static str {
        match self {
            Self::Online => "online",
            Self::Waiting(_) => "backoff",
            Self::Probing => "probing",
        }
    }
}

struct Exporter {
    cfg: Config,
    input: mpsc::Receiver<SAIStatsBatchMessage>,
    endpoint: Arc<Endpoint>,
    run: String,
    batch: Batch,
    catalog: Option<catalog::Catalog>,
    deadline: Instant,
    next: u64,
    pending: JoinSet<Attempt>,
    outstanding: Counts,
    totals: Counts,
    #[cfg(feature = "benchmark")]
    dequeued_points: u64,
    link: Link,
    retry_cap_ms: u64,
    jitter: RandomState,
}
impl Exporter {
    fn new(
        cfg: Config,
        input: mpsc::Receiver<SAIStatsBatchMessage>,
        endpoint: Endpoint,
        run: String,
    ) -> Self {
        Self {
            catalog: cfg
                .layout_table
                .as_ref()
                .map(|_| catalog::Catalog::default()),
            cfg,
            input,
            endpoint: Arc::new(endpoint),
            run,
            batch: Batch::default(),
            deadline: Instant::now(),
            next: 0,
            pending: JoinSet::new(),
            outstanding: Counts::default(),
            totals: Counts::default(),
            #[cfg(feature = "benchmark")]
            dequeued_points: 0,
            link: Link::Online,
            retry_cap_ms: FIRST_RECONNECT_MS,
            jitter: RandomState::new(),
        }
    }

    fn discard_queued(&mut self) {
        // Snapshot the bounded queue: never chase a producer indefinitely.
        for _ in 0..self.input.len() {
            if let Ok(b) = self.input.try_recv() {
                #[cfg(feature = "benchmark")]
                {
                    self.dequeued_points += b.counter_count() as u64;
                }
                self.totals
                    .delivery
                    .discard(b.record_count(), b.counter_count());
            }
        }
    }

    fn backoff(&mut self, reason: &str) {
        for lane in std::mem::take(&mut self.batch).lanes {
            self.totals
                .delivery
                .discard(lane.times.len(), lane.value_bytes() / 8);
        }
        self.discard_queued();
        let half = self.retry_cap_ms / 2;
        let delay = half
            + self
                .jitter
                .hash_one(self.totals.delivery.unconfirmed_inserts)
                % (half + 1);
        self.retry_cap_ms = (self.retry_cap_ms * 2).min(MAX_RECONNECT_MS);
        self.link = Link::Waiting(Instant::now() + Duration::from_millis(delay));
        log::warn!(
            "ClickHouse unavailable run={} next_probe_after_ms={} {}: {}",
            self.run,
            delay,
            self.totals.delivery,
            reason
        );
    }

    fn complete(&mut self, joined: Result<Attempt, JoinError>) -> Result<(), String> {
        let (mut shape, outcome) = joined.map_err(|e| e.to_string())?;
        self.outstanding.retire(shape);
        match outcome {
            Ok(receipt) => {
                shape.last_ack_ns = receipt.stamp;
                shape.native_bytes = receipt.native_bytes;
                shape.body_bytes = receipt.body_bytes;
                #[cfg(feature = "benchmark")]
                log::info!("Benchmark INSERT ACK run={} at_ns={} blocks={} records={} points={} native_bytes={} body_bytes={}",
                    self.run, receipt.stamp, shape.blocks, shape.records, shape.points, receipt.native_bytes, receipt.body_bytes);
                self.totals.add(shape);
                self.totals.fallbacks.record(&receipt, shape.points);
                // A probe is sent only after every old request has retired.
                // Therefore a late ACK from the old pool cannot reopen the gate.
                if matches!(self.link, Link::Probing) {
                    self.discard_queued();
                    self.link = Link::Online;
                    self.retry_cap_ms = FIRST_RECONNECT_MS;
                    self.totals.delivery.reconnects += 1;
                    log::info!(
                        "ClickHouse reconnected run={} {}",
                        self.run,
                        self.totals.delivery
                    );
                }
            }
            Err(error) => {
                let message = match error {
                    InsertError::Fatal(message) => return Err(message),
                    InsertError::Unavailable(message) => {
                        self.totals.delivery.unconfirmed(shape);
                        message
                    }
                    InsertError::NotSent(message) => {
                        self.totals.delivery.discarded_records += shape.records;
                        self.totals.delivery.discarded_points += shape.points;
                        message
                    }
                };
                if self.cfg.transport_error_policy == TransportErrorPolicy::Stop {
                    return Err(message);
                }
                if !matches!(self.link, Link::Waiting(_)) {
                    self.backoff(&message);
                }
            }
        }
        Ok(())
    }

    fn dispatch(&mut self, batch: Batch) -> Result<(), String> {
        let plan = self
            .catalog
            .as_mut()
            .map(|c| c.prepare(&batch, &self.cfg.source, &self.run))
            .transpose()?;
        let payload = batch.finish_for_transport(
            &self.cfg.source,
            &self.run,
            &mut self.next,
            self.endpoint.offsets_url.is_some(),
            plan.as_ref().map(|p| p.ids.as_slice()),
        );
        let shape = payload.counts;
        self.outstanding.add(shape);
        let endpoint = Arc::clone(&self.endpoint);
        self.pending.spawn(async move {
            if let Some(plan) = plan {
                if let Err(error) = plan.ensure(&endpoint).await {
                    return (shape, Err(error));
                }
            }
            (shape, upload(endpoint, payload).await)
        });
        Ok(())
    }

    async fn flush(&mut self) -> Result<(), String> {
        if self.batch.lanes.is_empty() {
            return Ok(());
        }
        if self.pending.len() >= self.cfg.in_flight {
            if let Some(done) = self.pending.join_next().await {
                self.complete(done)?;
            }
        }
        // A failure observed while waiting for capacity also discarded this batch.
        if !self.batch.lanes.is_empty() {
            let batch = std::mem::take(&mut self.batch);
            self.dispatch(batch)?;
        }
        Ok(())
    }

    fn while_disconnected(&mut self, b: &SAIStatsBatchMessage) -> Result<(), String> {
        let due = matches!(self.link, Link::Waiting(at) if Instant::now() >= at);
        if !due || !self.pending.is_empty() || b.is_empty() {
            self.totals
                .delivery
                .discard(b.record_count(), b.counter_count());
            return Ok(());
        }
        // A fresh TCP/TLS pool; send one *new* record through the actual INSERT
        // endpoint. No /ping, extra DB grant or old payload replay.
        let record = b.iter().next().expect("nonempty batch");
        let client = HttpClient::new(&self.cfg)?;
        Arc::make_mut(&mut self.endpoint).client = client;
        if let Some(catalog) = &mut self.catalog {
            catalog.invalidate();
        }
        let mut probe = Batch::default();
        probe.add(record)?;
        self.totals
            .delivery
            .discard(b.record_count() - 1, b.counter_count() - record.stats.len());
        self.link = Link::Probing;
        self.dispatch(probe)?;
        log::info!("ClickHouse reconnect probe run={}", self.run);
        Ok(())
    }

    async fn accept(&mut self, b: SAIStatsBatchMessage) -> Result<(), String> {
        #[cfg(feature = "benchmark")]
        {
            self.dequeued_points += b.counter_count() as u64;
        }
        if !matches!(self.link, Link::Online) {
            return self.while_disconnected(&b);
        }
        // FOR32 needs a contiguous matrix; raw and Zstd accept a sequence of
        // fragments. All three use the same header, flush and delivery logic.
        #[cfg(target_endian = "little")]
        let retain = self.endpoint.offsets_url.is_none() && can_retain(&b);
        let mut remaining = b.counter_count();
        for (index, record) in b.iter().enumerate() {
            if self.batch.lanes.is_empty() {
                self.deadline = Instant::now() + Duration::from_millis(self.cfg.flush_ms);
            }
            #[cfg(target_endian = "little")]
            let fragment = retain.then(|| {
                Bytes::from_owner(SharedRow {
                    batch: Arc::clone(&b),
                    index,
                })
            });
            #[cfg(target_endian = "big")]
            let fragment = None;
            self.batch.add_row(record, fragment)?;
            remaining -= record.stats.len();
            if self.batch.bytes >= self.cfg.batch_bytes {
                self.flush().await?;
                if !matches!(self.link, Link::Online) {
                    self.totals
                        .delivery
                        .discard(b.record_count() - index - 1, remaining);
                    break;
                }
            }
        }
        Ok(())
    }

    async fn run(mut self) -> Result<Counts, String> {
        let mut report = tokio::time::interval(Duration::from_secs(self.cfg.report_seconds));
        report.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
        log::info!(
            "ClickHouse actor ready run={} cpus={:?} for32={} zstd_level={} predefined_queries={}",
            self.run,
            self.cfg.cpus,
            self.endpoint.offsets_url.is_some(),
            self.endpoint
                .zstd_level
                .map_or_else(|| "off".into(), |n| n.to_string()),
            self.cfg.predefined_queries
        );
        loop {
            tokio::select! {
                biased;
                _ = report.tick() => {
                    let c = &self.totals;
                    log::info!("ClickHouse ACK run={} inserts={} blocks={} records={} points={} queue={} inflight={} link={} {} native_bytes={} body_bytes={} {}",
                        self.run, c.inserts, c.blocks, c.records, c.points, self.input.len(), self.pending.len(), self.link.name(), c.delivery, c.native_bytes, c.body_bytes, c.fallbacks);
                }
                result = self.pending.join_next(), if !self.pending.is_empty() => {
                    if let Some(done) = result { self.complete(done)?; }
                }
                _ = sleep_until(self.deadline), if !self.batch.lanes.is_empty() => {
                    self.flush().await?;
                }
                received = self.input.recv() => {
                    let Some(b) = received else { break; };
                    self.accept(b).await?;
                }
            }
        }
        self.flush().await?;
        // During an outage shutdown must not wait for backoff/probes. Retain
        // already available ACKs; a cancelled request is conservatively unconfirmed.
        while !self.pending.is_empty() {
            if !matches!(self.link, Link::Online) {
                self.pending.abort_all();
            }
            if let Some(done) = self.pending.join_next().await {
                if done.as_ref().is_err_and(|e| e.is_cancelled()) {
                    continue;
                }
                self.complete(done)?;
            }
        }
        let c = &mut self.totals;
        // Only cancelled tasks are left. Completed pre-HTTP timeouts have
        // already been counted as discarded and must not be counted again.
        c.delivery.unconfirmed(self.outstanding);
        #[cfg(feature = "benchmark")]
        log::info!("Benchmark sink dequeued points={}", self.dequeued_points);
        log::info!("ClickHouse drained run={} inserts={} blocks={} records={} points={} last_ack_ns={} link={} {} native_bytes={} body_bytes={} {}",
            self.run,c.inserts,c.blocks,c.records,c.points,c.last_ack_ns,self.link.name(),c.delivery,c.native_bytes,c.body_bytes,c.fallbacks);
        Ok(self.totals)
    }
}

async fn consume(
    cfg: Config,
    input: mpsc::Receiver<SAIStatsBatchMessage>,
) -> Result<Counts, String> {
    let endpoint = cfg.endpoint()?;
    if cfg.warmup_connections != 0 {
        endpoint
            .client
            .warm_pool(
                &endpoint.url,
                &endpoint.auth,
                cfg.warmup_connections,
                Duration::from_secs(cfg.connect_timeout_seconds.min(5)),
            )
            .await;
    }
    let run = fs::read_to_string("/proc/sys/kernel/random/uuid").map_err(|e| e.to_string())?;
    Exporter::new(cfg, input, endpoint, run.trim().to_owned())
        .run()
        .await
}

pub type Completion = oneshot::Receiver<Result<Counts, String>>;
fn load(path: &Path) -> Result<Config, String> {
    serde_yaml::from_slice(&read_limited(path, MAX_CONFIG_BYTES)?)
        .map_err(|e| format!("invalid ClickHouse config: {e}"))
}

pub fn start(path: &Path) -> Result<(mpsc::Sender<SAIStatsBatchMessage>, Completion), String> {
    let cfg = load(path)?;
    let mask = cfg.validate()?;
    let (sender, rx) = mpsc::channel(cfg.capacity);
    let (done, completion) = oneshot::channel();
    thread::Builder::new()
        .name("ch-actor".into())
        .spawn(move || {
            let result = (|| {
                // SAFETY: pin this new thread before creating any runtime/TLS/DNS
                // helpers. Linux descendants inherit the same configured mask.
                if unsafe { libc::sched_setaffinity(0, std::mem::size_of_val(&mask), &mask) } != 0 {
                    return Err(io::Error::last_os_error().to_string());
                }
                let runtime = tokio::runtime::Builder::new_multi_thread()
                    .worker_threads(cfg.cpus.len())
                    .max_blocking_threads(1 + cfg.compression_workers())
                    .thread_name("ch-worker")
                    .enable_all()
                    .build()
                    .map_err(|e| e.to_string())?;
                runtime.block_on(consume(cfg, rx))
            })();
            let _ = done.send(result);
        })
        .map_err(|e| e.to_string())?;
    Ok((sender, completion))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::message::saistats::{SAIStat, SAIStatsBatch};

    fn vint(i: &mut &[u8]) -> usize {
        let mut v = 0;
        for shift in (0..64).step_by(7) {
            let x = i[0];
            *i = &i[1..];
            v |= usize::from(x & 127) << shift;
            if x < 128 {
                return v;
            }
        }
        panic!("bad unsigned length")
    }
    fn text<'a>(i: &mut &'a [u8]) -> &'a [u8] {
        let n = vint(i);
        let (v, r) = i.split_at(n);
        *i = r;
        v
    }
    fn num<const N: usize>(i: &mut &[u8]) -> [u8; N] {
        let (x, r) = i.split_at(N);
        *i = r;
        x.try_into().unwrap()
    }
    fn arr<T>(i: &mut &[u8], f: impl Fn(&mut &[u8]) -> T) -> Vec<T> {
        let n = u64::from_le_bytes(num(i));
        (0..n).map(|_| f(i)).collect()
    }

    #[test]
    fn native_preserves_layout_identity_values_and_source_times() {
        let m: Arc<[SAIStatMetadata]> = vec![
            SAIStatMetadata::new("port", 1, 0),
            SAIStatMetadata::new("port", 1, 0),
        ]
        .into();
        let mut input = SAIStatsBatch::default();
        input.push_shared_record(u64::MAX, m.clone(), [0, u64::MAX]);
        input.push_record(7, [SAIStat::new("new", 21, 99, 42)]);
        input.push_shared_record(1, m, [5, 0]);
        let mut b = Batch::default();
        for r in input.iter() {
            b.add(r).unwrap();
        }
        let mut seq = 9;
        let body = b.finish("device", "run", &mut seq);
        assert_eq!((seq, body.counts.records, body.counts.points), (11, 3, 5));
        let all: Vec<u8> = body.pieces.iter().flat_map(|x| x.iter().copied()).collect();
        assert_eq!(body.size, all.len());
        let mut i = all.as_slice();
        for (no, labels, types, stats, times, values) in [
            (
                9,
                vec!["port", "port"],
                vec![1, 1],
                vec![0, 0],
                vec![u64::MAX, 1],
                vec![0, u64::MAX, 5, 0],
            ),
            (10, vec!["new"], vec![21], vec![99], vec![7], vec![42]),
        ] {
            let col = |i: &mut &[u8], name: &[u8], ty: &[u8]| {
                assert_eq!(text(i), name);
                assert_eq!(text(i), ty);
            };
            assert_eq!((vint(&mut i), vint(&mut i)), (8, 1));
            col(&mut i, b"source", b"String");
            assert_eq!(text(&mut i), b"device");
            col(&mut i, b"run_id", b"String");
            assert_eq!(text(&mut i), b"run");
            col(&mut i, b"block_no", b"UInt64");
            assert_eq!(u64::from_le_bytes(num(&mut i)), no);
            col(&mut i, b"object_names", b"Array(String)");
            assert_eq!(
                arr(&mut i, |x| String::from_utf8(text(x).to_vec()).unwrap()),
                labels
            );
            col(&mut i, b"type_ids", b"Array(UInt32)");
            assert_eq!(arr(&mut i, |x| u32::from_le_bytes(num(x))), types);
            col(&mut i, b"stat_ids", b"Array(UInt32)");
            assert_eq!(arr(&mut i, |x| u32::from_le_bytes(num(x))), stats);
            col(&mut i, b"timestamps_ns", b"Array(UInt64)");
            assert_eq!(arr(&mut i, |x| u64::from_le_bytes(num(x))), times);
            col(&mut i, b"raw_values", b"Array(Array(UInt64))");
            assert_eq!(
                arr(&mut i, |x| u64::from_le_bytes(num(x))),
                (1..=times.len())
                    .map(|t| (t * labels.len()) as u64)
                    .collect::<Vec<_>>()
            );
            assert_eq!(
                (0..values.len())
                    .map(|_| u64::from_le_bytes(num(&mut i)))
                    .collect::<Vec<_>>(),
                values
            );
        }
        assert!(i.is_empty());
    }
    #[test]
    fn selects_distinct_permitted_cpus_without_a_two_cpu_limit() {
        // A sparse fixture also exercises large masks on CI runners with few CPUs.
        unsafe {
            let mut allowed: libc::cpu_set_t = std::mem::zeroed();
            for cpu in [1, 3, 5, 7, 9] {
                libc::CPU_SET(cpu, &mut allowed);
            }
            for cpus in [&[3][..], &[5, 1], &[7, 1, 9, 3]] {
                let selected = select_cpus(cpus, &allowed).unwrap();
                assert_eq!(libc::CPU_COUNT(&selected) as usize, cpus.len());
                assert!(cpus.iter().all(|&cpu| libc::CPU_ISSET(cpu, &selected)));
            }
            for cpus in [&[][..], &[1, 3, 1], &[3, 2], &[usize::MAX]] {
                assert!(select_cpus(cpus, &allowed).is_err());
            }
        }
    }

    #[test]
    fn validates_identifiers() {
        assert!(ident("hft_blocks"));
        assert!(!ident("table; SELECT 1"));
        assert!(!ident("1a"));
    }

    #[test]
    fn named_layouts_use_synchronous_inserts_with_optional_zstd_override() {
        let dir = tempfile::tempdir().unwrap();
        let password = dir.path().join("pw");
        fs::write(&password, b"unit-test").unwrap();
        let profile = "endpoint: https://localhost
database: default
table: hft_samples
layout_table: hft_layouts
source: device
user: test
password_file: unused
cpus: [0]";
        for (codec, mode) in [
            ("", RequestCompression::For32Zstd),
            ("compression: for32_zstd", RequestCompression::For32Zstd),
            (
                "compression: for32_zstd_fast",
                RequestCompression::For32ZstdFast,
            ),
        ] {
            for (settings, expected) in [("", -14), ("zstd_level: -3", -3)] {
                let mut cfg: Config =
                    serde_yaml::from_str(&format!("{profile}\n{codec}\n{settings}")).unwrap();
                assert_eq!(cfg.compression, mode);
                cfg.password_file = password.clone();
                let ep = cfg.endpoint().unwrap();
                assert_eq!(ep.zstd_level, Some(expected));
                for (url, table, columns) in [
                    (ep.layout_url.unwrap(), "hft_layouts", "layout_id,fields"),
                    (ep.url, "hft_samples", "timestamps_ns,raw_values"),
                    (ep.offsets_url.unwrap(), "hft_samples", "origins,offsets32"),
                ] {
                    assert_eq!(url.path(), "/");
                    let query: HashMap<_, _> = url.query_pairs().into_owned().collect();
                    assert!(query["query"].starts_with(&format!("INSERT INTO default.{table} (")));
                    assert!(query["query"].ends_with(&format!("{columns}) FORMAT Native")));
                    assert_eq!(query["async_insert"], "0");
                    assert_eq!(query["wait_end_of_query"], "1");
                }
            }
        }
        let mut raw: Config =
            serde_yaml::from_str(&format!("{profile}\ncompression: none")).unwrap();
        raw.password_file = password;
        let ep = raw.endpoint().unwrap();
        assert!(ep.offsets_url.is_none() && ep.zstd_level.is_none());
    }

    #[test]
    fn rejects_inactive_or_unsupported_zstd_levels_before_starting() {
        let mut cfg: Config = serde_yaml::from_str(
            "endpoint: https://localhost\ndatabase: db\ntable: t\nsource: device\nuser: test\npassword_file: unused\ncpus: [0]\nzstd_level: 0",
        ).unwrap();
        for mode in [RequestCompression::None, RequestCompression::For32] {
            cfg.compression = mode;
            assert!(cfg.validate().is_err_and(|e| e.contains("requires a Zstd")));
        }
        cfg.compression = RequestCompression::ZstdFast;
        let levels = zstd::compression_level_range();
        for level in [levels.start() - 1, levels.end() + 1] {
            cfg.zstd_level = Some(level);
            assert!(cfg.validate().is_err_and(|e| e.contains("zstd_level")));
        }
    }

    #[test]
    fn predefined_routes_preserve_origin_and_sync_options_without_sql() {
        let dir = tempfile::tempdir().unwrap();
        let mut cfg: Config = serde_yaml::from_str(
            "endpoint: https://localhost:8443/hft/\ndatabase: default\ntable: hft_samples\nsource: device\nuser: test\npassword_file: unused\ncpus: [0]\ncompression: for32_zstd\npredefined_queries: true",
        ).unwrap();
        cfg.password_file = dir.path().join("pw");
        fs::write(&cfg.password_file, b"unit-test").unwrap();
        assert!(cfg
            .validate()
            .is_err_and(|e| e.contains("requires layout_table")));
        cfg.layout_table = Some(cfg.table.clone());
        assert!(cfg.validate().is_err_and(|e| e.contains("distinct table")));
        cfg.layout_table = Some("hft_layouts".into());
        let e = cfg.endpoint().unwrap();
        for (url, path) in [
            (e.layout_url.unwrap(), "hft_layouts/layouts"),
            (e.url, "hft_samples/raw"),
            (e.offsets_url.unwrap(), "hft_samples/for32"),
        ] {
            assert_eq!(
                url.as_str(),
                format!(
                    "https://localhost:8443/hft/default/{path}?async_insert=0&wait_end_of_query=1"
                )
            );
        }
    }

    #[test]
    fn named_layout_identity_includes_order_duplicates_and_both_sai_ids() {
        let mut catalog = catalog::Catalog::default();
        let port = SAIStatMetadata::new("Ethernet0", 1, 0);
        let queue = SAIStatMetadata::new("Ethernet0", 21, 0);
        let mut batch = Batch::default();
        for fields in [
            vec![port.clone()],
            vec![port.clone(), queue.clone()],
            vec![queue, port.clone()],
            vec![port.clone(), port.clone()],
            vec![SAIStatMetadata::new("Ethernet0", 1, 9)],
            vec![SAIStatMetadata::new("Ethernet4", 1, 0)],
            vec![port],
        ] {
            batch.new_lane(fields.into()).unwrap();
        }
        let plan = catalog.prepare(&batch, "switch", "run").unwrap();
        assert_eq!(plan.ids, [1, 2, 3, 4, 5, 6, 1]);
        catalog.invalidate();
        let fresh = catalog.prepare(&batch, "switch", "run").unwrap();
        assert_eq!(fresh.ids, [7, 8, 9, 10, 11, 12, 7]);
    }

    #[test]
    fn full_shared_matrix_rolls_over_without_losing_its_next_record() {
        let metadata: Arc<[SAIStatMetadata]> = vec![SAIStatMetadata::new("port", 1, 0)].into();
        let record = SAIStatsRef {
            observation_time: 2,
            stats: SAIStatsView::Shared {
                metadata: &metadata,
                values: &[8],
            },
        };
        let mut batch = Batch::default();
        batch.add(record).unwrap();
        batch.lanes[0].values.resize(MAX_MATRIX_BYTES, 0);
        batch.add(record).unwrap();
        batch.add(record).unwrap();
        assert_eq!(batch.lanes.len(), 2);
        assert_eq!(batch.lanes[0].times, [2]);
        assert_eq!(batch.lanes[1].times, [2, 2]);
    }

    #[test]
    fn empty_record_preserves_its_observation_time() {
        let mut batch = Batch::default();
        batch
            .add(SAIStatsRef {
                observation_time: 42,
                stats: SAIStatsView::Owned(&[]),
            })
            .unwrap();
        assert_eq!(batch.lanes[0].times, [42]);
        let p = batch.finish("device", "run", &mut 0);
        assert_eq!(
            (p.counts.blocks, p.counts.records, p.counts.points),
            (1, 1, 0)
        );
    }

    #[cfg(target_endian = "little")]
    #[tokio::test]
    async fn shared_fragments_keep_native_order_across_copied_rows_and_release_the_owner() {
        let (_, mut sink) = test_exporter(
            Url::parse("http://localhost").unwrap(),
            TransportErrorPolicy::Stop,
        );
        let schema: Arc<[SAIStatMetadata]> = vec![SAIStatMetadata::new("port", 1, 0); 1024].into();
        let mut reference = Batch::default();
        let mut owners = Vec::new();
        let mut pointers = Vec::new();
        for tick in 0..5 {
            let mut input = SAIStatsBatch::default();
            for row in 0..2 {
                let n = tick * 2 + row;
                input.push_shared_record(n, schema.clone(), (0..1024).map(|x| (n << 32) + x));
            }
            if tick % 2 == 0 {
                // A mixed batch must not be pinned for just the wide rows.
                input.push_record(tick, []);
            }
            for record in input.iter() {
                reference.add(record).unwrap();
                if tick % 2 == 1 {
                    let SAIStatsView::Shared { values, .. } = record.stats else {
                        unreachable!()
                    };
                    pointers.push(values.as_ptr() as usize);
                }
            }
            let input = Arc::new(input);
            owners.push(Arc::downgrade(&input));
            sink.accept(input).await.unwrap();
        }
        let expected = reference.finish("device", "run", &mut 0);
        let output = sink.batch.finish("device", "run", &mut 0);
        assert_eq!(output.size, expected.size);
        assert_eq!(output.counts.points, 10 * 1024);
        assert_eq!(output.pieces.concat(), expected.pieces.concat());
        for ptr in pointers {
            assert!(output.pieces.iter().any(|v| v.as_ptr() as usize == ptr));
        }
        for (index, owner) in owners.iter().enumerate() {
            assert_eq!(owner.upgrade().is_some(), index % 2 == 1);
        }
        drop(output);
        assert!(owners.iter().all(|owner| owner.upgrade().is_none()));
    }

    #[tokio::test]
    async fn wide_rows_are_accounted_on_backoff_and_for32_keeps_its_contiguous_input() {
        for for32 in [true, false] {
            let url = Url::parse("http://localhost").unwrap();
            let (_, mut sink) = test_exporter(url.clone(), TransportErrorPolicy::DropAndReconnect);
            if for32 {
                Arc::make_mut(&mut sink.endpoint).offsets_url = Some(url);
            }
            let mut input = SAIStatsBatch::default();
            let schema = vec![SAIStatMetadata::new("port", 1, 0); 4096].into();
            input.push_shared_record(99, schema, 0..4096);
            let input = Arc::new(input);
            let upstream = Arc::downgrade(&input);
            sink.accept(input).await.unwrap();
            if for32 {
                assert!(upstream.upgrade().is_none());
                assert_eq!(sink.batch.lanes[0].values.len(), 4096 * 8);
            }
            sink.backoff("test");
            assert!(upstream.upgrade().is_none());
            assert_eq!(sink.totals.delivery.discarded_records, 1);
            assert_eq!(sink.totals.delivery.discarded_points, 4096);
        }
    }

    #[test]
    fn refuses_oversized_expanded_metadata_before_buffering_values() {
        let name: Arc<str> = "x".repeat(8192).into();
        let schema: Arc<[SAIStatMetadata]> = (0..2100)
            .map(|id| SAIStatMetadata::new(Arc::clone(&name), 1, id))
            .collect();
        let values = vec![0u64; schema.len()];
        let mut batch = Batch::default();
        assert!(batch
            .add(SAIStatsRef {
                observation_time: 0,
                stats: SAIStatsView::Shared {
                    metadata: &schema,
                    values: &values
                }
            })
            .is_err());
        assert!(batch.lanes.is_empty());
    }

    /// Use an empty wire_fixture_* table storing the eight inline Native columns.
    #[tokio::test]
    #[ignore = "requires COUNTERSYNC_CLICKHOUSE_TEST_CONFIG and a private ClickHouse table"]
    async fn native_edge_records_round_trip_through_clickhouse() {
        let path = PathBuf::from(std::env::var_os("COUNTERSYNC_CLICKHOUSE_TEST_CONFIG").unwrap());
        let cfg: Config =
            serde_yaml::from_slice(&read_limited(&path, MAX_CONFIG_BYTES).unwrap()).unwrap();
        cfg.validate().unwrap();
        assert!(cfg.table.starts_with("wire_fixture_"));
        let ep = cfg.endpoint().unwrap();
        let (sender, done) = start(&path).unwrap();
        let layout: Arc<[SAIStatMetadata]> = vec![SAIStatMetadata::new("dup", 1, 9); 2].into();
        let mut batch = SAIStatsBatch::default();
        for (time, values) in [(42, [u64::MAX, 5]), (8, [0, 3]), (42, [2, u64::MAX])] {
            batch.push_shared_record(time, Arc::clone(&layout), values);
        }
        batch.push_record(7, [SAIStat::new("single", 21, 99, u64::MAX)]);
        batch.push_record(10, []);
        batch.push_record(11, []);
        sender.send(Arc::new(batch)).await.unwrap();
        drop(sender);
        let totals = done.await.unwrap().unwrap();
        assert_eq!(
            (totals.inserts, totals.blocks, totals.records, totals.points),
            (1, 3, 6, 7)
        );
        if cfg.compression == RequestCompression::Zstd {
            assert!(totals.body_bytes < totals.native_bytes);
        }

        let mut url = ep.url.clone();
        url.set_query(None);
        let q = format!("SELECT count(), uniqExact(run_id),\n\
            countIf(block_no=0 AND object_names=['dup','dup'] AND type_ids=[1,1] AND stat_ids=[9,9]\n\
                AND timestamps_ns=[42,8,42] AND raw_values=[[{max},5],[0,3],[2,{max}]]),\n\
            countIf(block_no=1 AND object_names=['single'] AND type_ids=[21] AND stat_ids=[99]\n\
                AND timestamps_ns=[7] AND raw_values=[[{max}]]),\n\
            countIf(block_no=2 AND empty(object_names) AND empty(type_ids) AND empty(stat_ids)\n\
                AND timestamps_ns=[10,11] AND arrayMap(r -> length(r), raw_values)=[0,0])\n\
            FROM {db}.{table} FORMAT TabSeparatedRaw", max=u64::MAX, db=cfg.database, table=cfg.table);
        let size = q.len();
        let response = ep
            .client
            .post(&url, &ep.auth, q.into(), size, false)
            .await
            .unwrap()
            .error_for_status()
            .unwrap()
            .text()
            .await
            .unwrap();
        assert_eq!(response.trim_end(), "3\t1\t1\t1\t1");
    }

    #[tokio::test]
    async fn only_an_empty_success_response_is_acknowledged() {
        use tokio::io::{AsyncReadExt, AsyncWriteExt};
        for (status, body, ok) in [
            ("200 OK", "", true),
            ("200 OK", "late insert error", false),
            ("202 Accepted", "", false),
            ("503 Unavailable", "", false),
        ] {
            let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
            let url = Url::parse(&format!("http://{}", listener.local_addr().unwrap())).unwrap();
            let responder = tokio::spawn(async move {
                let (mut socket, _) = listener.accept().await.unwrap();
                let mut header = Vec::new();
                while !header.ends_with(b"\r\n\r\n") {
                    header.push(socket.read_u8().await.unwrap());
                    assert!(header.len() < 8192);
                }
                socket.write_all(format!("HTTP/1.1 {status}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",body.len()).as_bytes()).await.unwrap();
            });
            let (_, sink) = test_exporter(url, TransportErrorPolicy::Stop);
            let ep = sink.endpoint;
            let response = upload(
                ep,
                Payload {
                    layout: Vec::new(),
                    pieces: vec![],
                    size: 0,
                    counts: Counts {
                        inserts: 1,
                        ..Default::default()
                    },
                },
            )
            .await;
            assert_eq!(response.is_ok(), ok);
            responder.await.unwrap();
        }
    }

    fn test_exporter(
        url: Url,
        policy: TransportErrorPolicy,
    ) -> (mpsc::Sender<SAIStatsBatchMessage>, Exporter) {
        test_exporter_with_buffer(url, policy, None)
    }

    #[tokio::test]
    async fn compressed_http_body_preserves_values_and_counts_only_after_success() {
        use tokio::io::AsyncWriteExt;
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let url = Url::parse(&format!("http://{}", listener.local_addr().unwrap())).unwrap();
        let (tx, mut sink) = test_exporter(url, TransportErrorPolicy::Stop);
        Arc::make_mut(&mut sink.endpoint).zstd_level = Some(1);
        let mut batch = SAIStatsBatch::default();
        let layout: Arc<[SAIStatMetadata]> = vec![SAIStatMetadata::new("port", 1, 0); 64].into();
        batch.push_shared_record(42, layout, [u64::MAX; 64]);
        let mut native = Batch::default();
        native.add(batch.iter().next().unwrap()).unwrap();
        let native = native.finish("device", "test-run", &mut 0);
        let expected = native.pieces.concat();
        let peer = tokio::spawn(async move {
            let (mut socket, _) = listener.accept().await.unwrap();
            let (headers, body) = read_http_request(&mut socket).await;
            assert!(headers.contains("content-encoding: zstd\r\n"));
            assert_eq!(zstd::stream::decode_all(body.as_slice()).unwrap(), expected);
            socket
                .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n")
                .await
                .unwrap();
            body.len() as u64
        });
        tx.send(Arc::new(batch)).await.unwrap();
        drop(tx);
        let totals = sink.run().await.unwrap();
        assert_eq!((totals.inserts, totals.records, totals.points), (1, 1, 64));
        assert_eq!(totals.native_bytes, native.size as u64);
        assert_eq!(totals.body_bytes, peer.await.unwrap());
        assert!(totals.body_bytes < totals.native_bytes);
    }

    #[tokio::test]
    async fn offsets_and_http_encoding_fall_back_independently() {
        use tokio::io::AsyncWriteExt;

        // A single reset in the last field of the second layout must make
        // the entire request use the eight-column schema, even with Zstd.
        for (mode, outlier, offsets, zstd) in [
            ("for32", false, true, false),
            ("for32", true, false, false),
            ("for32_zstd", false, true, true),
            ("for32_zstd_fast", false, true, true),
            ("for32_zstd_fast", true, false, true),
            ("zstd_fast", false, false, true),
        ] {
            let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
            let url = Url::parse(&format!(
                "http://{}/?query=raw&async_insert=0&wait_end_of_query=1",
                listener.local_addr().unwrap()
            ))
            .unwrap();
            let (tx, mut sink) = test_exporter(url, TransportErrorPolicy::Stop);
            let mode: RequestCompression = serde_yaml::from_str(mode).unwrap();
            let endpoint = Arc::make_mut(&mut sink.endpoint);
            endpoint.zstd_level = mode.default_zstd_level();
            endpoint.offsets_url = mode
                .has_offsets()
                .then(|| for32::endpoint(&endpoint.url, "db", "t"));

            let mut input = SAIStatsBatch::default();
            for (name, width) in [("first", 7), ("last", 13)] {
                let meta: Arc<[SAIStatMetadata]> =
                    vec![SAIStatMetadata::new(name, 1, 0); width].into();
                for t in 0..64 {
                    let mut row = vec![u64::MAX.wrapping_sub(t); width];
                    if outlier && t == 63 && name == "last" {
                        row[width - 1] = 1 << 50;
                    }
                    input.push_shared_record(t, meta.clone(), row);
                }
            }
            let mut ordinary = Batch::default();
            for row in input.iter() {
                ordinary.add(row).unwrap();
            }
            let raw = ordinary.finish("device", "test-run", &mut 0);
            let peer = tokio::spawn(async move {
                let (mut socket, _) = listener.accept().await.unwrap();
                let (headers, body) = read_http_request(&mut socket).await;
                let path = headers.split_whitespace().nth(1).unwrap();
                let uri = Url::parse("http://localhost").unwrap().join(path).unwrap();
                let query: HashMap<_, _> = uri.query_pairs().into_owned().collect();
                assert_eq!(query["async_insert"], "0");
                assert_eq!(query["wait_end_of_query"], "1");
                assert_eq!(query["query"].contains("offsets32"), offsets);
                assert_eq!(headers.contains("content-encoding: zstd\r\n"), zstd);
                let size = body.len();
                let native = if zstd {
                    zstd::stream::decode_all(body.as_slice()).unwrap()
                } else {
                    body
                };
                socket
                    .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n")
                    .await
                    .unwrap();
                (size, native)
            });
            tx.send(Arc::new(input)).await.unwrap();
            drop(tx);
            let totals = sink.run().await.unwrap();
            let (size, native) = peer.await.unwrap();
            assert_eq!(
                (totals.inserts, totals.blocks, totals.records, totals.points),
                (1, 2, 128, 1280)
            );
            assert_eq!(
                (totals.native_bytes, totals.body_bytes),
                (raw.size as u64, size as u64)
            );
            let f = totals.fallbacks;
            assert_eq!(f.for32_inserts, u64::from(outlier));
            assert_eq!(f.for32_out_of_range, u64::from(outlier));
            assert_eq!((f.for32_no_savings, f.for32_layout), (0, 0));
            assert_eq!(f.for32_points, if outlier { 1280 } else { 0 });
            assert_eq!((f.zstd_inserts, f.zstd_points), (0, 0));
            if offsets {
                assert_eq!(&native[..2], &[9, 1]);
                assert!(native.len() < raw.size);
            } else {
                assert_eq!(native, raw.pieces.concat());
            }
        }
    }

    #[tokio::test]
    async fn backoff_counts_buffered_queued_and_offline_records_once() {
        let (tx, mut sink) = test_exporter(
            Url::parse("http://localhost").unwrap(),
            TransportErrorPolicy::DropAndReconnect,
        );
        let mut batch = SAIStatsBatch::default();
        batch.push_record(1, [SAIStat::new("port", 1, 0, 1)]);
        batch.push_record(2, [SAIStat::new("port", 1, 0, 2)]);
        let batch = Arc::new(batch);
        sink.accept(batch.clone()).await.unwrap();
        tx.send(batch.clone()).await.unwrap();
        tx.send(batch.clone()).await.unwrap();
        sink.backoff("test");
        assert_eq!(sink.totals.delivery.discarded_points, 6);
        sink.accept(batch).await.unwrap();
        assert_eq!(sink.totals.delivery.discarded_points, 8);
        #[cfg(feature = "benchmark")]
        assert_eq!(sink.dequeued_points, 8);
    }

    fn test_exporter_with_buffer(
        url: Url,
        policy: TransportErrorPolicy,
        tcp_send_buffer_bytes: Option<usize>,
    ) -> (mpsc::Sender<SAIStatsBatchMessage>, Exporter) {
        let mut cfg: Config = serde_yaml::from_str(
            "endpoint: https://localhost\ndatabase: db\ntable: t\nsource: device\nuser: test\npassword_file: unused\ncpus: [0]\nin_flight: 1\ncompression: none",
        ).unwrap();
        assert_eq!(cfg.transport_error_policy, TransportErrorPolicy::Stop);
        cfg.transport_error_policy = policy;
        cfg.tcp_send_buffer_bytes = tcp_send_buffer_bytes;
        let endpoint = Endpoint {
            client: HttpClient::new(&cfg).unwrap(),
            url,
            layout_url: None,
            auth: basic_auth("test", "test"),
            compressors: Arc::new(Semaphore::new(1)),
            zstd_level: None,
            offsets_url: None,
        };
        let (tx, rx) = mpsc::channel(8);
        (tx, Exporter::new(cfg, rx, endpoint, "test-run".into()))
    }

    fn samples(ids: &[u64]) -> SAIStatsBatchMessage {
        let mut batch = SAIStatsBatch::default();
        for &id in ids {
            batch.push_record(id, [SAIStat::new("port", 1, 0, id)]);
        }
        Arc::new(batch)
    }

    async fn read_http_body(socket: &mut tokio::net::TcpStream) -> Vec<u8> {
        read_http_request(socket).await.1
    }

    async fn read_http_request(socket: &mut tokio::net::TcpStream) -> (String, Vec<u8>) {
        use tokio::io::AsyncReadExt;
        let mut header = Vec::new();
        while !header.ends_with(b"\r\n\r\n") {
            header.push(socket.read_u8().await.unwrap());
            assert!(header.len() < 8192);
        }
        let headers = String::from_utf8(header).unwrap().to_ascii_lowercase();
        let len: usize = headers
            .lines()
            .find_map(|s| s.strip_prefix("content-length:"))
            .unwrap()
            .trim()
            .parse()
            .unwrap();
        assert!(len < 65536);
        let mut body = vec![0; len];
        socket.read_exact(&mut body).await.unwrap();
        (headers, body)
    }

    #[tokio::test]
    async fn concurrent_samples_share_a_registration_and_wait_for_its_ack() {
        use tokio::io::AsyncWriteExt;
        use tokio::time::timeout;
        const OK: &[u8] = b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        for success in [true, false] {
            let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
            let url = Url::parse(&format!(
                "http://{}/samples",
                listener.local_addr().unwrap()
            ))
            .unwrap();
            let (tx, mut sink) = test_exporter(url.clone(), TransportErrorPolicy::DropAndReconnect);
            sink.cfg.layout_table = Some("layouts".into());
            sink.cfg.in_flight = 2;
            sink.catalog = Some(catalog::Catalog::default());
            Arc::make_mut(&mut sink.endpoint).layout_url = Some(url.join("/layouts").unwrap());
            sink.accept(samples(&[1, 2])).await.unwrap();
            sink.flush().await.unwrap();
            sink.accept(samples(&[3])).await.unwrap();
            sink.flush().await.unwrap();
            let mut upstream = timeout(Duration::from_secs(3), listener.accept())
                .await
                .unwrap()
                .unwrap()
                .0;
            let (header, body) = read_http_request(&mut upstream).await;
            assert!(header.starts_with("post /layouts "));
            let mut input = body.as_slice();
            assert_eq!((vint(&mut input), vint(&mut input)), (4, 1));
            for _ in 0..8 {
                text(&mut input);
            }
            assert_eq!(u64::from_le_bytes(num(&mut input)), 1);
            assert_eq!(text(&mut input), b"fields");
            text(&mut input);
            assert_eq!(u64::from_le_bytes(num(&mut input)), 1);
            assert_eq!(text(&mut input), b"port");
            assert_eq!(text(&mut input), b"SAI_OBJECT_TYPE_PORT");
            assert_eq!(text(&mut input), b"SAI_PORT_STAT_IF_IN_OCTETS");
            assert_eq!(u32::from_le_bytes(num(&mut input)), 1);
            assert_eq!(u32::from_le_bytes(num(&mut input)), 0);
            assert!(input.is_empty());
            assert!(timeout(Duration::from_millis(30), listener.accept())
                .await
                .is_err());
            if success {
                upstream.write_all(OK).await.unwrap();
                for _ in 0..2 {
                    let mut peer = timeout(Duration::from_secs(3), listener.accept())
                        .await
                        .unwrap()
                        .unwrap()
                        .0;
                    let (headers, body) = read_http_request(&mut peer).await;
                    assert!(headers.starts_with("post /samples "));
                    let mut input = body.as_slice();
                    assert_eq!((vint(&mut input), vint(&mut input)), (6, 1));
                    for _ in 0..8 {
                        text(&mut input);
                    }
                    let _block = u64::from_le_bytes(num(&mut input));
                    assert_eq!(text(&mut input), b"layout_id");
                    assert_eq!(text(&mut input), b"UInt64");
                    assert_eq!(u64::from_le_bytes(num(&mut input)), 1);
                    peer.write_all(OK).await.unwrap();
                }
            }
            // Dropping the first socket without an ACK must suppress *both*
            // sample requests, even if the remote layout actually committed.
            drop(upstream);
            while let Some(done) = timeout(Duration::from_secs(3), sink.pending.join_next())
                .await
                .unwrap()
            {
                sink.complete(done).unwrap();
            }
            drop(tx);
            let c = sink.run().await.unwrap();
            assert_eq!(c.delivery.unconfirmed_points, 0);
            let expected = if success { (3, 2, 0) } else { (0, 0, 3) };
            assert_eq!((c.points, c.inserts, c.delivery.discarded_points), expected);
        }
    }

    #[tokio::test]
    async fn reconnect_drops_unsent_data_and_never_replays_an_unacknowledged_insert() {
        use tokio::io::AsyncWriteExt;
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let url = Url::parse(&format!("http://{}", listener.local_addr().unwrap())).unwrap();
        let (tx, mut sink) =
            test_exporter_with_buffer(url, TransportErrorPolicy::DropAndReconnect, Some(65536));
        let peer = tokio::spawn(async move {
            // First request reaches the server in full, but the reply is lost. Each
            // subsequent request must contain fresh values and a fresh block ID.
            let expected: &[(&[u64], Option<&str>)] = &[
                (&[1, 2], None),
                (&[8], Some("503 Unavailable")),
                (&[11], Some("200 OK")),
                (&[14, 15], Some("200 OK")),
            ];
            for (no, (values, status)) in expected.iter().enumerate() {
                let (mut socket, _) = listener.accept().await.unwrap();
                let body = read_http_body(&mut socket).await;
                let mut i = body.as_slice();
                assert_eq!((vint(&mut i), vint(&mut i)), (8, 1));
                for _ in 0..8 {
                    text(&mut i);
                } // source and run_id (name/type/value), then block_no name/type
                assert_eq!(u64::from_le_bytes(num(&mut i)), no as u64);
                let tail = &body[body.len() - values.len() * 8..];
                assert_eq!(
                    tail.chunks_exact(8)
                        .map(|w| u64::from_le_bytes(w.try_into().unwrap()))
                        .collect::<Vec<_>>(),
                    *values
                );
                if let Some(status) = status {
                    socket.write_all(format!("HTTP/1.1 {status}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n").as_bytes()).await.unwrap();
                }
            }
        });
        sink.accept(samples(&[1, 2])).await.unwrap();
        sink.flush().await.unwrap();
        sink.accept(samples(&[3])).await.unwrap();
        tx.send(samples(&[4, 5])).await.unwrap();
        sink.flush().await.unwrap(); // at the in-flight limit: observe failure before submitting 3
        assert_eq!(sink.totals.delivery.unconfirmed_points, 2);
        assert_eq!(sink.totals.delivery.discarded_points, 3);
        sink.accept(samples(&[6, 7])).await.unwrap();
        assert!(sink.pending.is_empty());
        let Link::Waiting(at) = sink.link else {
            panic!("expected backoff")
        };
        sleep_until(at).await;
        sink.accept(samples(&[8, 9])).await.unwrap();
        sink.accept(samples(&[10])).await.unwrap();
        let done = sink.pending.join_next().await.unwrap();
        sink.complete(done).unwrap();
        let Link::Waiting(at) = sink.link else {
            panic!("failed probe must back off")
        };
        sleep_until(at).await;
        sink.accept(samples(&[11, 12])).await.unwrap();
        tx.send(samples(&[13])).await.unwrap();
        let done = sink.pending.join_next().await.unwrap();
        sink.complete(done).unwrap();
        assert!(matches!(sink.link, Link::Online));
        assert_eq!(sink.retry_cap_ms, FIRST_RECONNECT_MS);
        sink.accept(samples(&[14, 15])).await.unwrap();
        drop(tx);
        let c = sink.run().await.unwrap();
        peer.await.unwrap();
        assert_eq!(
            (c.inserts, c.records, c.points, c.delivery.reconnects),
            (2, 3, 3, 1)
        );
        assert_eq!(
            (
                c.delivery.unconfirmed_inserts,
                c.delivery.unconfirmed_blocks,
                c.delivery.unconfirmed_points
            ),
            (2, 2, 3)
        );
        assert_eq!(
            (c.delivery.discarded_records, c.delivery.discarded_points),
            (9, 9)
        );
    }

    #[tokio::test(start_paused = true)]
    async fn timeout_before_http_is_discarded_even_after_drain() {
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        listener.set_nonblocking(true).unwrap();
        let url = Url::parse(&format!("http://{}", listener.local_addr().unwrap())).unwrap();
        let (tx, mut sink) = test_exporter(url, TransportErrorPolicy::DropAndReconnect);
        let client = &mut Arc::make_mut(&mut sink.endpoint).client;
        client.send_window = window::SendWindow::new(Some(1));
        let _held = client
            .send_window
            .acquire(vec![Bytes::new()])
            .await
            .unwrap();
        tx.send(samples(&[1, 2])).await.unwrap();
        drop(tx);
        let totals = sink.run().await.unwrap();
        let d = totals.delivery;
        assert_eq!((d.discarded_records, d.discarded_points), (2, 2));
        assert_eq!((d.unconfirmed_inserts, d.unconfirmed_points), (0, 0));
        assert_eq!((totals.inserts, totals.points), (0, 0));
        assert_eq!(
            listener.accept().unwrap_err().kind(),
            io::ErrorKind::WouldBlock
        );
    }

    #[tokio::test]
    async fn timeout_after_receiving_the_body_is_unconfirmed_not_discarded() {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let url = Url::parse(&format!("http://{}", listener.local_addr().unwrap())).unwrap();
        let (tx, mut sink) = test_exporter(url, TransportErrorPolicy::DropAndReconnect);
        sink.accept(samples(&[1, 2])).await.unwrap();
        sink.flush().await.unwrap();
        let (mut peer, _) = listener.accept().await.unwrap();
        assert!(!read_http_body(&mut peer).await.is_empty());
        // Hold the connection open, but never send the final HTTP response.
        tokio::time::pause();
        tokio::time::advance(sink.endpoint.client.request_timeout).await;
        drop(tx);
        let totals = sink.run().await.unwrap();
        let d = totals.delivery;
        assert_eq!((d.unconfirmed_inserts, d.unconfirmed_points), (1, 2));
        assert_eq!((d.discarded_points, totals.points), (0, 0));
    }

    #[tokio::test]
    async fn late_old_ack_cannot_reopen_the_link_and_shutdown_abandons_hung_attempts() {
        let (tx, mut sink) = test_exporter(
            Url::parse("http://localhost").unwrap(),
            TransportErrorPolicy::DropAndReconnect,
        );
        let shape = Counts {
            inserts: 1,
            blocks: 1,
            records: 1,
            points: 7,
            ..Counts::default()
        };
        for _ in 0..3 {
            sink.outstanding.add(shape);
        }
        sink.pending.spawn(std::future::pending::<Attempt>());
        sink.complete(Ok((
            shape,
            Err(InsertError::Unavailable("lost response".into())),
        )))
        .unwrap();
        sink.complete(Ok((
            shape,
            Ok(InsertReceipt {
                stamp: 100,
                native_bytes: 0,
                body_bytes: 0,
                for32_fallback: None,
                zstd_fallback: false,
            }),
        )))
        .unwrap();
        assert!(matches!(sink.link, Link::Waiting(_)));
        assert_eq!(sink.totals.points, 7);
        sink.link = Link::Waiting(Instant::now());
        sink.accept(samples(&[1])).await.unwrap();
        assert_eq!(sink.pending.len(), 1);
        assert!(matches!(sink.link, Link::Waiting(_)));
        drop(tx);
        let c = tokio::time::timeout(Duration::from_secs(2), sink.run())
            .await
            .unwrap()
            .unwrap();
        assert_eq!(
            (
                c.points,
                c.delivery.unconfirmed_points,
                c.delivery.discarded_points,
                c.delivery.reconnects
            ),
            (7, 14, 1, 0)
        );
    }

    #[tokio::test]
    async fn backs_off_on_overload_or_cancellation_only_with_explicit_policy() {
        use tokio::io::AsyncWriteExt;
        use TransportErrorPolicy::{DropAndReconnect, Stop};

        for (policy, status, codes, recoverable) in [
            (DropAndReconnect, 429, vec![], true),
            (DropAndReconnect, 500, vec!["202"], true),
            (DropAndReconnect, 500, vec!["241"], true),
            (DropAndReconnect, 500, vec!["252"], true),
            (DropAndReconnect, 500, vec!["394"], true),
            (DropAndReconnect, 500, vec![], false),
            (DropAndReconnect, 500, vec!["16"], false),
            (DropAndReconnect, 500, vec!["242"], false),
            (DropAndReconnect, 500, vec!["252", "16"], false),
            (DropAndReconnect, 500, vec!["252x"], false),
            (DropAndReconnect, 500, vec!["+252"], false),
            (DropAndReconnect, 401, vec!["252"], false),
            (DropAndReconnect, 404, vec!["60"], false),
            (DropAndReconnect, 200, vec!["252"], false),
            (Stop, 429, vec![], false),
            (Stop, 500, vec!["252"], false),
            (Stop, 500, vec!["394"], false),
        ] {
            let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
            let url = Url::parse(&format!("http://{}", listener.local_addr().unwrap())).unwrap();
            let (tx, mut sink) = test_exporter(url, policy);
            // Two tiny rows cannot save bytes with FOR32. A failed INSERT
            // must not contribute to the successful fallback counters.
            let endpoint = Arc::make_mut(&mut sink.endpoint);
            endpoint.offsets_url = Some(for32::endpoint(&endpoint.url, "db", "t"));
            let peer = tokio::spawn(async move {
                let (mut socket, _) = listener.accept().await.unwrap();
                read_http_body(&mut socket).await;
                let mut response = format!("HTTP/1.1 {status} Response\r\n");
                for code in codes {
                    response.push_str(&format!("X-ClickHouse-Exception-Code: {code}\r\n"));
                }
                // A code appearing in the body alone cannot allow recovery.
                let body = if status == 200 { "" } else { "Code: 252" };
                response.push_str(&format!("Content-Length: {}\r\n\r\n{body}", body.len()));
                socket.write_all(response.as_bytes()).await.unwrap();
            });
            tx.send(samples(&[1, 2])).await.unwrap();
            drop(tx);
            let result = sink.run().await;
            peer.await.unwrap();
            if recoverable {
                let c = result.unwrap();
                assert_eq!((c.inserts, c.points), (0, 0));
                assert_eq!(c.delivery.unconfirmed_inserts, 1);
                assert_eq!(c.delivery.unconfirmed_points, 2);
                assert_eq!(
                    (c.fallbacks.for32_inserts, c.fallbacks.for32_points),
                    (0, 0)
                );
            } else {
                assert!(result.is_err(), "{policy:?}: {status}");
            }
        }
    }

    #[tokio::test]
    async fn strict_mode_and_permanent_server_errors_remain_fatal() {
        let url = Url::parse("http://localhost").unwrap();
        let (_, mut strict) = test_exporter(url.clone(), TransportErrorPolicy::Stop);
        assert!(strict
            .complete(Ok((
                Counts::default(),
                Err(InsertError::Unavailable("timeout".into()))
            )))
            .is_err());
        let (_, mut best_effort) = test_exporter(url, TransportErrorPolicy::DropAndReconnect);
        for status in [
            reqwest::StatusCode::BAD_REQUEST,
            reqwest::StatusCode::UNAUTHORIZED,
            reqwest::StatusCode::INTERNAL_SERVER_ERROR,
            reqwest::StatusCode::OK,
        ] {
            assert!(best_effort
                .complete(Ok((
                    Counts::default(),
                    Err(InsertError::response(status, None, "server exception"))
                )))
                .is_err());
        }
    }
}
