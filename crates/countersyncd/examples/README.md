# psample Netlink State Test

`psample_netlink_state_test` is a privileged local end-to-end stress test for the
`ControlNetlinkActor` and `DataNetlinkActor` Generic Netlink state machine.

It repeatedly unloads and reloads the host's `psample` and `act_sample` modules,
creates a veth and `tc action sample` path, and verifies that countersyncd receives
a fresh kernel-generated payload after every reload.

Before the reload stress phase, it also verifies both startup orderings without
injecting a reconnect command from the test: `psample` registered before the actors
start, and the actors started while `psample` is absent followed by its first
registration. Both scenarios must receive their own fresh marker payload. The second
scenario keeps Tokio time paused, so the one-second reconciliation timer cannot make
it pass instead of the `NEWFAMILY` notification path.

## Requirements

- An exclusive disposable Linux host or VM. Do not run it on a shared kernel.
- glibc 2.33 or newer in both build and runtime environments. The example links
  the `mallinfo2` symbol; this is a binary symbol requirement, not just a preferred
  measurement backend.
- Root privileges.
- `CONFIG_PSAMPLE=m` and `CONFIG_NET_ACT_SAMPLE=m`.
- `iproute2` (`ip` and `tc`) and `kmod` (`modprobe`, `modinfo`, and `rmmod`).
- `psample` and `act_sample` initially unloaded. The test refuses to disrupt
  pre-existing users.

## Run

```bash
sudo env \
  "HOME=$HOME" \
  "PATH=$PATH:/usr/sbin:/sbin" \
  CARGO_TARGET_DIR=/tmp/countersyncd-psample-target \
  "$(command -v cargo)" run \
  -p countersyncd \
  --example psample_netlink_state_test \
  --release
```

After the two startup scenarios, the default stress phase performs 137 real module
reloads: one warm-up cycle for each outage duration plus 128 measured cycles rotating
through `100ms`, `1s`, `10s`, `30s`, `1h`, `1d`, `1w`, `1mo`, and `1y`. Durations use
Tokio virtual time; module and packet operations remain real.

Wall-clock runtime is host-dependent because module, link, and packet operations
remain synchronous and real. Successful runs report `elapsed_wall`; measure a full
run on the target host rather than inferring runtime from the virtual outages. The
latest Linux 6.8 validation completed both startup scenarios and the 137-reload
stress phase in 24.62 seconds, excluding the release build and package installation.

For local debugging only, a shorter run can bypass the minimum of 101 measured
reloads:

```bash
sudo env \
  "HOME=$HOME" \
  "PATH=$PATH:/usr/sbin:/sbin" \
  CARGO_TARGET_DIR=/tmp/countersyncd-psample-target \
  PSAMPLE_TEST_SMOKE=1 \
  PSAMPLE_TEST_RELOADS=1 \
  "$(command -v cargo)" run \
  -p countersyncd \
  --example psample_netlink_state_test \
  --release
```

Normal `cargo test` does not execute this test. `cargo check --all-targets` still
compiles it so source regressions are caught in CI.

## Coverage Boundaries

The current-thread Tokio virtual-time harness serializes synchronous host operations
with actor execution. It therefore does not cover teardown races possible in the
production multi-threaded runtime.

FD snapshots prove endpoint cardinality and detect unbounded FD growth at observed
checkpoints. They do not prove socket identity stability or absence of churn. Data
sockets intentionally change on each reload, and family/group helper resolution
creates expected socket churn, so raw socket inode identities are not tracked.

## Cleanup After an Abnormal Exit

Use these steps only on the exclusive disposable host or VM dedicated to this test.
The veth names are `pst<hex-pid>` and `psr<hex-pid>`: `pst` is the transmit endpoint,
`psr` is the receive endpoint, and the suffix is the test process PID rendered in
lowercase hexadecimal. Inspect `ip -brief link show` if the old PID is unknown.

Delete either stale veth endpoint first; deleting one removes the pair. Then unload
`act_sample` before its `psample` dependency. For example, for a known decimal PID:

```bash
old_pid=12345
sudo ip link delete "pst$(printf '%x' "$old_pid")"
sudo rmmod act_sample
sudo rmmod psample
```

