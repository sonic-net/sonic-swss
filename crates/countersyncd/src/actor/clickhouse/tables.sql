-- Tables for the ClickHouse export of countersyncd, and views to query them. Tested with ClickHouse 26.8.
--
--     clickhouse-client --query "CREATE DATABASE hft"
--     clickhouse-client --database hft --queries-file tables.sql
--
-- countersyncd writes to `layouts` and `samples`. A layout is the list of the counters in a template. Only these are
-- sampled at the same time, so every block of samples belongs to one layout and has its own sampling times.
--
-- `samples` stores nothing itself. It passes each block on to `times`, which keeps the sampling times once, and to
-- `curves`, which keeps a row for each counter. Values of the same counter are next to each other there. That takes a
-- third of the space of rows by time, and a query only reads the counters that it asks for.
--
-- The server deletes counters 10 days after it received them. Change the TTL of `times` and `curves` to keep them
-- longer or shorter.

CREATE TABLE layouts
(
    source String,
    run_id String,
    layout_id UInt64,
    fields Array(Tuple(object_name String, type_name String, stat_name String, type_id UInt32, stat_id UInt32))
)
ENGINE = MergeTree
ORDER BY (source, run_id, layout_id);

CREATE TABLE times
(
    source String,
    run_id String,
    layout_id UInt64,
    block_no UInt64 CODEC(Delta(8), ZSTD(1)),
    first_ns UInt64 CODEC(Delta(8), ZSTD(1)),
    last_ns UInt64 CODEC(Delta(8), ZSTD(1)),
    timestamps_ns Array(UInt64) CODEC(Delta(8), ZSTD(1)),
    received DateTime DEFAULT now()
)
ENGINE = MergeTree
-- Lets a query skip the parts that end before its range.
PARTITION BY toStartOfHour(toDateTime(intDiv(last_ns, 1000000000), 'UTC'))
ORDER BY (source, run_id, layout_id, first_ns)
TTL received + INTERVAL 10 DAY
SETTINGS ttl_only_drop_parts = 1, merge_with_ttl_timeout = 600, min_bytes_for_wide_part = 536870912,
    index_granularity_bytes = 1048576, use_primary_key_cache = 1, auto_statistics_types = '';

CREATE TABLE curves
(
    source String,
    run_id String,
    layout_id UInt64,
    field_position UInt32,
    block_no UInt64 CODEC(Delta(8), ZSTD(1)),
    first_ns UInt64 CODEC(Delta(8), ZSTD(1)),
    last_ns UInt64 CODEC(Delta(8), ZSTD(1)),
    -- A summary of the values for `overview`. It takes 3% of the space.
    first_value UInt64 CODEC(Delta(8), ZSTD(1)),
    last_value UInt64 CODEC(Delta(8), ZSTD(1)),
    largest_increase Int64 CODEC(ZSTD(1)),
    highest_value UInt64 CODEC(Delta(8), ZSTD(1)),
    values Array(UInt64) CODEC(Delta(8), ZSTD(1)),
    received DateTime DEFAULT now()
)
ENGINE = MergeTree
PARTITION BY toStartOfHour(toDateTime(intDiv(first_ns, 1000000000), 'UTC'))
ORDER BY (source, run_id, layout_id, field_position, first_ns)
TTL received + INTERVAL 10 DAY
SETTINGS
    -- Delete whole parts, and look for them every 10 minutes.
    ttl_only_drop_parts = 1, merge_with_ttl_timeout = 600,
    -- Merge more parts at once and none beyond 4 GiB, to write every value less often. Small parts are one file each.
    merge_selector_base = 12, max_bytes_to_merge_at_max_space_in_pool = 4294967296, min_bytes_for_wide_part = 536870912,
    -- Read 1 MB instead of 10 MB per counter for a short range. The cache limits the memory of the larger index.
    index_granularity_bytes = 1048576, use_primary_key_cache = 1,
    -- Otherwise a query with a JOIN first reads the statistics of all parts.
    auto_statistics_types = '';
-- As usual for ClickHouse, there is no fsync: a power failure of the server can lose the last seconds. Set
-- fsync_after_insert = 1 and fsync_part_directory = 1 for both tables to prevent that. INSERTs are then only fast on
-- disks with a protected write cache.

CREATE TABLE samples
(
    source String,
    run_id String,
    block_no UInt64,
    layout_id UInt64,
    timestamps_ns Array(UInt64),
    origins Array(UInt64) EPHEMERAL,
    offsets32 Array(Array(UInt32)) EPHEMERAL,
    counters Array(Array(UInt64)) DEFAULT arrayMap(row -> arrayMap((o, d) -> o + d, origins, row), offsets32)
)
ENGINE = Null;

-- The two views have the rights of the user who creates them. countersyncd only needs INSERT on `layouts` and `samples`.
CREATE MATERIALIZED VIEW samples_to_times TO times
DEFINER = CURRENT_USER SQL SECURITY DEFINER AS
SELECT source, run_id, layout_id, block_no, timestamps_ns[1] AS first_ns, timestamps_ns[-1] AS last_ns, timestamps_ns
FROM samples;

