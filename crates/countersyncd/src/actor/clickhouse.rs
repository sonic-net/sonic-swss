//! Streams decoded SAI counters to ClickHouse:
//!
//! ```sh
//! countersyncd --enable-clickhouse --clickhouse-endpoint https://clickhouse.example:8443 \
//!     --clickhouse-user countersyncd --clickhouse-password-file /etc/sonic/hft/clickhouse.key
//! ```
//!
//! `--help` describes the other options. The file contains the password. With the option
//! `--clickhouse-password`, the process list would show it to every user of the switch.
//! `show techsupport` collects this list and `/etc`, but no files with a name like `*.key`.
//! `clickhouse/tables.sql` of this crate creates the tables on the server, with the names
//! that are the default here, and views to query them. Several switches can use the same
//! tables. The image of a switch has the file in `/usr/share/swss/clickhouse`.
//!
//! The actor receives the same batches as the other recipients of the IPFIX actor. It
//! only collects them. All batches of a short time window become one INSERT, which is
//! encoded and sent by other threads. An INSERT that fails is counted, but not repeated.
mod catalog;
mod native;
mod samples;

use crate::message::saistats::SAIStatsBatchMessage;
use bytes::Bytes;
use catalog::Catalog;
use clap::builder::NonEmptyStringValueParser;
use reqwest::{
    header::{CONTENT_ENCODING, CONTENT_LENGTH},
    Body, Certificate, Client, StatusCode, Url,
};
use std::{
    collections::hash_map::RandomState,
    error::Error,
    fs,
    hash::BuildHasher,
    io,
    net::SocketAddr,
    ops::AddAssign,
    path::{Path, PathBuf},
    sync::Arc,
    time::Duration,
};
use swss_common::DbConnector;
use tokio::{
    runtime::{Builder, Handle},
    sync::mpsc::{channel, Receiver, Sender},
    task::{spawn_blocking, JoinError, JoinSet},
    time::{interval, sleep_until, Instant, MissedTickBehavior},
};

const MIB: u64 = 1024 * 1024;
const BODY_PART: usize = 64 * 1024;
/// The IPFIX actor limits each of these batches to about 8192 counters.
const QUEUED_BATCHES: usize = 64;
/// Threads that encode, and threads that encrypt and send.
const THREADS: usize = 4;
const CONNECT_TIMEOUT: Duration = Duration::from_secs(10);
const FIRST_RETRY_DELAY: Duration = Duration::from_secs(1);
const MAX_RETRY_DELAY: Duration = Duration::from_secs(30);
const SOCK_PATH: &str = "/var/run/redis/redis.sock";
const CONFIG_DB_ID: i32 = 4;
/// The host name of every switch until it gets another one.
const DEFAULT_HOST_NAME: &str = "sonic";

#[derive(Clone, Copy, PartialEq, clap::ValueEnum)]
enum TransportErrorPolicy {
    /// End the daemon
    Stop,
    /// Drop counters and connect again, after a delay that grows with each attempt
    DropAndReconnect,
}

/// Command-line options of the ClickHouse sink.
#[derive(clap::Args)]
pub struct ClickHouseArgs {
    /// Export counters to ClickHouse
    #[arg(long, default_value = "false", requires = "endpoint")]
    pub enable_clickhouse: bool,

    /// HTTPS URL of ClickHouse, without credentials or parameters
    #[arg(long = "clickhouse-endpoint", value_name = "URL")]
    endpoint: Option<String>,

    /// Connect to this address instead of resolving the host name of the endpoint
    #[arg(long = "clickhouse-connect-addr", value_name = "IP:PORT")]
    connect_addr: Option<SocketAddr>,

    /// PEM file with a CA certificate to trust in addition to those of the system
    #[arg(long = "clickhouse-ca-file")]
    ca_file: Option<PathBuf>,

