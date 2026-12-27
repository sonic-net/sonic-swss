-- Tables for the ClickHouse export of countersyncd, and views to query them. Tested with ClickHouse 26.8.
--
--     clickhouse-client --query "CREATE DATABASE hft"
--     clickhouse-client --database hft --queries-file tables.sql
--
-- countersyncd writes to `layouts` and `samples`. A layout is the list of the counters in a template. Only these are
-- sampled at the same time, so every block of samples belongs to one layout and has its own sampling times.
--
-- Several switches can use the same tables. `layouts` gets the names of the switch and of its counters once. The other
-- tables refer to them with the numbers of the layout and of the run, which is new whenever countersyncd starts:
--
--     SELECT count() FROM curves WHERE run_id IN (SELECT run_id FROM layouts WHERE source = 'switch-1')
--
-- `samples` stores nothing itself. It passes each block on to `times`, which keeps the sampling times once, and to
-- `curves`, which keeps a row for each counter. Values of the same counter are next to each other there. That takes a
-- third of the space of rows by time, and a query only reads the counters that it asks for. `summaries` keeps four
-- numbers instead of the values of each row. That takes a twentieth of the space.
--
-- The server deletes samples and their summaries 3 days after it received them. Change the TTL of `curves` and
-- `summaries` to keep them longer or shorter. `times` has to stay as long as both.

CREATE TABLE layouts
(
    source String,
    run_id UUID,
    layout_id UInt64,
    fields Array(Tuple(object_name String, type_name String, stat_name String, type_id UInt32, stat_id UInt32))
)
ENGINE = MergeTree
ORDER BY (source, run_id, layout_id);

