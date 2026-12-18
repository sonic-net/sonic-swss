// Application modules
mod actor;
mod message;
mod sai;
mod utilities;

// External dependencies
use clap::Parser;
use log::{error, info, warn};
use opentelemetry::ExportError;
use std::time::Duration;
use tokio::{spawn, sync::mpsc::channel};

// Internal actor implementations
#[cfg(all(feature = "local-storage", target_pointer_width = "64"))]
use crate::actor::local_storage::{LocalStorage, LocalStorageArgs};
use crate::actor::{
    control_netlink::ControlNetlinkActor,
    counter_db::{CounterDBActor, CounterDBConfig},
    data_netlink::{get_genl_family_group, DataNetlinkActor},
    ipfix::IpfixActor,
    otel::{OtelActor, OtelActorConfig},
    stats_reporter::{ConsoleWriter, StatsReporterActor, StatsReporterConfig},
    swss::SwssActor,
};

// Internal exit codes
use crate::utilities::{set_comm_capacity, set_comm_log_interval_secs, ChannelLabel};
use countersyncd::exit_codes::{EXIT_FAILURE, EXIT_OTEL_EXPORT_RETRIES_EXHAUSTED};

/// Initialize logging based on command line arguments
fn init_logging(log_level: &str, log_format: &str) {
    use env_logger::{Builder, Target, WriteStyle};
    use log::LevelFilter;
    use std::io::Write;

    let level = match log_level.to_lowercase().as_str() {
        "trace" => LevelFilter::Trace,
        "debug" => LevelFilter::Debug,
        "info" => LevelFilter::Info,
        "warn" => LevelFilter::Warn,
        "error" => LevelFilter::Error,
        _ => {
            eprintln!("Invalid log level '{}', using 'info'", log_level);
            LevelFilter::Info
        }
    };

    let mut builder = Builder::new();
    builder.filter_level(level);
    builder.target(Target::Stdout);
    builder.write_style(WriteStyle::Auto);

    match log_format.to_lowercase().as_str() {
        "simple" => {
            builder.format(|buf, record| writeln!(buf, "[{}] {}", record.level(), record.args()));
        }
        "full" => {
            builder.format(|buf, record| {
                writeln!(
                    buf,
                    "[{}] [{}:{}] [{}] {}",
                    chrono::Utc::now().format("%Y-%m-%d %H:%M:%S%.3f"),
                    record.file().unwrap_or("unknown"),
                    record.line().unwrap_or(0),
                    record.level(),
                    record.args()
                )
            });
        }
        _ => {
            eprintln!("Invalid log format '{}', using 'full'", log_format);
            builder.format(|buf, record| {
                writeln!(
                    buf,
                    "[{}] [{}:{}] [{}] {}",
                    chrono::Utc::now().format("%Y-%m-%d %H:%M:%S%.3f"),
                    record.file().unwrap_or("unknown"),
                    record.line().unwrap_or(0),
                    record.level(),
                    record.args()
                )
            });
        }
    }

    builder.init();
}

#[derive(Debug)]
struct SupervisorExit {
    actor_name: &'static str,
    exit_code: i32,
    message: String,
}

/// Below supervisord's default stopwaitsecs (10 s), after which it sends SIGKILL.
#[cfg(all(feature = "local-storage", target_pointer_width = "64"))]
const LOCAL_STORAGE_DRAIN_TIMEOUT: Duration = Duration::from_secs(5);

/// SIGINT and SIGTERM, handled when an enabled sink needs to drain.
struct ShutdownSignals {
    interrupt: tokio::signal::unix::Signal,
    terminate: tokio::signal::unix::Signal,
}

impl ShutdownSignals {
    fn install() -> std::io::Result<Self> {
        use tokio::signal::unix::{signal, SignalKind};
        Ok(Self {
            interrupt: signal(SignalKind::interrupt())?,
            terminate: signal(SignalKind::terminate())?,
        })
    }

    async fn recv(&mut self) -> ShutdownSignal {
        tokio::select! {
            _ = self.interrupt.recv() => ShutdownSignal { name: "SIGINT", number: libc::SIGINT },
            _ = self.terminate.recv() => ShutdownSignal { name: "SIGTERM", number: libc::SIGTERM },
        }
    }
}

/// A handled SIGINT or SIGTERM.
#[derive(Clone, Copy)]
struct ShutdownSignal {
    name: &'static str,
    number: libc::c_int,
}

impl ShutdownSignal {
    /// End the process by this signal, as without the handler, so that the
    /// exit status does not depend on whether local storage is enabled.
    fn terminate(self) -> ! {
        // SAFETY: restoring the default action and raising a signal have no
        // preconditions. The default action of SIGINT and SIGTERM ends the process.
        unsafe {
            libc::signal(self.number, libc::SIG_DFL);
            libc::raise(self.number);
        }
        // Reached only if the signal is blocked.
        std::process::exit(128 + self.number)
    }
}

fn describe_join_error(e: tokio::task::JoinError) -> String {
    if e.is_panic() {
        format!("task panicked: {}", e)
    } else if e.is_cancelled() {
        format!("task was cancelled: {}", e)
    } else {
        format!("task join error: {}", e)
    }
}