If only the `psr` name remains visible, use that endpoint in the `ip link delete`
command instead. The test may also have introduced `cls_matchall`, `sch_ingress`,
and `veth`; after removing the pair and sampling modules, unload those helpers in
that order only if this disposable host had none of them loaded before the test.

## ClickHouse sink

Build `cargo build --release -p countersyncd --features clickhouse` (Cargo;
the current shared Bazel dependency target does not enable this feature). Create
the table in [clickhouse.sql](clickhouse.sql) and give the daemon an INSERT
account. Enable the sink with `--clickhouse-config /path/to/clickhouse.yaml`:

```yaml
endpoint: https://clickhouse.example.net:8443
database: telemetry
table: hft_blocks
source: switch-01
user: telemetry_writer
password_file: /run/secrets/clickhouse-password
# ca_file: /etc/ssl/private/lab-ca.pem  # optional, in addition to system roots
# tcp_send_buffer_bytes: 134217728  # fixed effective send buffer per ClickHouse socket; omitted = autotune
cpus: [1, 3]             # nonempty list of distinct logical CPUs allowed to this process
batch_bytes: 33554432    # 1–512 MiB INSERT target, plus at most one record
flush_ms: 100            # oldest nonempty batch; backpressure/IO can add latency
in_flight: 4            # 1–16 concurrent synchronous INSERT requests
capacity: 64            # 1–64 upstream SAI batches; backpressures IPFIX
report_seconds: 60
transport_error_policy: drop_and_reconnect  # WAN monitoring; omitted = stop (strict)
connect_timeout_seconds: 5
request_timeout_seconds: 45  # entire INSERT, including upload and response
```

All data-path batching and HTTPS tasks, including the sink runtime's helper
threads, inherit the selected Linux affinity mask. The sink starts one runtime
worker per listed CPU; batching still runs on one thread. For example, use
`cpus: [1, 3, 5, 7]` for a four-CPU budget. HTTP concurrency is controlled
separately by `in_flight`. Other daemon actors use their normal runtime.
A scoped route can use `connect_addr`, e.g.
`"[fe80::1234%7]:8443"` (numeric *local* interface index), while retaining
the endpoint DNS name for certificate verification. The sink sends Native blocks
over HTTPS with uncompressed request bodies, `async_insert=0` and
`wait_end_of_query=1`. The example table requests fsync on INSERT; replication
and retention are deployment choices. This high-rate profile keys partitions by
the UTC minute of each block's first observation and caps automatic merges at
512 MiB, to limit both rewrites and the number of large parts in an open partition.
Inactive parts retain the server's cleanup defaults. Choose a retention period
and expire old partitions according to the deployment's disk budget; the example
does not automatically delete telemetry. Lower-rate workloads can use coarser partitions.

`tcp_send_buffer_bytes` is optional (4 KiB–256 MiB). It applies only to the
sink's outbound TCP connections, including connections created after reconnect.
It does not change `tcp_wmem`, the host/ASIC network namespace, the Netlink
receive buffer, or other processes' sockets. The value is the **effective**
Linux `SO_SNDBUF` in bytes (`ss -m`: `tb`): Linux doubles the argument to
`setsockopt`, so the actor requests half the configured size and reads back
the result. This fixes the size instead of using TCP send-buffer autotuning;
it is a per-connection limit, not an immediate allocation or a per-daemon cap.
For example, 16 active uploads with a 128 MiB effective buffer each have a
combined 2 GiB of **active socket send-buffer limits**. Budget kernel TCP
memory separately from daemon RSS, the application batches and ingress queues.
A pool may also hold idle or closing sockets: 2 GiB is not a hard bound on the
whole process or container. Where cgroup v2 accounts socket memory, include it
in the container's memory budget (`memory.stat` reports `sock`).
When `SO_SNDBUF` is clamped by `net.core.wmem_max`, the actor tries
`SO_SNDBUFFORCE` on that same socket. This needs effective `CAP_NET_ADMIN`
in the daemon; the setting is checked when a TCP connection is established.
An unmet explicit size fails with a configuration error; it is not silently
accepted or retried as a WAN outage. Omit the option for the kernel default.
The peer must still advertise a sufficient receive window for a high-RTT path;
this option cannot increase the remote receive buffer.