    /// ClickHouse user
    #[arg(
        long = "clickhouse-user",
        default_value = "default",
        value_parser = NonEmptyStringValueParser::new()
    )]
    user: String,

    /// Password of the user. The process list shows it, unless it comes from the environment
    #[arg(
        long = "clickhouse-password",
        env = "CLICKHOUSE_PASSWORD",
        hide_env_values = true
    )]
    password: Option<String>,

    /// File that contains the password of the user
    #[arg(long = "clickhouse-password-file", conflicts_with = "password")]
    password_file: Option<PathBuf>,

    /// Database of both tables
    #[arg(long = "clickhouse-database", default_value = "hft", value_parser = identifier)]
    database: String,

    /// Table of the counter values
    #[arg(long = "clickhouse-table", default_value = "samples", value_parser = identifier)]
    table: String,

    /// Table of the counter names
    #[arg(long = "clickhouse-layout-table", default_value = "layouts", value_parser = identifier)]
    layout_table: String,

    /// Name of this switch in the table of the counter names, by default its host name
    ///
    /// Several switches can have the default host name `sonic`. So the MAC address of
    /// the switch is added to this name.
    #[arg(
        long = "clickhouse-source",
        default_value_t = host_name(),
        value_parser = NonEmptyStringValueParser::new()
    )]
    source: String,

    /// Counter values per INSERT, in bytes before encoding
    #[arg(
        long = "clickhouse-batch-bytes",
        default_value_t = 32 * MIB,
        value_parser = clap::value_parser!(u64).range(MIB..=256 * MIB)
    )]
    batch_bytes: u64,

    /// Longest time in milliseconds to collect counters for an INSERT
    #[arg(
        long = "clickhouse-flush-ms",
        default_value = "1000",
        value_parser = clap::value_parser!(u64).range(1..=5000)
    )]
    flush_ms: u64,

    /// Limit of concurrent INSERTs, each on its own connection
    ///
    /// The default is for a server at a round-trip time of 200 ms, where new connections
    /// need seconds to become fast. A near server only gets a few INSERTs at a time. The
    /// server has to allow as many queries for each switch (max_concurrent_queries). All
    /// INSERTs together hold at most 4 GiB of counters, before encoding.
    #[arg(
        long = "clickhouse-in-flight",
        default_value = "128",
        value_parser = clap::value_parser!(u64).range(1..=256)
    )]
    in_flight: u64,

    /// Zstd compression level
    #[arg(
        long = "clickhouse-zstd-level",
        default_value = "-14",
        allow_negative_numbers = true,
        value_parser = clap::value_parser!(i32).range(-131072..=22)
    )]
    zstd_level: i32,

    /// What to do when the server cannot be reached or is overloaded
    #[arg(long = "clickhouse-transport-error-policy", default_value = "stop")]
    transport_error_policy: TransportErrorPolicy,

    /// Timeout of an INSERT in seconds
    #[arg(
        long = "clickhouse-request-timeout-seconds",
        default_value = "45",
        value_parser = clap::value_parser!(u64).range(1..=900)
    )]
    request_timeout_seconds: u64,

    /// Interval in seconds for logging how many counters were stored
    #[arg(
        long = "clickhouse-report-seconds",
        default_value = "60",
        value_parser = clap::value_parser!(u64).range(1..=3600)
    )]
    report_seconds: u64,
}

fn host_name() -> String {
    let name = read(Path::new("/proc/sys/kernel/hostname"));
    name.unwrap_or_default().trim().to_owned()
}

/// The views cannot tell switches with the same name apart, so the default one gets a suffix.
fn unique_name(name: String, mac: impl FnOnce() -> Result<String, String>) -> String {
    if name != DEFAULT_HOST_NAME {
        return name;
    }
    match mac() {
        Ok(mac) => format!("{name}-{}", mac.replace(':', "").to_lowercase()),
        Err(e) => {
            log::warn!("ClickHouse source {name} may not be unique: {e}");
            name
        }
    }
}

fn mac_address() -> Result<String, String> {
    let db = DbConnector::new_unix(CONFIG_DB_ID, SOCK_PATH, 0).map_err(|e| e.to_string())?;
    let mac = db.hget("DEVICE_METADATA|localhost", "mac");
    match mac.map_err(|e| e.to_string())? {
        Some(mac) => Ok(mac.to_string_lossy().into_owned()),
        None => Err("CONFIG_DB has no MAC address".into()),
    }
}

/// The INSERT statements contain these names as they are.
fn identifier(name: &str) -> Result<String, &'static str> {
    let is_plain = |c: char| c.is_ascii_alphanumeric() || c == '_';
    if name.is_empty()
        || name.starts_with(|c: char| c.is_ascii_digit())
        || !name.chars().all(is_plain)
    {
        return Err("not a plain identifier");
    }
    Ok(name.to_owned())
}

fn read(path: &Path) -> Result<String, String> {
    fs::read_to_string(path).map_err(|e| format!("{}: {e}", path.display()))
}

#[derive(Clone, Debug)]
enum InsertError {
    /// The server may work again later.
    Unavailable(String),
    Fatal(String),
}

impl From<reqwest::Error> for InsertError {
    fn from(error: reqwest::Error) -> Self {
        let error = error.without_url();
        let mut message = format!("ClickHouse {error}");
        // Such as "connection refused" or a certificate that is not trusted.
        let mut source = error.source();
        while let Some(cause) = source {
            message += &format!(": {cause}");
            source = cause.source();
        }
        Self::Unavailable(message)
    }
}

struct Endpoint {
    client: Client,
    user: String,
    password: Option<String>,
    samples: Url,
    layouts: Url,
}