fn classify_join(name: &'static str, result: Result<(), tokio::task::JoinError>) -> SupervisorExit {
    match result {
        Ok(()) => {
            // Actors are expected to run indefinitely; a normal return is treated as an unexpected exit.
            SupervisorExit {
                actor_name: name,
                exit_code: EXIT_FAILURE,
                message: "exited unexpectedly".to_string(),
            }
        }
        Err(e) => SupervisorExit {
            actor_name: name,
            exit_code: EXIT_FAILURE,
            message: describe_join_error(e),
        },
    }
}

fn classify_otel_join(
    name: &'static str,
    result: Result<Result<(), Box<dyn ExportError>>, tokio::task::JoinError>,
) -> SupervisorExit {
    match result {
        Ok(Ok(())) => {
            // OpenTelemetry is also a long-running actor; a normal return is treated as an unexpected exit.
            SupervisorExit {
                actor_name: name,
                exit_code: EXIT_FAILURE,
                message: "exited unexpectedly".to_string(),
            }
        }
        Ok(Err(e)) => SupervisorExit {
            actor_name: name,
            exit_code: EXIT_OTEL_EXPORT_RETRIES_EXHAUSTED,
            message: format!("export failed after retries: {:?}", e),
        },
        Err(e) => SupervisorExit {
            actor_name: name,
            exit_code: EXIT_FAILURE,
            message: describe_join_error(e),
        },
    }
}

fn parse_positive_capacity(value: &str) -> Result<usize, String> {
    let capacity = value
        .parse::<usize>()
        .map_err(|e| format!("invalid channel capacity '{value}': {e}"))?;
    if capacity == 0 {
        return Err("channel capacity must be at least 1".to_string());
    }
    Ok(capacity)
}

const MAX_BATCH_CHANNEL_CAPACITY: usize = 64;

fn clamp_batch_capacity(option: &str, capacity: usize) -> usize {
    if capacity > MAX_BATCH_CHANNEL_CAPACITY {
        warn!(
            "{option}={capacity} exceeds the effective maximum {MAX_BATCH_CHANNEL_CAPACITY}; clamping for bounded batch memory"
        );
        MAX_BATCH_CHANNEL_CAPACITY
    } else {
        capacity
    }
}

/// SONiC High Frequency Telemetry Counter Sync Daemon
///
/// This application processes high-frequency telemetry data from SONiC switches,
/// converting netlink messages and SWSS state database updates through IPFIX format to SAI statistics.
///
/// The application consists of six main actors:
/// - DataNetlinkActor: Receives raw netlink messages from the kernel and handles data socket
/// - ControlNetlinkActor: Monitors netlink family registration/unregistration and triggers reconnections
/// - SwssActor: Monitors SONiC orchestrator messages via state database for IPFIX templates
/// - IpfixActor: Processes IPFIX templates and data records to extract SAI stats  
/// - StatsReporterActor: Reports processed statistics to the console
/// - CounterDBActor: Writes processed statistics to the Counter Database in Redis
#[derive(Parser)]
#[command(author, version, about, long_about = None)]
#[cfg_attr(
    not(all(feature = "local-storage", target_pointer_width = "64")),
    command(after_help = "Local storage is not available in this build: it needs a 64-bit target and the local-storage feature.")
)]
struct Args {
    /// Enable the remote ClickHouse sink using this YAML configuration.
    #[cfg(feature = "clickhouse")]
    #[arg(long)]
    clickhouse_config: Option<std::path::PathBuf>,

    #[cfg(all(feature = "clickhouse", feature = "benchmark"))]
    #[command(flatten)]
    benchmark: actor::clickhouse_actor::benchmark::BenchmarkArgs,

    /// Enable stats reporting to console
    #[arg(short, long, default_value = "false")]
    enable_stats: bool,

    /// Stats reporting interval in seconds
    #[arg(short = 'i', long, default_value = "10")]
    stats_interval: u64,

    /// Show detailed statistics in reports
    #[arg(short = 'd', long, default_value = "true")]
    detailed_stats: bool,

    /// Maximum number of stats per report (0 for unlimited)
    #[arg(short = 'm', long, default_value = "20")]
    max_stats_per_report: u32,

    /// Enable counter database writing
    #[arg(short = 'c', long, default_value = "false")]
    enable_counter_db: bool,

    /// Counter database write frequency in seconds
    #[arg(short = 'f', long, default_value = "3")]
    counter_db_frequency: u64,