One INSERT contains one or more **blocks** per nonempty layout in that flush;
large matrices roll over at 64 MiB plus at most one whole record. The product
of `batch_bytes` and `in_flight` is limited to 4 GiB; this bounds payload targets,
not process RSS (there is also a batch under construction, vector allocation
slack, upstream queues, TLS buffers and the kernel socket buffer). Blocks
carry the source, a fresh run ID, a block number, ordered object names/type and
stat IDs, all original UInt64 timestamps, and a time-major UInt64 value matrix.
The example table converts that matrix into the first observation's absolute
values and subsequent element-wise UInt64 differences on **the server** using
`arrayTranspose` (tested with ClickHouse 26.8). For T timestamps, series c starts
at `base_values[c]` and uses its contiguous T-1 deltas, with wrapping addition.
There is no assumption of uniform timestamps,
no interpolation, and no removal of duplicates or resets. A flush groups
records by layout, not global arrival order; concurrent INSERTs may complete
out of order. An expanded metadata layout larger than 16 MiB is rejected.

For example, to decode the first field of one block (ClickHouse arrays are
1-based):

```sql
WITH 1 AS c, length(timestamps_ns) - 1 AS n,
     arraySlice(deltas, (c - 1) * n + 1, n) AS differences,
     arrayMap(x -> base_values[c] + x,
              arrayCumSum(arrayConcat([toUInt64(0)], differences))) AS raw
SELECT block_no, object_names[c], type_ids[c], stat_ids[c], timestamps_ns, raw
FROM hft_blocks WHERE length(object_names) >= c LIMIT 1;
```

The queue and requests are bounded. A slow but connected sink backpressures
its shared upstream IPFIX actor; upstream socket loss is still possible.
ACK counters advance only after an empty HTTP 200 response. No failed INSERT
is replayed: its commit state can be ambiguous.

`transport_error_policy: stop` (the default) retains fail-stop behavior.
Use `drop_and_reconnect` when a WAN outage may lose observations but must not
stop countersyncd. On a connection, timeout, or response transport error, or
HTTP 408/502/503/504, the actor discards its unsent batch and drains new input
without exporting. Already-issued requests can still finish and earn an ACK.
After those requests retire, and after randomized exponential backoff (initially
0.5–1 s, capped at 15–30 s), the next incoming record is sent once as a probe
through a fresh TLS connection pool. A valid INSERT ACK resumes normal concurrent
writes with the same run ID and increasing block numbers. No observations means
no probe traffic. A long RTT alone does not open the circuit: size the request
timeout for the entire batch upload, fsync and response. Invalid local settings,
payload/schema errors and explicit permanent HTTP errors still fail the daemon.

Periodic and final logs distinguish `discarded_points` (never submitted),
`unconfirmed_points` (submitted once, outcome unknown), normal confirmed
`points`, `reconnects` and `link=online|backoff|probing`. These are actor-side
totals; kernel receive drops are separate. A missing ACK can leave a stored
block, and a failed request can leave gaps in block numbers. On shutdown while
offline, outstanding attempts may be abandoned as unconfirmed. There is no WAL.
Idle pooled connections expire after 15 seconds (use a longer server keep-alive).
On SIGTERM, ingress stops and admitted data has a bounded drain window;
data still in the kernel or blocked past that window is not guaranteed delivery.

For transport testing only, also build with `benchmark`. `--benchmark-udp`
accepts complete Generic Netlink datagrams (family `0x20`) on **loopback** in
place of the netlink data socket. `--benchmark-redis-socket` and
`--benchmark-db-config` allow the normal SWSS template actor to use an isolated
STATE_DB. [The UDP source and template publisher](../benches/clickhouse/) generate
14,000 UInt64 counters with an observation time every 100 µs. A wall-clock
rate other than 10,000 ticks/s accelerates or slows replay, not the timestamp
period. The generator's per-datagram manifest is outside the sender's actor.