impl Endpoint {
    fn new(config: &ClickHouseArgs) -> Result<Self, String> {
        let mut url = Url::parse(config.endpoint.as_deref().unwrap_or_default())
            .map_err(|e| format!("ClickHouse endpoint: {e}"))?;
        let has_extras = !url.username().is_empty()
            || url.password().is_some()
            || url.query().is_some()
            || url.fragment().is_some();
        if url.scheme() != "https" || has_extras {
            return Err(
                "ClickHouse endpoint must be HTTPS, without credentials or parameters".into(),
            );
        }
        let mut client = Client::builder()
            .no_proxy()
            .redirect(reqwest::redirect::Policy::none())
            .connect_timeout(CONNECT_TIMEOUT)
            .timeout(Duration::from_secs(config.request_timeout_seconds))
            // ClickHouse closes idle connections after 10 s by default.
            .pool_idle_timeout(Duration::from_secs(5));
        if let (Some(host), Some(address)) = (url.host_str(), config.connect_addr) {
            client = client.resolve(host, address);
            // A port in the URL would take precedence over the one of the address.
            url.set_port(Some(address.port()))
                .expect("an HTTPS URL can have a port");
        }
        if let Some(path) = &config.ca_file {
            let certificate = Certificate::from_pem(read(path)?.as_bytes());
            client = client.add_root_certificate(certificate.map_err(|e| e.to_string())?);
        }
        let password = match &config.password_file {
            // Without the end of the line, which editors and `echo` add.
            Some(path) => Some(read(path)?.trim_end_matches(['\r', '\n']).to_owned()),
            None => config.password.clone(),
        };
        let insert = |table: &str, columns: &str| {
            let database = &config.database;
            let query = format!("INSERT INTO {database}.{table} ({columns}) FORMAT Native");
            let mut url = url.clone();
            // The reply then means that the data is committed.
            url.query_pairs_mut()
                .append_pair("query", &query)
                .append_pair("async_insert", "0")
                .append_pair("wait_end_of_query", "1");
            url
        };
        Ok(Self {
            samples: insert(
                &config.table,
                "run_id,block_no,layout_id,timestamps_ns,origins,offsets32",
            ),
            layouts: insert(&config.layout_table, "source,run_id,layout_id,fields"),
            client: client
                .build()
                .map_err(|e| format!("ClickHouse client: {e}"))?,
            user: config.user.clone(),
            password,
        })
    }

    /// Send Native blocks as Zstd frames. Success means that all of them are committed.
    async fn insert(&self, url: &Url, body: Vec<u8>) -> Result<(), InsertError> {
        // The client copies what it gets at once, and keeps a body that is not a stream until
        // the reply. Parts save both.
        let (size, body) = (body.len(), Bytes::from(body));
        let part = move |start| io::Result::Ok(body.slice(start..size.min(start + BODY_PART)));
        let parts = tokio_stream::iter((0..size).step_by(BODY_PART).map(part));
        let response = self
            .client
            .post(url.clone())
            .basic_auth(&self.user, self.password.as_ref())
            .header(CONTENT_ENCODING, "zstd")
            .header(CONTENT_LENGTH, size)
            .body(Body::wrap_stream(parts))
            .send()
            .await?;
        let status = response.status();
        let code = response
            .headers()
            .get("x-clickhouse-exception-code")
            .cloned();
        let text = response.text().await?;
        // An error after the start of a response only appears in its text.
        if status == StatusCode::OK && code.is_none() && text.is_empty() {
            return Ok(());
        }
        let text: String = text.trim().chars().take(1000).collect();
        let message = format!("ClickHouse INSERT failed ({status}): {text}");
        let code = code.and_then(|code| code.to_str().ok()?.parse().ok());
        Err(match (status.as_u16(), code) {
            (408 | 429 | 502 | 503 | 504, _) => InsertError::Unavailable(message),
            // TOO_MANY_SIMULTANEOUS_QUERIES, MEMORY_LIMIT_EXCEEDED, NOT_ENOUGH_SPACE,
            // TOO_MANY_PARTS, QUERY_WAS_CANCELLED (by a shutdown).
            (500, Some(202 | 241 | 243 | 252 | 394)) => InsertError::Unavailable(message),
            _ => InsertError::Fatal(message),
        })
    }
}

/// Starts the threads that encode and send. These do not hold up receiving and decoding
/// on the other threads, and exist until the process ends.
fn start_workers() -> io::Result<Handle> {
    let runtime = Builder::new_multi_thread()
        .thread_name("ch-worker")
        .worker_threads(THREADS)
        .max_blocking_threads(THREADS)
        .enable_all()
        .build()?;
    let handle = runtime.handle().clone();
    std::mem::forget(runtime);
    Ok(handle)
}

#[derive(Clone, Copy, Debug, Default, PartialEq)]
struct Counts {
    inserts: u64,
    records: u64,
    points: u64,
}

impl AddAssign for Counts {
    fn add_assign(&mut self, other: Self) {
        self.inserts += other.inserts;
        self.records += other.records;
        self.points += other.points;
    }
}

/// What an INSERT held, and its numbers of blocks and bytes if it was committed.
type Outcome = (Counts, Result<(u64, u64), InsertError>);

pub struct ClickHouseActor {
    config: ClickHouseArgs,
    workers: Handle,
    input: Receiver<SAIStatsBatchMessage>,
    endpoint: Arc<Endpoint>,
    /// A new ID per process. Together with `layout_id` it identifies a layout.
    run: String,
    /// The first column of every block of samples: `run_id`.
    run_column: Arc<[u8]>,
    catalog: Catalog,
    /// The next INSERT, what it holds, and when to send it.
    batches: Vec<SAIStatsBatchMessage>,
    size: Counts,
    deadline: Instant,
    inserts: JoinSet<Outcome>,
    sent: Counts,
    committed: Counts,
    committed_blocks: u64,
    committed_bytes: u64,
    discarded: Counts,
    /// Set while the server is unavailable. Everything received until then is dropped.
    retry_at: Option<Instant>,
    retry_delay: Duration,
    retries: u64,
}