    /// Log level (trace, debug, info, warn, error)
    #[arg(
        short = 'l',
        long,
        default_value = "info",
        help = "Set the logging level"
    )]
    log_level: String,

    /// Log format (simple, full)
    #[arg(
        long,
        default_value = "full",
        help = "Set the log output format: 'simple' for level and message only, 'full' for timestamp, file, line, level, and message"
    )]
    log_format: String,

    /// Interval (seconds) between periodic comm stats log lines (channel queue stats)
    #[arg(
        long,
        default_value = "600",
        value_parser = clap::value_parser!(u64).range(1..),
        help = "Interval in seconds for logging comm stats (channel lengths). Use a shorter value (e.g. 60) when verifying HFT processing slowness. Minimum 1"
    )]
    comm_stats_interval: u64,

    /// Socket limits are requests, not the size actually granted by Linux.
    #[cfg_attr(
        feature = "clickhouse",
        arg(default_value_if(
            "clickhouse_config",
            clap::builder::ArgPredicate::IsPresent,
            "939524096"
        ))
    )]
    #[arg(
        long,
        default_value = "67108864",
        hide_default_value = true,
        help = "Netlink receive buffer request in bytes (0 = OS default). Defaults to 896 MiB with the ClickHouse sink, 64 MiB otherwise. Linux doubles the request. SO_RCVBUFFORCE needs CAP_NET_ADMIN; SO_RCVBUF fallback is capped by net.core.rmem_max."
    )]
    netlink_rcvbuf: usize,

    /// Deprecated compatibility option. Netlink reads are now driven by fd readiness.
    #[arg(
        long,
        value_parser = clap::value_parser!(u64).range(1..),
        help = "Deprecated and ignored; netlink reads are event-driven"
    )]
    socket_readiness_timeout_ms: Option<u64>,

    /// Count channel messages, not bytes or individual counters.
    #[cfg_attr(
        feature = "clickhouse",
        arg(default_value_if(
            "clickhouse_config",
            clap::builder::ArgPredicate::IsPresent,
            "65536"
        ))
    )]
    #[arg(
        long,
        default_value = "1024",
        hide_default_value = true,
        value_parser = parse_positive_capacity,
        help = "Netlink to IPFIX channel capacity in messages. Defaults to 65536 with the ClickHouse sink, 1024 otherwise."
    )]
    data_netlink_capacity: usize,

    /// Channel capacity for stats_reporter communication  
    #[arg(
        long,
        default_value = "32",
        value_parser = parse_positive_capacity,
        help = "Set the SAI stats batch channel capacity for stats_reporter; values above 64 are accepted and clamped to 64"
    )]
    stats_reporter_capacity: usize,

    /// Channel capacity for counter_db communication  
    #[arg(
        long,
        default_value = "32",
        value_parser = parse_positive_capacity,
        help = "Set the SAI stats batch channel capacity for counter_db; values above 64 are accepted and clamped to 64"
    )]
    counter_db_capacity: usize,

    /// Enable OpenTelemetry metrics export
    #[arg(short = 'o', long, default_value = "false")]
    enable_otel: bool,

    /// OpenTelemetry collector endpoint
    #[arg(
        long,
        default_value = "http://localhost:4317",
        help = "OpenTelemetry collector endpoint URL"
    )]
    otel_endpoint: String,

    /// Channel capacity for otel communication
    #[arg(
        long,
        default_value = "1024",
        value_parser = parse_positive_capacity,
        help = "Set the SAI stats batch channel capacity for otel; must be positive, with no upper clamp"
    )]
    otel_capacity: usize,

    /// Max counters to batch before exporting to OTLP
    #[arg(
        long,
        default_value = "10000",
        help = "Max counters to accumulate before forcing an OTLP export"
    )]
    otel_max_counters_per_export: usize,

    /// Flush timeout for OTLP export in milliseconds
    #[arg(
        long,
        default_value = "1000",
        help = "Flush timeout (ms) for OTLP export batch"
    )]
    otel_flush_timeout_ms: u64,

    #[cfg(all(feature = "local-storage", target_pointer_width = "64"))]
    #[command(flatten)]
    local_storage: LocalStorageArgs,
}

impl Args {
    fn normalize_capacities(&mut self) {
        self.stats_reporter_capacity =
            clamp_batch_capacity("--stats-reporter-capacity", self.stats_reporter_capacity);
        self.counter_db_capacity =
            clamp_batch_capacity("--counter-db-capacity", self.counter_db_capacity);
        #[cfg(all(feature = "local-storage", target_pointer_width = "64"))]
        {
            self.local_storage.local_storage_capacity = clamp_batch_capacity(
                "--local-storage-capacity",
                self.local_storage.local_storage_capacity,
            );
        }
    }
}