CREATE MATERIALIZED VIEW samples_to_curves TO curves
DEFINER = CURRENT_USER SQL SECURITY DEFINER AS
SELECT
    source, run_id, layout_id, position AS field_position, block_no,
    timestamps_ns[1] AS first_ns, timestamps_ns[-1] AS last_ns,
    curve[1] AS first_value, curve[-1] AS last_value,
    arrayMax(arrayDifference(curve)) AS largest_increase, arrayMax(curve) AS highest_value,
    curve AS values
FROM samples
ARRAY JOIN arrayTranspose(counters) AS curve, arrayEnumerate(counters[1]) AS position;

-- Every sample of some counters in a range of time. They may belong to different layouts:
--
--     SELECT * FROM series(src = 'switch', objects = ['Ethernet0', 'Ethernet8'],
--         stats = ['SAI_PORT_STAT_IF_IN_OCTETS'], from_ns = 1798070400000000000, to_ns = 1798070401000000000)
CREATE VIEW series AS
WITH
    wanted AS
    (
        SELECT source, run_id, layout_id, toUInt32(position) AS field_position,
            field.object_name AS object_name, field.stat_name AS stat_name
        FROM layouts
        ARRAY JOIN fields AS field, arrayEnumerate(fields) AS position
        WHERE source = {src:String} AND field.object_name IN {objects:Array(String)}
            AND field.stat_name IN {stats:Array(String)}
    ),
    blocks AS
    (
        SELECT source, run_id, layout_id, block_no, first_ns, timestamps_ns
        FROM times
        WHERE (source, run_id, layout_id) IN (SELECT source, run_id, layout_id FROM wanted)
            AND first_ns <= {to_ns:UInt64} AND last_ns >= {from_ns:UInt64}
    )
SELECT object_name, stat_name, timestamp_ns, value
FROM
(
    SELECT source, run_id, layout_id, field_position, block_no, values
    FROM curves
    WHERE (source, run_id, layout_id, field_position)
            IN (SELECT source, run_id, layout_id, field_position FROM wanted)
        -- The first of these blocks may start before the range. Without this limit, ClickHouse would read all older ones.
        AND first_ns >= (SELECT if(count() > 0, min(first_ns), {to_ns:UInt64} + 1) FROM blocks)
        AND first_ns <= {to_ns:UInt64} AND last_ns >= {from_ns:UInt64}
) AS curve
INNER JOIN blocks USING (source, run_id, layout_id, block_no)
INNER JOIN wanted USING (source, run_id, layout_id, field_position)
ARRAY JOIN timestamps_ns AS timestamp_ns, values AS value
WHERE timestamp_ns BETWEEN {from_ns:UInt64} AND {to_ns:UInt64};

-- One row per counter and step, for long ranges or many counters:
--
--     SELECT * FROM overview(src = 'switch', objects = ['Ethernet0', 'Ethernet8'],
--         stats = ['SAI_PORT_STAT_IF_IN_OCTETS'], from_ns = 1798070400000000000, to_ns = 1798071000000000000,
--         step_ns = 1000000000)
--
-- `per_second` is the average increase, and `largest_increase` the highest one from a sample to the next in the same
-- block. A block counts for the step in which it starts, so a step should be much longer than a block, which usually
-- takes up to 100 ms.
CREATE VIEW overview AS
WITH wanted AS
(
    SELECT source, run_id, layout_id, toUInt32(position) AS field_position,
        field.object_name AS object_name, field.stat_name AS stat_name
    FROM layouts
    ARRAY JOIN fields AS field, arrayEnumerate(fields) AS position
    WHERE source = {src:String} AND field.object_name IN {objects:Array(String)}
        AND field.stat_name IN {stats:Array(String)}
)
SELECT object_name, stat_name, step_start_ns, per_second, largest_increase, highest_value
FROM
(
    SELECT source, run_id, layout_id, field_position,
        intDiv(first_ns, {step_ns:UInt64}) * {step_ns:UInt64} AS step_start_ns,
        toInt64(argMax(last_value, last_ns) - argMin(first_value, first_ns)) * 1e9
            / (max(last_ns) - min(first_ns)) AS per_second,
        max(curves.largest_increase) AS largest_increase,
        max(curves.highest_value) AS highest_value
    FROM curves
    WHERE (source, run_id, layout_id, field_position)
            IN (SELECT source, run_id, layout_id, field_position FROM wanted)
        AND first_ns >=
        (
            SELECT if(count() > 0, min(first_ns), {to_ns:UInt64} + 1)
            FROM times
            WHERE (source, run_id, layout_id) IN (SELECT source, run_id, layout_id FROM wanted)
                AND first_ns <= {to_ns:UInt64} AND last_ns >= {from_ns:UInt64}
        )
        AND first_ns <= {to_ns:UInt64} AND last_ns >= {from_ns:UInt64}
    GROUP BY source, run_id, layout_id, field_position, step_start_ns
) AS steps
INNER JOIN wanted USING (source, run_id, layout_id, field_position);
