-- Native input from clickhouse_actor. Each row is one self-contained layout
-- block. Keep source timestamps, names, numeric IDs and duplicate field positions.
CREATE TABLE hft_blocks
(
    source String,
    run_id String,
    block_no UInt64,
    object_names Array(String) CODEC(ZSTD(1)),
    type_ids Array(UInt32) CODEC(ZSTD(1)),
    stat_ids Array(UInt32) CODEC(ZSTD(1)),
    timestamps_ns Array(UInt64) CODEC(Delta, ZSTD(1)),
    raw_values Array(Array(UInt64)) EPHEMERAL,
    base_values Array(UInt64) MATERIALIZED raw_values[1] CODEC(ZSTD(1)),
    -- Transpose the differences on the storage server, not the two-core sender.
    -- Each series has a contiguous run of T-1 unsigned differences on disk.
    deltas Array(UInt64) MATERIALIZED arrayFlatten(arrayTranspose(arrayMap((cur, prev) ->
        arrayMap((a, b) -> toUInt64(a - b), cur, prev),
        arrayPopFront(raw_values), arrayPopBack(raw_values)))) CODEC(T64('bit'), ZSTD(1)),
    CONSTRAINT valid_layout CHECK length(object_names) = length(type_ids) AND length(type_ids) = length(stat_ids),
    CONSTRAINT valid_matrix CHECK length(timestamps_ns) > 0 AND length(base_values) = length(object_names)
        AND length(deltas) = length(object_names) * (length(timestamps_ns) - 1)
)
ENGINE = MergeTree
-- High-rate profile: one minute of source observations stores about 13 GB
-- at 14,000 fields per 100 microseconds with this benchmark's distribution.
-- Close partitions before already-large parts build up against the INSERT limits.
PARTITION BY intDiv(timestamps_ns[1], 60000000000)
ORDER BY (source, run_id, block_no)
SETTINGS max_bytes_to_merge_at_max_space_in_pool = 536870912,
    parts_to_delay_insert = 1000, parts_to_throw_insert = 3000,
    fsync_after_insert = 1, fsync_part_directory = 1;