#[tokio::main]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    // Parse command line arguments
    let mut args = Args::parse();

    // Initialize logging based on command line arguments
    init_logging(&args.log_level, &args.log_format);
    args.normalize_capacities();

    if let Some(value) = args.socket_readiness_timeout_ms {
        warn!(
            "--socket-readiness-timeout-ms={} is deprecated and ignored; netlink reads are event-driven",
            value
        );
    }

    info!("Starting SONiC High Frequency Telemetry Counter Sync Daemon");
    info!("Stats reporting enabled: {}", args.enable_stats);
    if args.enable_stats {
        info!("Stats reporting interval: {} seconds", args.stats_interval);
        info!("Detailed stats: {}", args.detailed_stats);
        info!("Max stats per report: {}", args.max_stats_per_report);
    }
    info!("Counter DB writing enabled: {}", args.enable_counter_db);
    if args.enable_counter_db {
        info!(
            "Counter DB write frequency: {} seconds",
            args.counter_db_frequency
        );
    }
    info!("OpenTelemetry export enabled: {}", args.enable_otel);
    if args.enable_otel {
        info!("OpenTelemetry endpoint: {}", args.otel_endpoint);
        info!(
            "OpenTelemetry batching: max_counters_per_export={}, flush_timeout_ms={}",
            args.otel_max_counters_per_export, args.otel_flush_timeout_ms
        );
    }
    info!(
        "Comm stats log interval: {} seconds",
        args.comm_stats_interval
    );
    info!("Netlink data socket uses event-driven readiness notifications");
    info!(
        "Channel capacities - ipfix_records: {}, stats_reporter: {}, counter_db: {}, otel: {}",
        args.data_netlink_capacity,
        args.stats_reporter_capacity,
        args.counter_db_capacity,
        args.otel_capacity
    );

    set_comm_log_interval_secs(args.comm_stats_interval);

    // Create communication channels between actors with configurable capacities
    let (command_sender, command_receiver) = channel(10); // Keep small buffer for commands
    let (ipfix_record_sender, ipfix_record_receiver) = channel(args.data_netlink_capacity);
    let (ipfix_template_sender, ipfix_template_receiver) = channel(10); // Fixed capacity for templates
    let (stats_report_sender, stats_report_receiver) = channel(args.stats_reporter_capacity);
    let (counter_db_sender, counter_db_receiver) = channel(args.counter_db_capacity);
    let (otel_sender, otel_receiver) = channel(args.otel_capacity);
    let (otel_shutdown_sender, _otel_shutdown_receiver) = tokio::sync::oneshot::channel();

    set_comm_capacity(ChannelLabel::ControlNetlinkToDataNetlink, 10);
    set_comm_capacity(
        ChannelLabel::DataNetlinkToIpfixRecords,
        args.data_netlink_capacity,
    );
    set_comm_capacity(ChannelLabel::SwssToIpfixTemplates, 10);
    set_comm_capacity(
        ChannelLabel::IpfixToStatsReporter,
        args.stats_reporter_capacity,
    );
    set_comm_capacity(ChannelLabel::IpfixToCounterDb, args.counter_db_capacity);
    set_comm_capacity(ChannelLabel::IpfixToOtel, args.otel_capacity);

    let netlink = |rx, tx| {
        let (family, group) = get_genl_family_group();
        info!("Using netlink family: '{}', group: '{}'", family, group);
        (
            DataNetlinkActor::new(&family, &group, rx, args.netlink_rcvbuf),
            Some(ControlNetlinkActor::new(&family, &group, tx)),
        )
    };
    #[cfg(all(feature = "clickhouse", feature = "benchmark", not(test)))]
    let (mut data_netlink, control_netlink) = match args.benchmark.open(args.netlink_rcvbuf)? {
        // Keep command_sender alive, but skip nlctrl for the injected socket.
        Some(socket) => (
            DataNetlinkActor::new_benchmark(socket, command_receiver, 0x20),
            None,
        ),
        None => netlink(command_receiver, command_sender),
    };
    #[cfg(not(all(feature = "clickhouse", feature = "benchmark", not(test))))]
    let (mut data_netlink, control_netlink) = netlink(command_receiver, command_sender);
    data_netlink.add_recipient(ipfix_record_sender);

    let mut ipfix = IpfixActor::new(ipfix_template_receiver, ipfix_record_receiver);

    #[cfg(feature = "clickhouse")]
    let template_guard = args
        .clickhouse_config
        .as_ref()
        .map(|_| ipfix_template_sender.clone());

    // Initialize SwssActor to monitor SONiC orchestrator messages
    let swss = match SwssActor::new(ipfix_template_sender) {
        Ok(actor) => actor,
        Err(e) => {
            error!("Failed to initialize SwssActor: {}", e);
            return Err(e.into());
        }
    };

    // Configure stats reporter with settings from command line arguments
    let stats_reporter = if args.enable_stats {
        let reporter_config = StatsReporterConfig {
            interval: Duration::from_secs(args.stats_interval),
            detailed: args.detailed_stats,
            max_stats_per_report: if args.max_stats_per_report == 0 {
                None
            } else {
                Some(args.max_stats_per_report as usize)
            },
        };

        // Add stats reporter to ipfix recipients only when enabled
        ipfix.add_recipient(stats_report_sender.clone());
        Some(StatsReporterActor::new(
            stats_report_receiver,
            reporter_config,
            ConsoleWriter,
        ))
    } else {
        // Drop the receiver if stats reporting is disabled
        drop(stats_report_receiver);
        None
    };

    // Configure counter database writer with settings from command line arguments
    let counter_db = if args.enable_counter_db {
        let counter_db_config = CounterDBConfig {
            interval: Duration::from_secs(args.counter_db_frequency),
        };

        // Add counter DB to ipfix recipients only when enabled
        ipfix.add_recipient(counter_db_sender.clone());
        match CounterDBActor::new(counter_db_receiver, counter_db_config) {
            Ok(actor) => Some(actor),
            Err(e) => {
                error!("Failed to initialize CounterDBActor: {}", e);
                return Err(e.into());
            }
        }
    } else {
        // Drop the receiver if counter DB writing is disabled
        drop(counter_db_receiver);
        None
    };

    // Configure OpenTelemetry export with settings from command line arguments
    let otel_actor = if args.enable_otel {
        let otel_config = OtelActorConfig {
            collector_endpoint: args.otel_endpoint.clone(),
            max_counters_per_export: args.otel_max_counters_per_export,
            flush_timeout: std::time::Duration::from_millis(args.otel_flush_timeout_ms),
        };

        // Add OTEL to ipfix recipients only when enabled
        ipfix.add_recipient(otel_sender.clone());
        match OtelActor::new(otel_receiver, otel_config, otel_shutdown_sender).await {
            Ok(actor) => Some(actor),
            Err(e) => {
                error!("Failed to initialize OtelActor: {}", e);
                return Err(e.into());
            }
        }
    } else {
        // Drop the receiver if OTEL export is disabled
        drop(otel_receiver);
        drop(otel_shutdown_sender);
        None
    };

    // Setup failure disables only this optional sink. Keep the sole sender in
    // IPFIX so aborting that actor closes the queue and starts a graceful drain.
    #[cfg(all(feature = "local-storage", target_pointer_width = "64"))]
    let local_storage = args.local_storage.enable_local_storage.then(|| {
        let (storage, sender) = LocalStorage::new(
            args.local_storage.config(),
            args.local_storage.local_storage_capacity,
        );
        ipfix.add_recipient(sender);
        storage
    });

    // Handle SIGINT/SIGTERM only to drain configured sinks; otherwise keep the
    // default termination. Install after critical startup: synchronous
    // initialization (notably SwssActor's Redis connection) can block indefinitely.
    #[cfg(all(feature = "local-storage", target_pointer_width = "64"))]
    let drain_on_signal = local_storage.is_some();
    #[cfg(not(all(feature = "local-storage", target_pointer_width = "64")))]
    let drain_on_signal = false;
    #[cfg(feature = "clickhouse")]
    let mut clickhouse = if let Some(path) = &args.clickhouse_config {
        let (sender, done) = actor::clickhouse_actor::start(path)?;
        ipfix.add_recipient(sender);
        Some(done)
    } else {
        None
    };
    #[cfg(feature = "clickhouse")]
    let drain_on_signal = drain_on_signal || clickhouse.is_some();
    let mut signals = if drain_on_signal {
        Some(ShutdownSignals::install()?)
    } else {
        None
    };

    info!("Starting actor tasks...");

    // Spawn actor tasks
    let mut data_netlink_handle = spawn(async move {
        info!("Data netlink actor started");
        DataNetlinkActor::run(data_netlink).await;
        info!("Data netlink actor terminated");
    });

    let mut control_netlink_handle = spawn(async move {
        let Some(control_netlink) = control_netlink else {
            return std::future::pending().await;
        };
        info!("Control netlink actor started");
        ControlNetlinkActor::run(control_netlink).await;
        info!("Control netlink actor terminated");
    });

    let mut ipfix_handle = spawn(async move {
        info!("IPFIX actor started");
        IpfixActor::run(ipfix).await;
        info!("IPFIX actor terminated");
    });

    let mut swss_handle = spawn(async move {
        info!("SWSS actor started");
        SwssActor::run(swss).await;
        info!("SWSS actor terminated");
    });

    // Only spawn stats reporter if enabled
    let mut reporter_handle = if let Some(stats_reporter) = stats_reporter {
        Some(spawn(async move {
            info!("Stats reporter actor started");
            StatsReporterActor::run(stats_reporter).await;
            info!("Stats reporter actor terminated");
        }))
    } else {
        info!("Stats reporting disabled - not starting stats reporter actor");
        None
    };

    // Only spawn counter DB writer if enabled
    let mut counter_db_handle = if let Some(counter_db) = counter_db {
        Some(spawn(async move {
            info!("Counter DB actor started");
            CounterDBActor::run(counter_db).await;
            info!("Counter DB actor terminated");
        }))
    } else {
        info!("Counter DB writing disabled - not starting counter DB actor");
        None
    };

    // Only spawn OpenTelemetry actor if enabled
    let mut otel_handle = if let Some(otel_actor) = otel_actor {
        Some(spawn(async move {
            info!("OpenTelemetry actor started");
            let result = OtelActor::run(otel_actor).await;
            info!("OpenTelemetry actor terminated");
            result
        }))
    } else {
        info!("OpenTelemetry export disabled - not starting OpenTelemetry actor");
        None
    };

    // Started last: its setup must not delay critical startup or the signal
    // supervisor, even on a stalled mount.
    #[cfg(all(feature = "local-storage", target_pointer_width = "64"))]
    let local_storage = local_storage.map(LocalStorage::spawn);

    // All actors are treated as critical. If any actor exits, abort the rest and terminate.
    // Local storage is optional and stays outside this set.
    let mut shutdown = None;
    let first_exit = tokio::select! {
        exit = async {
            #[cfg(feature = "clickhouse")]
            if let Some(done) = &mut clickhouse {
                let message = match done.await {
                    Ok(Ok(_)) => "sink exited unexpectedly".to_owned(),
                    Ok(Err(e)) => e,
                    Err(e) => e.to_string(),
                };
                return SupervisorExit { actor_name: "ClickHouse", exit_code: EXIT_FAILURE, message };
            }
            std::future::pending::<SupervisorExit>().await
        } => exit,
        res = &mut data_netlink_handle => {
            classify_join("Data netlink", res)
        }
        res = &mut control_netlink_handle => {
            classify_join("Control netlink", res)
        }
        res = &mut ipfix_handle => {
            classify_join("IPFIX", res)
        }
        res = &mut swss_handle => {
            classify_join("SWSS", res)
        }
        res = async { reporter_handle.as_mut().unwrap().await }, if reporter_handle.is_some() => {
            classify_join("Stats reporter", res)
        }
        res = async { counter_db_handle.as_mut().unwrap().await }, if counter_db_handle.is_some() => {
            classify_join("Counter DB", res)
        }
        res = async { otel_handle.as_mut().unwrap().await }, if otel_handle.is_some() => {
            classify_otel_join("OpenTelemetry", res)
        }
        signal = async { signals.as_mut().unwrap().recv().await }, if signals.is_some() => {
            shutdown = Some(signal);
            SupervisorExit {
                actor_name: signal.name,
                exit_code: 128 + signal.number,
                message: "shutdown requested".to_string(),
            }
        }
    };

    if shutdown.is_some() {
        info!("{}: {}", first_exit.actor_name, first_exit.message);
    } else {
        error!(
            "Critical actor '{}' triggered daemon shutdown: {}",
            first_exit.actor_name, first_exit.message
        );
    }

    data_netlink_handle.abort();
    control_netlink_handle.abort();
    swss_handle.abort();

    #[cfg(feature = "clickhouse")]
    let drain_deadline = tokio::time::Instant::now() + Duration::from_secs(8);

    #[cfg(feature = "clickhouse")]
    if shutdown.is_some() && clickhouse.is_some() {
        // Quiesce ingress, then let IPFIX consume records already admitted to
        // its queue. Hold its template channel open so EOF there cannot race it.
        if tokio::time::timeout(Duration::from_secs(3), &mut ipfix_handle)
            .await
            .is_err()
        {
            warn!("ClickHouse shutdown: timed out draining the IPFIX input queue");
        }
    }
    ipfix_handle.abort();
    #[cfg(feature = "clickhouse")]
    drop(template_guard);

    if let Some(handle) = reporter_handle.as_mut() {
        handle.abort();
    }
    if let Some(handle) = counter_db_handle.as_mut() {
        handle.abort();
    }
    if let Some(handle) = otel_handle.as_mut() {
        handle.abort();
    }

    // IPFIX held the only storage sender, so its abort lets storage drain.
    #[cfg(all(feature = "local-storage", target_pointer_width = "64"))]
    if let Some(local_storage) = local_storage {
        #[cfg(feature = "clickhouse")]
        let timeout = LOCAL_STORAGE_DRAIN_TIMEOUT
            .min(drain_deadline.saturating_duration_since(tokio::time::Instant::now()));
        #[cfg(not(feature = "clickhouse"))]
        let timeout = LOCAL_STORAGE_DRAIN_TIMEOUT;
        local_storage.shutdown(timeout).await;
    }

    #[cfg(feature = "clickhouse")]
    if first_exit.actor_name != "ClickHouse" {
        if let Some(done) = clickhouse {
            match tokio::time::timeout_at(drain_deadline, done).await {
                Ok(Ok(Ok(_))) => (),
                other => error!("ClickHouse shutdown: incomplete drain: {other:?}"),
            }
        }
    }

    // A signal that arrives after another exit is handled without effect: the
    // exit status stays that of the first exit.
    if let Some(signal) = shutdown {
        signal.terminate();
    }
    // Do not let a blocked filesystem operation hold Tokio runtime teardown open.
    std::process::exit(first_exit.exit_code);
}