CREATE TABLE times
(
    run_id UUID,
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
ORDER BY (run_id, layout_id, first_ns)
TTL received + INTERVAL 3 DAY
SETTINGS ttl_only_drop_parts = 1, merge_with_ttl_timeout = 600, min_free_disk_bytes_to_perform_insert = 10737418240,
    min_bytes_for_wide_part = 536870912, index_granularity_bytes = 1048576, use_primary_key_cache = 1,
    auto_statistics_types = '';

CREATE TABLE curves
(
    run_id UUID,
    layout_id UInt64,
    field_position UInt32,
    block_no UInt64 CODEC(Delta(8), ZSTD(1)),
    first_ns UInt64 CODEC(Delta(8), ZSTD(1)),
    last_ns UInt64 CODEC(Delta(8), ZSTD(1)),
    -- T64 cuts the high bits that the increases do not use, and puts bytes of the same place together. ZSTD then
    -- needs less time, and a tenth less space.
    values Array(UInt64) CODEC(Delta(8), T64, ZSTD(1)),
    received DateTime DEFAULT now()
)
ENGINE = MergeTree
PARTITION BY toStartOfHour(toDateTime(intDiv(first_ns, 1000000000), 'UTC'))
ORDER BY (run_id, layout_id, field_position, first_ns)
TTL received + INTERVAL 3 DAY
SETTINGS
    -- Delete whole parts. ClickHouse before 26.3 only looks for them every 4 hours by default.
    ttl_only_drop_parts = 1, merge_with_ttl_timeout = 600,
    -- Refuse INSERTs when less than 10 GiB are free. On a full disk, ClickHouse cannot even delete a partition.
    min_free_disk_bytes_to_perform_insert = 10737418240,
    -- Merge more parts at once and none beyond 4 GiB, to write every value less often. Small parts are one file each.
    merge_selector_base = 12, max_bytes_to_merge_at_max_space_in_pool = 4294967296, min_bytes_for_wide_part = 536870912,
    -- Read 1 MB instead of 10 MB per counter for a short range. The cache limits the memory of the larger index.
    index_granularity_bytes = 1048576, use_primary_key_cache = 1,
    -- Otherwise a query with a JOIN first reads the statistics of all parts.
    auto_statistics_types = '';

CREATE TABLE summaries
(
    run_id UUID,
    layout_id UInt64,
    field_position UInt32,
    first_ns UInt64 CODEC(Delta(8), ZSTD(1)),
    last_ns UInt64 CODEC(Delta(8), ZSTD(1)),
    first_value UInt64 CODEC(Delta(8), ZSTD(1)),
    last_value UInt64 CODEC(Delta(8), ZSTD(1)),
    largest_increase Int64 CODEC(ZSTD(1)),
    highest_value UInt64 CODEC(Delta(8), ZSTD(1)),
    received DateTime
)
ENGINE = MergeTree
PARTITION BY toStartOfHour(toDateTime(intDiv(first_ns, 1000000000), 'UTC'))
ORDER BY (run_id, layout_id, field_position, first_ns)
TTL received + INTERVAL 3 DAY
SETTINGS ttl_only_drop_parts = 1, merge_with_ttl_timeout = 600, min_free_disk_bytes_to_perform_insert = 10737418240,
    merge_selector_base = 12, max_bytes_to_merge_at_max_space_in_pool = 4294967296,
    min_bytes_for_wide_part = 536870912, use_primary_key_cache = 1, auto_statistics_types = '';

-- As usual for ClickHouse, there is no fsync: a power failure of the server can lose the last seconds. Set
-- fsync_after_insert = 1 and fsync_part_directory = 1 for these tables to prevent that. INSERTs are then only fast on
-- disks with a protected write cache.

CREATE TABLE samples
(
    run_id UUID,
    block_no UInt64,
    layout_id UInt64,
    timestamps_ns Array(UInt64),
    origins Array(UInt64) EPHEMERAL,
    offsets32 Array(Array(UInt32)) EPHEMERAL,
    counters Array(Array(UInt64)) DEFAULT arrayMap(row -> arrayMap((o, d) -> o + d, origins, row), offsets32)
)
ENGINE = Null;

-- These views have the rights of the user who creates them. countersyncd only needs INSERT on `layouts` and `samples`.
CREATE MATERIALIZED VIEW samples_to_times TO times
DEFINER = CURRENT_USER SQL SECURITY DEFINER AS
SELECT run_id, layout_id, block_no, timestamps_ns[1] AS first_ns, timestamps_ns[-1] AS last_ns, timestamps_ns
FROM samples;

CREATE MATERIALIZED VIEW samples_to_curves TO curves
DEFINER = CURRENT_USER SQL SECURITY DEFINER AS
SELECT
    run_id, layout_id, position AS field_position, block_no,
    timestamps_ns[1] AS first_ns, timestamps_ns[-1] AS last_ns, curve AS values
FROM samples
ARRAY JOIN arrayTranspose(counters) AS curve, arrayEnumerate(counters[1]) AS position;

CREATE MATERIALIZED VIEW curves_to_summaries TO summaries
DEFINER = CURRENT_USER SQL SECURITY DEFINER AS
SELECT
    run_id, layout_id, field_position, first_ns, last_ns, values[1] AS first_value, values[-1] AS last_value,
    arrayMax(arrayDifference(values)) AS largest_increase, arrayMax(values) AS highest_value, received
FROM curves;

-- The switches that have samples, and the times of their oldest and newest one:
--
--     SELECT * FROM switches
CREATE VIEW switches AS
SELECT source, fromUnixTimestamp64Nano(toInt64(min(oldest_ns)), 'UTC') AS oldest,
    fromUnixTimestamp64Nano(toInt64(max(newest_ns)), 'UTC') AS newest
FROM
(
    SELECT run_id, min(first_ns) AS oldest_ns, max(last_ns) AS newest_ns
    FROM times
    GROUP BY run_id
) AS runs
INNER JOIN (SELECT DISTINCT source, run_id FROM layouts) AS names USING (run_id)
GROUP BY source
ORDER BY source;

-- Every sample of some counters in a range of time. They may belong to different switches and layouts:
--
--     SELECT * FROM series(sources = ['switch-1', 'switch-2'], objects = ['Ethernet0', 'Ethernet8'],
--         stats = ['SAI_PORT_STAT_IF_IN_OCTETS'], from_ns = 1798070400000000000, to_ns = 1798070401000000000)
CREATE VIEW series AS
WITH
    wanted AS
    (
        SELECT source, run_id, layout_id, toUInt32(position) AS field_position,
            field.object_name AS object_name, field.stat_name AS stat_name
        FROM layouts
        ARRAY JOIN fields AS field, arrayEnumerate(fields) AS position
        -- IN would fail for an empty list, because `source` is a column of the key.
        WHERE has({sources:Array(String)}, source) AND field.object_name IN {objects:Array(String)}
            AND field.stat_name IN {stats:Array(String)}
    ),
    blocks AS
    (
        SELECT run_id, layout_id, block_no, first_ns, timestamps_ns
        FROM times
        WHERE (run_id, layout_id) IN (SELECT run_id, layout_id FROM wanted)
            AND first_ns <= {to_ns:UInt64} AND last_ns >= {from_ns:UInt64}
    )
SELECT source, object_name, stat_name, timestamp_ns, value
FROM
(
    SELECT run_id, layout_id, field_position, block_no, values
    FROM curves
    WHERE (run_id, layout_id, field_position) IN (SELECT run_id, layout_id, field_position FROM wanted)
        -- The first of these blocks may start before the range. Without this, ClickHouse would read all older ones.
        AND first_ns >= (SELECT if(count() > 0, min(first_ns), {to_ns:UInt64} + 1) FROM blocks)
        AND first_ns <= {to_ns:UInt64} AND last_ns >= {from_ns:UInt64}
) AS curve
INNER JOIN blocks USING (run_id, layout_id, block_no)
INNER JOIN wanted USING (run_id, layout_id, field_position)
ARRAY JOIN timestamps_ns AS timestamp_ns, values AS value
WHERE timestamp_ns BETWEEN {from_ns:UInt64} AND {to_ns:UInt64};

-- One row per counter and step, for long ranges or many counters:
--
--     SELECT * FROM overview(sources = ['switch-1', 'switch-2'], objects = ['Ethernet0', 'Ethernet8'],
--         stats = ['SAI_PORT_STAT_IF_IN_OCTETS'], from_ns = 1798070400000000000, to_ns = 1798071000000000000,
--         step_ns = 10000000000)
--
-- `per_second` is the average increase, and `largest_increase` the highest one from a sample to the next in the same
-- block. A restart of countersyncd within a step adds no other row. A block counts for the step in which it starts, so
-- a step should be much longer than a block, which usually takes up to a second.
CREATE VIEW overview AS
WITH wanted AS
(
    SELECT source, run_id, layout_id, toUInt32(position) AS field_position,
        field.object_name AS object_name, field.stat_name AS stat_name
    FROM layouts
    ARRAY JOIN fields AS field, arrayEnumerate(fields) AS position
    WHERE has({sources:Array(String)}, source) AND field.object_name IN {objects:Array(String)}
        AND field.stat_name IN {stats:Array(String)}
)
SELECT source, object_name, stat_name, step_start_ns, sum(increase) * 1e9 / sum(duration_ns) AS per_second,
    max(steps.largest_increase) AS largest_increase, max(steps.highest_value) AS highest_value
FROM
(
    SELECT run_id, layout_id, field_position,
        intDiv(first_ns, {step_ns:UInt64}) * {step_ns:UInt64} AS step_start_ns,
        toInt64(argMax(last_value, last_ns) - argMin(first_value, first_ns)) AS increase,
        max(last_ns) - min(first_ns) AS duration_ns,
        max(summaries.largest_increase) AS largest_increase,
        max(summaries.highest_value) AS highest_value
    FROM summaries
    WHERE
        -- Comparing the run and the numbers separately is faster. It can also match counters of another run with the
        -- same layout_id, which the JOIN below removes.
        run_id IN (SELECT run_id FROM wanted)
        AND (layout_id, field_position) IN (SELECT layout_id, field_position FROM wanted)
        AND first_ns >=
        (
            SELECT if(count() > 0, min(first_ns), {to_ns:UInt64} + 1)
            FROM times
            WHERE (run_id, layout_id) IN (SELECT run_id, layout_id FROM wanted)
                AND first_ns <= {to_ns:UInt64} AND last_ns >= {from_ns:UInt64}
        )
        AND first_ns <= {to_ns:UInt64} AND last_ns >= {from_ns:UInt64}
    GROUP BY run_id, layout_id, field_position, step_start_ns
) AS steps
INNER JOIN wanted USING (run_id, layout_id, field_position)
GROUP BY source, object_name, stat_name, step_start_ns;