impl ClickHouseActor {
    /// Returns the actor and the channel for its input.
    pub fn new(mut config: ClickHouseArgs) -> Result<(Self, Sender<SAIStatsBatchMessage>), String> {
        config.in_flight = config.in_flight.min(4096 * MIB / config.batch_bytes);
        config.source = unique_name(config.source, mac_address);
        let endpoint = Endpoint::new(&config)?;
        let workers = start_workers().map_err(|e| e.to_string())?;
        let run = read(Path::new("/proc/sys/kernel/random/uuid"))?;
        Ok(Self::with_endpoint(config, workers, endpoint, run.trim()))
    }

    fn with_endpoint(
        config: ClickHouseArgs,
        workers: Handle,
        endpoint: Endpoint,
        run: &str,
    ) -> (Self, Sender<SAIStatsBatchMessage>) {
        let (sender, input) = channel(QUEUED_BATCHES);
        let mut run_column = Vec::new();
        native::column(&mut run_column, "run_id", "String");
        native::string(&mut run_column, run);
        let catalog = Catalog::new(&config.source, &run_column);
        let actor = Self {
            config,
            workers,
            input,
            endpoint: Arc::new(endpoint),
            run: run.to_owned(),
            run_column: run_column.into(),
            catalog,
            batches: Vec::new(),
            size: Counts::default(),
            deadline: Instant::now(),
            inserts: JoinSet::new(),
            sent: Counts::default(),
            committed: Counts::default(),
            committed_blocks: 0,
            committed_bytes: 0,
            discarded: Counts::default(),
            retry_at: None,
            retry_delay: FIRST_RETRY_DELAY,
            retries: 0,
        };
        (actor, sender)
    }

    /// Runs until the input is closed and everything is sent, or until an error.
    pub async fn run(&mut self) -> Result<(), String> {
        log::info!(
            "ClickHouse actor ready source={} run={} zstd_level={}",
            self.config.source,
            self.run,
            self.config.zstd_level
        );
        let mut report = interval(Duration::from_secs(self.config.report_seconds));
        report.set_missed_tick_behavior(MissedTickBehavior::Skip);
        loop {
            tokio::select! {
                biased;
                _ = report.tick() => self.report("ACK"),
                Some(outcome) = self.inserts.join_next() => self.complete(outcome)?,
                _ = sleep_until(self.deadline), if !self.batches.is_empty() => self.flush().await?,
                batch = self.input.recv() => match batch {
                    Some(batch) => self.accept(batch).await?,
                    None => break,
                },
            }
        }
        self.flush().await?;
        // Do not delay a shutdown for a server that is not available.
        while self.retry_at.is_none() {
            match self.inserts.join_next().await {
                Some(outcome) => self.complete(outcome)?,
                None => break,
            }
        }
        self.inserts.shutdown().await;
        self.report("drained");
        Ok(())
    }

    fn report(&self, event: &str) {
        let (sent, committed, discarded) = (&self.sent, &self.committed, &self.discarded);
        log::info!(
            "ClickHouse {event} run={} inserts={} blocks={} records={} points={} body_bytes={} \
             unacked_inserts={} unacked_points={} discarded_records={} discarded_points={} \
             retries={} queue={}",
            self.run,
            committed.inserts,
            self.committed_blocks,
            committed.records,
            committed.points,
            self.committed_bytes,
            sent.inserts - committed.inserts,
            sent.points - committed.points,
            discarded.records,
            discarded.points,
            self.retries,
            self.input.len(),
        );
    }

    async fn accept(&mut self, batch: SAIStatsBatchMessage) -> Result<(), String> {
        let is_due = self.retry_at.is_some_and(|at| at <= Instant::now());
        if is_due && self.inserts.is_empty() {
            self.retry_at = None;
            self.retries += 1;
            self.catalog.clear();
            log::info!("ClickHouse retrying run={}", self.run);
        }
        let counts = Counts {
            inserts: 0,
            records: batch.record_count() as u64,
            points: batch.counter_count() as u64,
        };
        if self.retry_at.is_some() {
            self.discarded += counts;
            return Ok(());
        }
        if self.batches.is_empty() {
            self.deadline = Instant::now() + Duration::from_millis(self.config.flush_ms);
        }
        self.batches.push(batch);
        self.size += counts;
        if 8 * self.size.points >= self.config.batch_bytes {
            self.flush().await?;
        }
        Ok(())
    }

    async fn flush(&mut self) -> Result<(), String> {
        if self.inserts.len() as u64 >= self.config.in_flight {
            if let Some(outcome) = self.inserts.join_next().await {
                self.complete(outcome)?;
            }
        }
        // A failed INSERT has also discarded the collected batches.
        if !self.batches.is_empty() {
            self.send()?;
        }
        Ok(())
    }