#[cfg(test)]
mod tests {
    use super::*;

    fn parse(args: &[&str]) -> Result<Args, clap::Error> {
        Args::try_parse_from(args)
    }

    #[test]
    fn test_defaults() {
        let mut args = parse(&["countersyncd"]).unwrap();
        assert_eq!(args.otel_capacity, 1024);
        args.normalize_capacities();
        assert_eq!(args.socket_readiness_timeout_ms, None);
        assert_eq!(args.netlink_rcvbuf, 67108864);
        assert_eq!(args.comm_stats_interval, 600);
        assert_eq!(args.stats_interval, 10);
        assert_eq!(args.stats_reporter_capacity, 32);
        assert_eq!(args.counter_db_capacity, 32);
        assert_eq!(args.data_netlink_capacity, 1024);
        assert_eq!(args.otel_capacity, 1024);
        assert!(!args.enable_stats);
        assert!(!args.enable_counter_db);
        assert!(!args.enable_otel);
        #[cfg(all(feature = "local-storage", target_pointer_width = "64"))]
        assert!(!args.local_storage.enable_local_storage);
    }

    #[cfg(all(feature = "local-storage", target_pointer_width = "64"))]
    mod local_storage_tests {
        use super::*;
        use std::path::PathBuf;

        #[test]
        fn local_storage_is_opt_in() {
            for enabled in [false, true] {
                let argv = if enabled {
                    vec!["countersyncd", "--enable-local-storage"]
                } else {
                    vec!["countersyncd"]
                };
                let args = parse(&argv).unwrap().local_storage;
                assert_eq!(args.enable_local_storage, enabled);
                assert_eq!(args.local_storage_root, PathBuf::from("/tmp/hft"));
                assert_eq!(args.local_storage_max_bytes, 128 * 1024 * 1024);
                assert_eq!(args.local_storage_file_bytes, 100_000_000);
                assert_eq!(args.local_storage_file_seconds, 1800);
                assert_eq!(args.local_storage_capacity, 32);
                assert_eq!(args.local_storage_threads, 1);
                assert_eq!(args.config().threads, 1);
            }
        }

