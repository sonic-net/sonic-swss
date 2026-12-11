# UDP → countersyncd → ClickHouse fixture

Build the real daemon with `cargo build --locked --release -p countersyncd
--features clickhouse,benchmark`. Use the [sink configuration and table](../../examples/README.md#clickhouse-sink)
and a private Redis STATE_DB with keyspace notifications enabled. The private
SONiC database config must map `STATE_DB` to DB 6, separator `|`, on that socket.

1. Start `countersyncd --benchmark-udp 127.0.0.1:49100 --benchmark-redis-socket
   /path/to/redis.sock --benchmark-db-config /path/to/database_config.json
   --clickhouse-config /path/to/sink.yaml`.
2. Publish the actual HFT wire templates with `python3 templates.py /path/to/redis.sock 2`.
   Wait for `Benchmark IPFIX installed templates=2` before sending data.
3. From this directory on Linux, build the generator with
   `g++ -O3 -march=native -std=c++17 udp_source.cpp -o udp_source`.
   Run `./udp_source 49100 2 6000000 10000 /private/path/checksums.bin` for a
   ten-minute offer. Use a new manifest path each time. Pin the generator on a
   different CPU from the actor and measure its achieved rate separately.

250 synthetic objects × 56 numeric SAI stats = 14,000 counters. At each tick
the source sends all templates, each in a separate UDP datagram containing
the Netlink header, Generic Netlink header and a valid IPFIX data message.
Each value is a distinct sample of a deterministic, monotonically increasing
64-bit counter above 2⁶³. Two templates is the wide-record throughput case
(7,000 fields each); increasing template count raises packet rate. Each
manifest entry is two LE UInt64 sums, modulo 2⁶⁴, of the wire values and
the values weighted by their one-based field positions. Entry order is tick,
then template. A successful UDP send is not a delivery acknowledgment.

For loss accounting compare source datagrams with the socket's receive drops,
decoded records, confirmed blocks, and stored `(layout, timestamp)` coverage.
Wait for accepted data to drain before termination; measure through the last
successful database acknowledgment. Count decoded field values, **not** bytes
divided by eight, as logical points. One physical ClickHouse row is a block of
records from a single layout; one HTTP INSERT can carry multiple such blocks.