    fn send(&mut self) -> Result<(), String> {
        let batches = std::mem::take(&mut self.batches);
        let counts = Counts {
            inserts: 1,
            ..std::mem::take(&mut self.size)
        };
        let (level, run_column) = (self.config.zstd_level, Arc::clone(&self.run_column));
        let layouts = samples::layouts(&batches);
        let resolved = self.catalog.resolve(&layouts, level);
        let (ids, registrations): (Vec<_>, Vec<_>) = resolved
            .map_err(|e| format!("ClickHouse compression: {e}"))?
            .into_iter()
            .unzip();
        // Later INSERTs have higher block numbers, although several are encoded at once.
        let block_no = self.sent.inserts << 32;
        self.sent += counts;
        let endpoint = Arc::clone(&self.endpoint);
        let insert = async move {
            let layouts: Vec<_> = layouts.into_iter().zip(ids).collect();
            let encode = move || samples::encode(&batches, &layouts, block_no, &run_column, level);
            let (body, blocks) = spawn_blocking(encode)
                .await
                .unwrap_or_else(|panic| Err(io::Error::other(panic)))
                .map_err(|e| InsertError::Fatal(format!("ClickHouse compression: {e}")))?;
            for registration in registrations {
                registration.publish(&endpoint).await?;
            }
            let bytes = body.len() as u64;
            endpoint.insert(&endpoint.samples, body).await?;
            Ok((blocks, bytes))
        };
        self.inserts
            .spawn_on(async move { (counts, insert.await) }, &self.workers);
        Ok(())
    }

    fn complete(&mut self, outcome: Result<Outcome, JoinError>) -> Result<(), String> {
        let (counts, result) = outcome.map_err(|e| e.to_string())?;
        let reconnect =
            self.config.transport_error_policy == TransportErrorPolicy::DropAndReconnect;
        match result {
            Ok((blocks, bytes)) => {
                #[cfg(feature = "benchmark")]
                log::info!(
                    "Benchmark INSERT ACK run={} blocks={blocks} records={} points={} body_bytes={bytes}",
                    self.run,
                    counts.records,
                    counts.points,
                );
                self.committed += counts;
                self.committed_blocks += blocks;
                self.committed_bytes += bytes;
                self.retry_delay = FIRST_RETRY_DELAY;
            }
            Err(InsertError::Unavailable(reason)) if reconnect => {
                if self.retry_at.is_none() {
                    self.suspend(&reason);
                }
            }
            Err(InsertError::Unavailable(reason) | InsertError::Fatal(reason)) => {
                return Err(reason)
            }
        }
        Ok(())
    }

    fn suspend(&mut self, reason: &str) {
        self.batches.clear();
        self.discarded += std::mem::take(&mut self.size);
        // Spread the retries of switches that lost the same server.
        let random = RandomState::new().hash_one(0) as f64 / u64::MAX as f64;
        let delay = self.retry_delay.mul_f64(0.5 + random / 2.0);
        self.retry_delay = MAX_RETRY_DELAY.min(2 * self.retry_delay);
        self.retry_at = Some(Instant::now() + delay);
        log::warn!(
            "ClickHouse unavailable run={} retry_ms={}: {reason}",
            self.run,
            delay.as_millis()
        );
    }
}

#[cfg(test)]
mod tests {
    use super::{native::Reader, samples::Fields, *};
    use crate::message::saistats::{SAIStatMetadata, SAIStatsBatch};
    use clap::{error::ErrorKind, Parser};
    use tokio::{
        io::{AsyncReadExt, AsyncWriteExt},
        net::TcpListener,
        task::JoinHandle,
    };

    const OK: &str = "200 OK\r\nContent-Length: 0\r\n\r\n";
    const LOST: &str = "";

    #[derive(clap::Parser)]
    struct Cli {
        #[command(flatten)]
        clickhouse: ClickHouseArgs,
    }

    fn parse(options: &[&str]) -> Result<ClickHouseArgs, clap::Error> {
        let fixed = [
            "countersyncd",
            "--clickhouse-endpoint=https://clickhouse:8443",
            "--clickhouse-user=writer",
            "--clickhouse-password=secret",
            "--clickhouse-source=switch",
        ];
        Cli::try_parse_from(fixed.iter().chain(options)).map(|cli| cli.clickhouse)
    }

    type Requests = JoinHandle<Vec<(String, Vec<u8>)>>;