        #[test]
        fn local_storage_threads_are_bounded() {
            for (threads, valid) in [("0", false), ("1", true), ("8", true), ("9", false)] {
                let result = parse(&["countersyncd", "--local-storage-threads", threads]);
                assert_eq!(result.is_ok(), valid, "threads={threads}");
            }
        }

        #[test]
        fn local_storage_capacity_is_positive_and_clamped() {
            assert!(parse(&["countersyncd", "--local-storage-capacity", "0"]).is_err());
            for (capacity, expected) in [("1", 1), ("64", 64), ("65", 64), ("1024", 64)] {
                let mut args =
                    parse(&["countersyncd", "--local-storage-capacity", capacity]).unwrap();
                args.normalize_capacities();
                assert_eq!(args.local_storage.local_storage_capacity, expected);
            }
        }

        #[test]
        fn local_storage_explicit_options() {
            let args = parse(&[
                "countersyncd",
                "--enable-local-storage",
                "--local-storage-root",
                "/mnt/dut capture",
                "--local-storage-max-bytes",
                "2400000000",
                "--local-storage-file-bytes",
                "2000000",
                "--local-storage-file-seconds",
                "60",
                "--local-storage-threads",
                "3",
            ])
            .unwrap()
            .local_storage;
            assert!(args.enable_local_storage);
            assert_eq!(args.local_storage_root, PathBuf::from("/mnt/dut capture"));
            assert_eq!(args.local_storage_max_bytes, 2_400_000_000);
            assert_eq!(args.local_storage_file_bytes, 2_000_000);
            assert_eq!(args.local_storage_file_seconds, 60);
            assert_eq!(args.local_storage_threads, 3);
            assert_eq!(args.config().threads, 3);
        }

