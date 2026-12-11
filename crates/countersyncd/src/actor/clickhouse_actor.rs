//! Value-preserving, bounded ClickHouse sink. One Native block (one row) contains one
//! ordered record layout, its exact observation times and a time-major u64 matrix.
//! See `examples/clickhouse.sql`. All sink work runs on a private, CPU-pinned runtime.
mod transport;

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
    sync::{mpsc, oneshot},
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
    source: String,
    user: String,
    password_file: PathBuf,
    ca_file: Option<PathBuf>,
    /// Optional scoped data address for the endpoint DNS name (TLS name is unchanged).
    connect_addr: Option<SocketAddr>,
    /// Effective Linux SO_SNDBUF for each outbound ClickHouse TCP socket (bytes).
    /// Omit to keep TCP send-buffer autotuning.
    tcp_send_buffer_bytes: Option<usize>,
    cpus: Vec<usize>,
    #[serde(default = "batch_default")]
    batch_bytes: usize,
    #[serde(default = "flush_default")]
    flush_ms: u64,
    #[serde(default = "flight_default")]
    in_flight: usize,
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
    auth: hyper::header::HeaderValue,
}
impl Config {
    fn validate(&self) -> Result<libc::cpu_set_t, String> {
        if !ident(&self.database)
            || !ident(&self.table)
            || self.source.is_empty()
            || self.source.len() > 256
            || self.user.is_empty()
        {
            return Err("invalid ClickHouse database, table, source or user".into());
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
        cpu_mask(&self.cpus)
    }
    fn endpoint(&self) -> Result<Endpoint, String> {
        let mut url = Url::parse(&self.endpoint).map_err(|_| "invalid ClickHouse endpoint")?;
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
        let query = format!("INSERT INTO {}.{} (source,run_id,block_no,object_names,type_ids,stat_ids,timestamps_ns,raw_values) FORMAT Native",self.database,self.table);
        url.query_pairs_mut()
            .append_pair("query", &query)
            .append_pair("async_insert", "0")
            .append_pair("wait_end_of_query", "1");
        if self.batch_bytes > 256 * MIB {
            // Let the receiver coalesce the small Native blocks in this bounded
            // request into a larger part. A successful response still waits for INSERT.
            url.query_pairs_mut()
                .append_pair("min_insert_block_size_bytes", &self.batch_bytes.to_string());
        }
        Ok(Endpoint {
            client,
            url,
            auth: basic_auth(&self.user, pw.trim_end_matches(['\r', '\n'])),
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

struct Lane {
    metadata: Arc<[SAIStatMetadata]>,
    times: Vec<u64>,
    values: Vec<u8>,
}
#[derive(Default)]
struct Batch {
    lanes: Vec<Lane>,
    shared: HashMap<usize, usize>,
    bytes: usize,
}
impl Batch {
    fn add(&mut self, r: SAIStatsRef<'_>) -> Result<(), String> {
        if r.stats.len() > MAX_LAYOUT_BYTES / 8 {
            return Err("ClickHouse record exceeds size limit".into());
        }
        let index = match r.stats {
            SAIStatsView::Shared { metadata, .. } => {
                let key = Arc::as_ptr(metadata).cast::<SAIStatMetadata>() as usize;
                match self.shared.get(&key) {
                    Some(&i) if self.lanes[i].values.len() < MAX_MATRIX_BYTES => i,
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
                    l.values.len() < MAX_MATRIX_BYTES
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
            SAIStatsView::Shared { values, .. } => words(&mut lane.values, values),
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
            values: Vec::new(),
        });
        Ok(self.lanes.len() - 1)
    }
    fn finish(self, source: &str, run: &str, next: &mut u64) -> Payload {
        let mut p = Payload {
            pieces: Vec::with_capacity(self.lanes.len() * 2),
            size: 0,
            counts: Counts {
                inserts: 1,
                ..Default::default()
            },
        };
        for lane in self.lanes {
            let mut h = Vec::new();
            // Plain Native format (revision 0): eight typed columns, one row.
            varuint(&mut h, 8);
            varuint(&mut h, 1);
            column(&mut h, "source", "String");
            string(&mut h, source);
            column(&mut h, "run_id", "String");
            string(&mut h, run);
            column(&mut h, "block_no", "UInt64");
            h.extend_from_slice(&next.to_le_bytes());
            *next += 1;
            let m = &lane.metadata;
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
            column(&mut h, "timestamps_ns", "Array(UInt64)");
            offset(&mut h, lane.times.len());
            words(&mut h, &lane.times);
            column(&mut h, "raw_values", "Array(Array(UInt64))");
            offset(&mut h, lane.times.len());
            for t in 1..=lane.times.len() {
                offset(&mut h, t * m.len());
            }
            p.counts.blocks += 1;
            p.counts.records += lane.times.len() as u64;
            p.counts.points += (lane.values.len() / 8) as u64;
            p.size += h.len() + lane.values.len();
            p.pieces.push(h.into());
            if !lane.values.is_empty() {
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
    pub delivery: DeliveryStats,
}
impl Counts {
    fn add(&mut self, c: Counts) {
        self.inserts += c.inserts;
        self.blocks += c.blocks;
        self.records += c.records;
        self.points += c.points;
        self.last_ack_ns = self.last_ack_ns.max(c.last_ack_ns);
    }
}

/// Discarded observations never entered an HTTP request. Unconfirmed INSERTs
/// were attempted once and may have committed; neither category contributes to ACKs.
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

#[derive(Debug)]
enum InsertError {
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
    fn response(status: reqwest::StatusCode, detail: &str) -> Self {
        let message = format!("ClickHouse INSERT ({status}): {detail}");
        match status.as_u16() {
            408 | 502 | 503 | 504 => Self::Unavailable(message),
            _ => Self::Fatal(message),
        }
    }
}
struct Payload {
    pieces: Vec<Bytes>,
    size: usize,
    counts: Counts,
}
async fn upload(endpoint: Arc<Endpoint>, p: Payload) -> Result<u64, InsertError> {
    tokio::time::timeout(endpoint.client.request_timeout, upload_once(&endpoint, p))
        .await
        .map_err(|_| {
            InsertError::Unavailable(
                "ClickHouse timeout: INSERT did not finish before its deadline".into(),
            )
        })?
}

async fn upload_once(endpoint: &Endpoint, p: Payload) -> Result<u64, InsertError> {
    let body = reqwest::Body::wrap_stream(tokio_stream::iter(
        p.pieces.into_iter().map(Ok::<_, io::Error>),
    ));
    let mut response = endpoint
        .client
        .post(&endpoint.url, &endpoint.auth, body, p.size)
        .await?;
    let status = response.status();
    let mut diagnostic = Vec::new();
    while let Some(bytes) = response.chunk().await.map_err(|e| {
        if status == reqwest::StatusCode::OK {
            InsertError::transport(e)
        } else {
            InsertError::response(status, "incomplete error response")
        }
    })? {
        diagnostic.extend_from_slice(&bytes[..bytes.len().min(1024 - diagnostic.len())]);
        if diagnostic.len() == 1024 {
            break;
        }
    }
    if status != reqwest::StatusCode::OK || !diagnostic.is_empty() {
        return Err(InsertError::response(
            status,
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

type Attempt = (Counts, Result<u64, InsertError>);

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
    deadline: Instant,
    next: u64,
    pending: JoinSet<Attempt>,
    submitted: Counts,
    totals: Counts,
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
            cfg,
            input,
            endpoint: Arc::new(endpoint),
            run,
            batch: Batch::default(),
            deadline: Instant::now(),
            next: 0,
            pending: JoinSet::new(),
            submitted: Counts::default(),
            totals: Counts::default(),
            link: Link::Online,
            retry_cap_ms: FIRST_RECONNECT_MS,
            jitter: RandomState::new(),
        }
    }

    fn discard_queued(&mut self) {
        // Snapshot the bounded queue: never chase a producer indefinitely.
        for _ in 0..self.input.len() {
            if let Ok(b) = self.input.try_recv() {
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
                .discard(lane.times.len(), lane.values.len() / 8);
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
        match outcome {
            Ok(stamp) => {
                shape.last_ack_ns = stamp;
                self.totals.add(shape);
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
            Err(InsertError::Unavailable(message))
                if self.cfg.transport_error_policy == TransportErrorPolicy::DropAndReconnect =>
            {
                self.totals.delivery.unconfirmed(shape);
                if !matches!(self.link, Link::Waiting(_)) {
                    self.backoff(&message);
                }
            }
            Err(InsertError::Unavailable(message) | InsertError::Fatal(message)) => {
                return Err(message)
            }
        }
        Ok(())
    }

    fn dispatch(&mut self, batch: Batch) {
        let payload = batch.finish(&self.cfg.source, &self.run, &mut self.next);
        let shape = payload.counts;
        self.submitted.add(shape);
        let endpoint = Arc::clone(&self.endpoint);
        self.pending
            .spawn(async move { (shape, upload(endpoint, payload).await) });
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
            self.dispatch(batch);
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
        let mut probe = Batch::default();
        probe.add(record)?;
        self.totals
            .delivery
            .discard(b.record_count() - 1, b.counter_count() - record.stats.len());
        self.link = Link::Probing;
        self.dispatch(probe);
        log::info!("ClickHouse reconnect probe run={}", self.run);
        Ok(())
    }

    async fn accept(&mut self, b: SAIStatsBatchMessage) -> Result<(), String> {
        if !matches!(self.link, Link::Online) {
            return self.while_disconnected(&b);
        }
        let mut records = b.iter();
        while let Some(record) = records.next() {
            if self.batch.lanes.is_empty() {
                self.deadline = Instant::now() + Duration::from_millis(self.cfg.flush_ms);
            }
            self.batch.add(record)?;
            if self.batch.bytes >= self.cfg.batch_bytes {
                self.flush().await?;
                if !matches!(self.link, Link::Online) {
                    for rest in records {
                        self.totals.delivery.discard(1, rest.stats.len());
                    }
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
            "ClickHouse actor ready run={} cpus={:?}",
            self.run,
            self.cfg.cpus
        );
        loop {
            tokio::select! {
                biased;
                _ = report.tick() => {
                    let c = &self.totals;
                    log::info!("ClickHouse ACK run={} inserts={} blocks={} records={} points={} queue={} inflight={} link={} {}",
                        self.run, c.inserts, c.blocks, c.records, c.points, self.input.len(), self.pending.len(), self.link.name(), c.delivery);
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
        c.delivery.unconfirmed_inserts = self.submitted.inserts - c.inserts;
        c.delivery.unconfirmed_blocks = self.submitted.blocks - c.blocks;
        c.delivery.unconfirmed_records = self.submitted.records - c.records;
        c.delivery.unconfirmed_points = self.submitted.points - c.points;
        log::info!("ClickHouse drained run={} inserts={} blocks={} records={} points={} last_ack_ns={} link={} {}",
            self.run,c.inserts,c.blocks,c.records,c.points,c.last_ack_ns,self.link.name(),c.delivery);
        Ok(self.totals)
    }
}

async fn consume(
    cfg: Config,
    input: mpsc::Receiver<SAIStatsBatchMessage>,
) -> Result<Counts, String> {
    let endpoint = cfg.endpoint()?;
    let run = fs::read_to_string("/proc/sys/kernel/random/uuid").map_err(|e| e.to_string())?;
    Exporter::new(cfg, input, endpoint, run.trim().to_owned())
        .run()
        .await
}

pub type Completion = oneshot::Receiver<Result<Counts, String>>;
pub fn start(path: &Path) -> Result<(mpsc::Sender<SAIStatsBatchMessage>, Completion), String> {
    let cfg: Config = serde_yaml::from_slice(&read_limited(path, MAX_CONFIG_BYTES)?)
        .map_err(|e| format!("invalid ClickHouse config: {e}"))?;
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
                    .max_blocking_threads(1)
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

    /// Run against an empty, disposable table created from examples/clickhouse.sql.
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

        let mut url = ep.url.clone();
        url.set_query(None);
        let q = format!("SELECT count(), uniqExact(run_id),\n\
            countIf(block_no=0 AND object_names=['dup','dup'] AND type_ids=[1,1] AND stat_ids=[9,9]\n\
                AND timestamps_ns=[42,8,42] AND base_values=[{max},5] AND deltas=[1,2,{down2},{down4}]),\n\
            countIf(block_no=1 AND object_names=['single'] AND type_ids=[21] AND stat_ids=[99]\n\
                AND timestamps_ns=[7] AND base_values=[{max}] AND empty(deltas)),\n\
            countIf(block_no=2 AND empty(object_names) AND empty(type_ids) AND empty(stat_ids)\n\
                AND timestamps_ns=[10,11] AND empty(base_values) AND empty(deltas))\n\
            FROM {db}.{table} FORMAT TabSeparatedRaw", max=u64::MAX, down2=u64::MAX-1,
            down4=u64::MAX-3, db=cfg.database, table=cfg.table);
        let size = q.len();
        let response = ep
            .client
            .post(&url, &ep.auth, q.into(), size)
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

    fn test_exporter_with_buffer(
        url: Url,
        policy: TransportErrorPolicy,
        tcp_send_buffer_bytes: Option<usize>,
    ) -> (mpsc::Sender<SAIStatsBatchMessage>, Exporter) {
        let mut cfg: Config = serde_yaml::from_str(
            "endpoint: https://localhost\ndatabase: db\ntable: t\nsource: device\nuser: test\npassword_file: unused\ncpus: [0]\nin_flight: 1",
        ).unwrap();
        assert_eq!(cfg.transport_error_policy, TransportErrorPolicy::Stop);
        cfg.transport_error_policy = policy;
        cfg.tcp_send_buffer_bytes = tcp_send_buffer_bytes;
        let endpoint = Endpoint {
            client: HttpClient::new(&cfg).unwrap(),
            url,
            auth: basic_auth("test", "test"),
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
        body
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
            sink.submitted.add(shape);
        }
        sink.pending.spawn(std::future::pending::<Attempt>());
        sink.complete(Ok((
            shape,
            Err(InsertError::Unavailable("lost response".into())),
        )))
        .unwrap();
        sink.complete(Ok((shape, Ok(100)))).unwrap();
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
                    Err(InsertError::response(status, "server exception"))
                )))
                .is_err());
        }
    }
}