    /// An actor and its server, which gives these replies to consecutive requests.
    /// `LOST` closes the connection instead. Returns the path and Native body of each.
    async fn connect(
        policy: &str,
        replies: &'static [&'static str],
    ) -> (ClickHouseActor, Sender<SAIStatsBatchMessage>, Requests) {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let address = listener.local_addr().unwrap();
        let config = parse(&[
            &format!("--clickhouse-connect-addr={address}"),
            &format!("--clickhouse-transport-error-policy={policy}"),
            "--clickhouse-flush-ms=5000",
        ])
        .unwrap();
        let mut endpoint = Endpoint::new(&config).unwrap();
        for url in [&mut endpoint.samples, &mut endpoint.layouts] {
            url.set_scheme("http").unwrap();
        }
        let (actor, input) =
            ClickHouseActor::with_endpoint(config, Handle::current(), endpoint, "run");
        let server = tokio::spawn(async move {
            let mut requests = Vec::new();
            for reply in replies {
                let (mut socket, _) = listener.accept().await.unwrap();
                let mut head = Vec::new();
                while !head.ends_with(b"\r\n\r\n") {
                    head.push(socket.read_u8().await.unwrap());
                }
                let head = String::from_utf8(head).unwrap();
                assert!(head.contains("\r\nauthorization: Basic d3JpdGVyOnNlY3JldA==\r\n"));
                assert!(head.contains("\r\ncontent-encoding: zstd\r\n"));
                let mut lines = head.lines();
                let path = lines.next().unwrap().split(' ').nth(1).unwrap().to_owned();
                let size = lines.find_map(|line| line.strip_prefix("content-length: "));
                let mut body = vec![0; size.unwrap().parse().unwrap()];
                socket.read_exact(&mut body).await.unwrap();
                if *reply != LOST {
                    let reply = format!(
                        "HTTP/1.1 {}",
                        reply.replace("\r\n\r\n", "\r\nConnection: close\r\n\r\n")
                    );
                    socket.write_all(reply.as_bytes()).await.unwrap();
                }
                requests.push((path, zstd::decode_all(body.as_slice()).unwrap()));
            }
            requests
        });
        (actor, input, server)
    }

    fn layout(name: &str, fields: u32) -> Fields {
        (0..fields)
            .map(|id| SAIStatMetadata::new(name, 1, id))
            .collect()
    }

    fn batch(records: &[(u64, &Fields, Vec<u64>)]) -> SAIStatsBatchMessage {
        let mut batch = SAIStatsBatch::default();
        for (time, fields, values) in records {
            batch.push_shared_record(*time, Arc::clone(fields), values.iter().copied());
        }
        Arc::new(batch)
    }

    struct Stored {
        block_no: u64,
        layout_id: u64,
        records: Vec<(u64, Vec<u64>)>,
    }

    /// Restores the counters like the table does.
    fn samples(body: &[u8]) -> Vec<Stored> {
        let mut body = Reader(body);
        let mut blocks = Vec::new();
        while !body.0.is_empty() {
            assert_eq!((body.varuint(), body.varuint()), (6, 1));
            body.expect_column("run_id", "String");
            assert_eq!(body.string(), "run");
            body.expect_column("block_no", "UInt64");
            let block_no = body.uint64();
            body.expect_column("layout_id", "UInt64");
            let layout_id = body.uint64();
            body.expect_column("timestamps_ns", "Array(UInt64)");
            let times = body.uint64_array();
            body.expect_column("origins", "Array(UInt64)");
            let origins = body.uint64_array();
            body.expect_column("offsets32", "Array(Array(UInt32))");
            let ends = body.uint64_array();
            assert_eq!(ends.len(), times.len());
            let mut records = Vec::new();
            for (row, (time, end)) in times.into_iter().zip(ends).enumerate() {
                assert_eq!(end, ((row + 1) * origins.len()) as u64);
                let restore = |origin: &u64| origin.wrapping_add(body.uint32().into());
                records.push((time, origins.iter().map(restore).collect()));
            }
            blocks.push(Stored {
                block_no,
                layout_id,
                records,
            });
        }
        blocks
    }

    #[tokio::test]
    async fn one_insert_stores_every_value_of_all_layouts() {
        let (mut actor, input, server) = connect("stop", &[OK, OK]).await;
        let layouts = [layout("port", 5000), layout("queue", 3)];
        // Counters of any size that wrap, decrease, and once leave the range of a block.
        let value = |time: u64, i: u64| {
            let jump = if time >= 37 && i == 1 { 1 << 33 } else { 0 };
            (i << 40).wrapping_sub(3 * time) ^ jump
        };
        let record = |time, fields: &Fields| {
            (
                time,
                (0..fields.len() as u64)
                    .map(|i| value(time, i))
                    .collect::<Vec<_>>(),
            )
        };
        let inputs: Vec<_> = (0..40)
            .map(|time| {
                let rows = layouts
                    .each_ref()
                    .map(|fields| (time, fields, record(time, fields).1));
                batch(&rows)
            })
            .collect();
        tokio::spawn(async move {
            for batch in inputs {
                input.send(batch).await.unwrap();
            }
        });
        actor.run().await.unwrap();
        let requests = server.await.unwrap();

        let options = "+FORMAT+Native&async_insert=0&wait_end_of_query=1";
        let query = "/?query=INSERT+INTO+hft.layouts+%28source%2Crun_id%2Clayout_id%2Cfields%29";
        assert_eq!(requests[0].0, format!("{query}{options}"));
        let mut names = Reader(&requests[0].1);
        assert_eq!((names.varuint(), names.varuint()), (4, 1));
        names.expect_column("source", "String");
        assert_eq!(names.string(), "switch");
        names.expect_column("run_id", "String");
        assert_eq!(names.string(), "run");
        assert!(requests[1]
            .0
            .starts_with("/?query=INSERT+INTO+hft.samples+%28run_id"));
        assert!(requests[1]
            .0
            .ends_with(&format!("origins%2Coffsets32%29{options}")));
        let stored = samples(&requests[1].1);
        let shape: Vec<_> = stored
            .iter()
            .map(|b| (b.block_no, b.layout_id, b.records.len()))
            .collect();
        assert_eq!(shape, [(0, 1, 37), (1, 1, 3), (2, 2, 37), (3, 2, 3)]);
        for (id, fields) in (1..).zip(&layouts) {
            let of_layout = stored.iter().filter(|block| block.layout_id == id);
            let records: Vec<_> = of_layout.flat_map(|block| &block.records).collect();
            assert_eq!(records.len(), 40);
            assert!(records
                .into_iter()
                .zip(0..)
                .all(|(stored, time)| *stored == record(time, fields)));
        }
        let expected = Counts {
            inserts: 1,
            records: 80,
            points: 40 * 5003,
        };
        assert_eq!((actor.sent, actor.committed), (expected, expected));
    }

    #[tokio::test]
    async fn times_never_decrease_within_a_block() {
        let (mut actor, input, server) = connect("stop", &[OK, OK]).await;
        let port = layout("port", 1);
        // The clock was set back once.
        let records = [5, 7, 7, 3, 4].map(|time| (time, &port, vec![time]));
        input.send(batch(&records)).await.unwrap();
        drop(input);
        actor.run().await.unwrap();
        let requests = server.await.unwrap();
        let blocks: Vec<Vec<_>> = samples(&requests[1].1)
            .into_iter()
            .map(|block| block.records.into_iter().map(|(time, _)| time).collect())
            .collect();
        assert_eq!(blocks, [vec![5, 7, 7], vec![3, 4]]);
    }

    #[tokio::test]
    async fn thousands_of_layouts_keep_their_order() {
        let (mut actor, input, server) = connect("stop", &[OK, OK]).await;
        // One template per queue.
        let queues: Vec<_> = (0..4096).map(|_| layout("queue", 1)).collect();
        for time in [1, 2] {
            let records: Vec<_> = (0..)
                .zip(&queues)
                .map(|(i, fields)| (time, fields, vec![i + time]))
                .collect();
            input.send(batch(&records)).await.unwrap();
        }
        drop(input);
        actor.run().await.unwrap();
        let requests = server.await.unwrap();
        let stored = samples(&requests[1].1);
        assert_eq!(stored.len(), queues.len());
        for (i, block) in (0..).zip(stored) {
            assert_eq!((block.block_no, block.layout_id), (i, i + 1));
            assert_eq!(block.records, [(1, vec![i + 1]), (2, vec![i + 2])]);
        }
    }

    #[tokio::test]
    async fn loses_no_track_of_counters_while_the_server_is_unavailable() {
        let (mut actor, input, server) = connect("drop-and-reconnect", &[OK, LOST, OK, OK]).await;
        let port = layout("port", 1);
        // The server got the first INSERT, but its reply is lost. Never repeat it.
        actor.accept(batch(&[(1, &port, vec![1])])).await.unwrap();
        actor.flush().await.unwrap();
        actor.accept(batch(&[(2, &port, vec![2])])).await.unwrap();
        let outcome = actor.inserts.join_next().await.unwrap();
        actor.complete(outcome).unwrap();
        actor.accept(batch(&[(3, &port, vec![3])])).await.unwrap();
        assert_eq!(actor.discarded.points, 2);

        sleep_until(actor.retry_at.unwrap()).await;
        input.send(batch(&[(4, &port, vec![4])])).await.unwrap();
        drop(input);
        actor.run().await.unwrap();
        let requests = server.await.unwrap();
        let (first, second) = (samples(&requests[1].1), samples(&requests[3].1));
        assert_eq!((first[0].block_no, second[0].block_no), (0, 1 << 32));
        assert_eq!(
            (first[0].layout_id, &first[0].records[..]),
            (1, &[(1, vec![1])][..])
        );
        assert_eq!(
            (second[0].layout_id, &second[0].records[..]),
            (2, &[(4, vec![4])][..])
        );
        assert_eq!(
            (
                actor.sent.points,
                actor.committed.points,
                actor.discarded.points
            ),
            (2, 1, 2)
        );
        assert_eq!((actor.retries, actor.retry_delay), (1, FIRST_RETRY_DELAY));
    }

    #[tokio::test]
    async fn only_an_empty_success_confirms_an_insert() {
        for (replies, expected) in [
            (&[OK], "Ok"),
            (&["200 OK\r\nContent-Length: 5\r\n\r\nerror"], "Fatal"),
            (
                &["200 OK\r\nX-ClickHouse-Exception-Code: 60\r\nContent-Length: 0\r\n\r\n"],
                "Fatal",
            ),
            (
                &["401 No\r\nX-ClickHouse-Exception-Code: 516\r\nContent-Length: 0\r\n\r\n"],
                "Fatal",
            ),
            (
                &["302 Found\r\nLocation: /\r\nContent-Length: 0\r\n\r\n"],
                "Fatal",
            ),
            (
                &["500 No\r\nX-ClickHouse-Exception-Code: 60\r\nContent-Length: 0\r\n\r\n"],
                "Fatal",
            ),
            (
                &["500 No\r\nX-ClickHouse-Exception-Code: 243\r\nContent-Length: 0\r\n\r\n"],
                "Unavailable",
            ),
            (
                &["500 No\r\nX-ClickHouse-Exception-Code: 252\r\nContent-Length: 0\r\n\r\n"],
                "Unavailable",
            ),
            (&["503 No\r\nContent-Length: 0\r\n\r\n"], "Unavailable"),
            (&[LOST], "Unavailable"),
        ] {
            let (actor, _input, server) = connect("stop", replies).await;
            let body = zstd::encode_all(&b"x"[..], 1).unwrap();
            let result = actor.endpoint.insert(&actor.endpoint.samples, body).await;
            let name = match result {
                Ok(()) => "Ok",
                Err(InsertError::Fatal(_)) => "Fatal",
                Err(InsertError::Unavailable(_)) => "Unavailable",
            };
            assert_eq!(name, expected, "{replies:?}");
            server.await.unwrap();
        }
    }

    #[tokio::test]
    async fn stops_on_an_error_unless_configured_to_reconnect() {
        let (mut actor, input, _server) = connect("stop", &[LOST]).await;
        input
            .send(batch(&[(1, &layout("port", 1), vec![1])]))
            .await
            .unwrap();
        drop(input);
        assert!(actor.run().await.is_err());
        assert_eq!((actor.sent.points, actor.committed.points), (1, 0));
    }

    #[tokio::test]
    async fn waits_longer_after_every_failure() {
        let (mut actor, _input, _server) = connect("drop-and-reconnect", &[]).await;
        for seconds in [1, 2, 4, 8, 16, 30, 30] {
            let longest = Duration::from_secs(seconds);
            let start = Instant::now();
            actor.suspend("test");
            // Up to half of a delay is random.
            let delay = actor.retry_at.unwrap() - start;
            assert!(delay >= longest / 2 && delay < longest * 11 / 10);
        }
    }

    #[tokio::test]
    async fn shutdown_does_not_wait_for_an_unavailable_server() {
        let (mut actor, input, _server) = connect("drop-and-reconnect", &[]).await;
        actor.inserts.spawn(std::future::pending());
        actor.suspend("test");
        drop(input);
        let run = tokio::time::timeout(Duration::from_secs(5), actor.run());
        run.await.unwrap().unwrap();
    }

    #[test]
    fn only_the_endpoint_is_required() {
        let enabled = |options: &[&str]| {
            let args = ["countersyncd", "--enable-clickhouse"];
            Cli::try_parse_from(args.iter().chain(options)).map(|cli| cli.clickhouse)
        };
        let missing = enabled(&[]).err().unwrap();
        assert_eq!(missing.kind(), ErrorKind::MissingRequiredArgument);
        let config = enabled(&["--clickhouse-endpoint", "https://host"]).unwrap();
        assert!(config.enable_clickhouse);
        assert_eq!(config.source, host_name());
        assert_eq!((config.batch_bytes, config.flush_ms), (32 * MIB, 1000));
        let config = parse(&["--clickhouse-zstd-level", "-5"]).unwrap();
        assert!(!config.enable_clickhouse);
        assert_eq!(config.zstd_level, -5);
    }

    #[test]
    fn the_default_host_name_gets_the_mac_address() {
        let name = |name: &str, mac: Result<&str, &str>| {
            unique_name(name.into(), || mac.map(Into::into).map_err(Into::into))
        };
        let mac = Ok("52:54:00:AB:CD:EF");
        assert_eq!(name("sonic", mac), "sonic-525400abcdef");
        assert_eq!(name("sonic", Err("no MAC address")), "sonic");
        assert_eq!(name("switch-1", mac), "switch-1");
    }

    #[test]
    fn reads_the_password_from_a_file() {
        let file = tempfile::NamedTempFile::new().unwrap();
        fs::write(&file, " from a file \r\n").unwrap();
        let mut config = parse(&[]).unwrap();
        config.password_file = Some(file.path().into());
        let endpoint = Endpoint::new(&config).unwrap();
        assert_eq!(endpoint.password.unwrap(), " from a file ");
        config.password_file = Some("/missing".into());
        assert!(Endpoint::new(&config).is_err());
    }

    #[tokio::test]
    async fn large_batches_reduce_the_inserts_in_flight() {
        for (bytes, in_flight) in [("33554432", 128), ("268435456", 16)] {
            let config = parse(&["--clickhouse-batch-bytes", bytes]).unwrap();
            let (actor, _input) = ClickHouseActor::new(config).unwrap();
            assert_eq!(actor.config.in_flight, in_flight);
        }
    }

    #[tokio::test]
    async fn never_exceeds_the_inserts_in_flight() {
        let (mut actor, _input, _server) = connect("stop", &[]).await;
        actor.config.in_flight = 2;
        let (reply, replied) = tokio::sync::oneshot::channel();
        actor.inserts.spawn(std::future::pending());
        actor.inserts.spawn(async { replied.await.unwrap() });
        let record = (1, &layout("port", 1), vec![1]);
        actor.accept(batch(&[record])).await.unwrap();
        let flush = tokio::time::timeout(Duration::ZERO, actor.flush());
        assert!(flush.await.is_err());
        assert_eq!((actor.sent.inserts, actor.inserts.len()), (0, 2));

        reply.send((Counts::default(), Ok((1, 1)))).ok().unwrap();
        actor.flush().await.unwrap();
        assert_eq!((actor.sent.inserts, actor.inserts.len()), (1, 2));
    }

    #[test]
    fn rejects_invalid_options() {
        for option in [
            "in-flight=0",
            "batch-bytes=1000",
            "request-timeout-seconds=0",
            "zstd-level=99",
            "transport-error-policy=ignore",
            "table=t; SELECT 1",
            "source=",
            // Together with --clickhouse-password.
            "password-file=name",
        ] {
            assert!(
                parse(&[&format!("--clickhouse-{option}")]).is_err(),
                "{option}"
            );
        }
        for endpoint in [
            "http://host",
            "https://user@host",
            "https://host?a=b",
            "host",
        ] {
            let mut config = parse(&[]).unwrap();
            config.endpoint = Some(endpoint.into());
            assert!(Endpoint::new(&config).is_err());
        }
    }
}