        #[test]
        fn local_storage_parsing_does_not_create_root() {
            let parent = tempfile::tempdir().unwrap();
            let root = parent.path().join("capture");
            for enabled in [false, true] {
                let mut argv = vec![
                    "countersyncd",
                    "--local-storage-root",
                    root.to_str().unwrap(),
                ];
                if enabled {
                    argv.push("--enable-local-storage");
                }
                assert_eq!(
                    parse(&argv).unwrap().local_storage.enable_local_storage,
                    enabled
                );
                assert!(!root.exists());
            }
        }

        #[test]
        fn local_storage_quota_bounds() {
            for (quota, valid) in [
                ("0", false),
                ("33554431", false),
                ("33554432", true),
                ("18446744073709551615", true),
            ] {
                assert_eq!(
                    parse(&[
                        "countersyncd",
                        "--enable-local-storage",
                        "--local-storage-max-bytes",
                        quota,
                    ])
                    .is_ok(),
                    valid,
                    "quota={quota}"
                );
            }
        }

        #[test]
        fn local_storage_rotation_bounds() {
            for option in ["--local-storage-file-bytes", "--local-storage-file-seconds"] {
                for (value, valid) in [
                    ("0", false),
                    ("-1", false),
                    ("invalid", false),
                    ("1", true),
                    ("18446744073709551615", true),
                    ("18446744073709551616", false),
                ] {
                    let result = parse(&["countersyncd", option, value]);
                    assert_eq!(result.is_ok(), valid, "{option}={value}");
                    if let Ok(args) = result {
                        assert!(!args.local_storage.enable_local_storage);
                    }
                }
            }
        }
    }

    #[cfg(not(all(feature = "local-storage", target_pointer_width = "64")))]
    #[test]
    fn local_storage_is_unavailable_in_this_build() {
        use clap::CommandFactory;

        let short_help = Args::command().render_help().to_string();
        let long_help = Args::command().render_long_help().to_string();
        for help in [&short_help, &long_help] {
            assert!(help.contains("Local storage is not available in this build"));
            assert!(!help.contains("--enable-local-storage"));
            assert!(!help.contains("--local-storage-"));
        }
        for option in [
            "--enable-local-storage",
            "--local-storage-root",
            "--local-storage-max-bytes",
            "--local-storage-file-bytes",
            "--local-storage-file-seconds",
            "--local-storage-capacity",
            "--local-storage-threads",
        ] {
            assert_eq!(
                parse(&["countersyncd", option]).err().unwrap().kind(),
                clap::error::ErrorKind::UnknownArgument,
                "{option}"
            );
        }
    }

    #[test]
    fn test_socket_readiness_timeout_zero_rejected() {
        assert!(parse(&["countersyncd", "--socket-readiness-timeout-ms", "0"]).is_err());
    }

    #[test]
    fn test_deprecated_socket_readiness_timeout_is_accepted() {
        let args = parse(&["countersyncd", "--socket-readiness-timeout-ms", "10"]).unwrap();
        assert_eq!(args.socket_readiness_timeout_ms, Some(10));
    }

    #[test]
    fn test_netlink_rcvbuf_zero_accepted() {
        let args = parse(&["countersyncd", "--netlink-rcvbuf", "0"]).unwrap();
        assert_eq!(args.netlink_rcvbuf, 0);
    }

    #[cfg(feature = "clickhouse")]
    #[test]
    fn clickhouse_ingress_defaults_allow_explicit_limits_and_os_buffer() {
        let mut args = parse(&["countersyncd", "--clickhouse-config", "sink.yaml"]).unwrap();
        args.normalize_capacities();
        assert_eq!(args.netlink_rcvbuf, 896 * 1024 * 1024);
        assert_eq!(args.data_netlink_capacity, 65_536);

        let args = parse(&[
            "countersyncd",
            "--netlink-rcvbuf",
            "0",
            "--clickhouse-config",
            "sink.yaml",
            "--data-netlink-capacity",
            "512",
        ])
        .unwrap();
        assert_eq!(args.netlink_rcvbuf, 0);
        assert_eq!(args.data_netlink_capacity, 512);
    }

    #[cfg(all(feature = "clickhouse", feature = "benchmark"))]
    #[test]
    fn usersock_requires_a_non_kernel_peer_and_private_redis() {
        assert!(parse(&["countersyncd", "--benchmark-usersock", "42"]).is_err());
        assert!(parse(&[
            "countersyncd",
            "--benchmark-usersock",
            "0",
            "--benchmark-redis-socket",
            "private.sock"
        ])
        .is_err());
        assert!(parse(&["countersyncd", "--benchmark-redis-socket", "private.sock"]).is_err());
        assert!(parse(&[
            "countersyncd",
            "--benchmark-usersock",
            "42",
            "--benchmark-redis-socket",
            "private.sock"
        ])
        .is_ok());
    }

    #[test]
    fn test_comm_stats_interval_custom() {
        let args = parse(&["countersyncd", "--comm-stats-interval", "60"]).unwrap();
        assert_eq!(args.comm_stats_interval, 60);
    }

    #[test]
    fn test_batch_channel_capacity_legacy_values_are_accepted() {
        for option in [
            "--stats-reporter-capacity",
            "--counter-db-capacity",
            "--otel-capacity",
        ] {
            assert!(parse(&["countersyncd", option, "0"]).is_err());
            assert!(parse(&["countersyncd", option, "65"]).is_ok());
            assert!(parse(&["countersyncd", option, "1024"]).is_ok());
            assert!(parse(&["countersyncd", option, "64"]).is_ok());
        }
        assert!(parse(&["countersyncd", "--data-netlink-capacity", "0"]).is_err());
    }

    #[test]
    fn test_batch_channel_capacity_is_clamped() {
        assert_eq!(clamp_batch_capacity("--test", 1), 1);
        assert_eq!(clamp_batch_capacity("--test", 64), 64);
        assert_eq!(clamp_batch_capacity("--test", 65), 64);
        assert_eq!(clamp_batch_capacity("--test", 1024), 64);
    }

    #[test]
    fn test_otel_capacity_is_not_clamped() {
        for capacity in ["1", "64", "65", "1024", "2048"] {
            let mut args = parse(&[
                "countersyncd",
                "--otel-capacity",
                capacity,
                "--stats-reporter-capacity",
                "1024",
                "--counter-db-capacity",
                "1024",
            ])
            .unwrap();
            let expected = capacity.parse::<usize>().unwrap();
            assert_eq!(args.otel_capacity, expected);
            args.normalize_capacities();
            assert_eq!(args.otel_capacity, expected);
            let (sender, _receiver) = channel::<()>(args.otel_capacity);
            assert_eq!(sender.max_capacity(), expected);
            assert_eq!(args.stats_reporter_capacity, 64);
            assert_eq!(args.counter_db_capacity, 64);
        }
    }

    #[test]
    fn test_otel_capacity_zero_rejected() {
        assert!(parse(&["countersyncd", "--otel-capacity", "0"]).is_err());
    }

    #[test]
    fn test_unknown_flag_rejected() {
        assert!(parse(&["countersyncd", "--unknown-flag"]).is_err());
    }
}
