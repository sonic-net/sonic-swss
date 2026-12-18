-- KEYS - queue IDs
-- ARGV[1] - counters db index
-- ARGV[2] - counters table name
-- ARGV[3] - poll time interval (milliseconds)
-- return queue Ids that satisfy criteria

local counters_db = ARGV[1]
local counters_table_name = ARGV[2]
local poll_time = tonumber(ARGV[3]) * 1000

local rets = {}

redis.call('SELECT', counters_db)

local function parse_boolean(str) return str == 'true' end
local function parse_number(str) return tonumber(str) or 0 end

--------------------------------------------------------------------------------
-- Poll cadence accounting, in the PFCWD_POLL_STATS hash.
--
--   reset:   redis-cli -n <counters_db> DEL PFCWD_POLL_STATS
--   collect: redis-cli -n <counters_db> HGETALL PFCWD_POLL_STATS
--
-- COUNTERS_DB is not persisted, so these are per-boot totals; they also reset
-- whenever the database container restarts, not only on an explicit DEL.
--
-- Cost is ~16 redis calls per poll, measured at -84us +/- 40 SEM on a 21ms
-- script, i.e. below the noise floor.  Left unconditional deliberately: a debug
-- flag costs a config read per poll and carries the failure mode where the data
-- is absent the one time it is needed.
--------------------------------------------------------------------------------
local stats_key = 'PFCWD_POLL_STATS'

local function stats_incr(field, amount)
    redis.call('HINCRBY', stats_key, field, string.format('%d', amount))
end

local function stats_extreme(field, value, keep_greater)
    local cur = tonumber(redis.call('HGET', stats_key, field))
    if cur == nil or (keep_greater and value > cur) or (not keep_greater and value < cur) then
        redis.call('HSET', stats_key, field, string.format('%d', value))
    end
end

-- HMGET is capped so a very large queue set cannot overflow the Lua C stack
-- that unpack() expands into.
local function hmget_chunked(hash, keys, count)
    local out = {}
    local first = 1
    while first <= count do
        local last = math.min(first + 255, count)
        local slice = {}
        for j = first, last do
            slice[#slice + 1] = keys[j]
        end
        local res = redis.call('HMGET', hash, unpack(slice))
        for j = 1, #res do
            out[first + j - 1] = res[j]
        end
        first = last + 1
    end
    return out
end

local function updateTimePaused(port_key, prio, time_since_last_poll)
    -- Estimate that queue paused for entire poll duration
    local total_pause_time_field        = 'SAI_PORT_STAT_PFC_' .. prio .. '_RX_PAUSE_DURATION_US'
    local recent_pause_time_field       = 'EST_PORT_STAT_PFC_' .. prio .. '_RECENT_PAUSE_TIME_US'

    local recent_pause_time_us = parse_number(
        redis.call('HGET', port_key, recent_pause_time_field)
    )
    local total_pause_time_us = redis.call('HGET', port_key, total_pause_time_field)

    -- Only estimate total time when no SAI support
    if not total_pause_time_us then
        total_pause_time_field = 'EST_PORT_STAT_PFC_' .. prio .. '_RX_PAUSE_DURATION_US'
        total_pause_time_us = parse_number(
            redis.call('HGET', port_key, total_pause_time_field)
        )

        local total_pause_time_us_new = total_pause_time_us + time_since_last_poll
        redis.call('HSET', port_key, total_pause_time_field, total_pause_time_us_new)
    end

    local recent_pause_time_us_new = recent_pause_time_us + time_since_last_poll
    redis.call('HSET', port_key, recent_pause_time_field, recent_pause_time_us_new)
end

local function restartRecentTime(port_key, prio, timestamp_last)
    local recent_pause_time_field      = 'EST_PORT_STAT_PFC_' .. prio .. '_RECENT_PAUSE_TIME_US'
    local recent_pause_timestamp_field = 'EST_PORT_STAT_PFC_' .. prio .. '_RECENT_PAUSE_TIMESTAMP'

    redis.call('HSET', port_key, recent_pause_timestamp_field, timestamp_last)
    redis.call('HSET', port_key, recent_pause_time_field, 0)
end

-- Get the time since the last poll, used to compute total and recent times
local timestamp_field_last = 'PFCWD_POLL_TIMESTAMP_last'
local timestamp_last = redis.call('HGET', 'TIMESTAMP', timestamp_field_last)
local time = redis.call('TIME')
-- convert to microseconds
local timestamp_current = tonumber(time[1]) * 1000000 + tonumber(time[2])

-- save current poll as last poll
--
-- string.format('%.0f') rather than tostring(): redis lua is 5.1, whose number
-- to string conversion is %.14g.  A 16 digit microsecond epoch comes back out
-- as '1.7872668687188e+15' -- the low digits are lost, and an int() on the read
-- side raises instead of parsing.
local timestamp_string = string.format('%.0f', timestamp_current)
redis.call('HSET', 'TIMESTAMP', timestamp_field_last, timestamp_string)

local time_since_last_poll = poll_time
-- not first poll
if timestamp_last ~= false then
    time_since_last_poll = (timestamp_current - tonumber(timestamp_last))
end

-- ARGV[5]/ARGV[6] arrive only from a syncd carrying sonic-sairedis#2071; with an
-- older syncd they are nil, everything below is skipped, and the redis TIME
-- path above stays in charge.
--
-- ARGV[5] is a steady_clock stamp taken BEFORE collectCounters(), so successive
-- values differ by the true cycle period.  redis TIME can only be read once the
-- plugin runs -- after collection -- so a TIME delta is (period + change in
-- collection time); that is why a measured interval can come out SHORTER than
-- the configured one when collection speeds up.  TIME is also CLOCK_REALTIME,
-- so an NTP step reads as a stall; steady_clock cannot.
--
-- The epoch is arbitrary (boot, typically), NOT unix time.  Only deltas are
-- meaningful -- never compare it with PFCWD_POLL_TIMESTAMP_last.
local cycle_start_us = tonumber(ARGV[5])
local collect_us = tonumber(ARGV[6])
-- gates the elapsed-time charge below: true once a monotonic gap is available
local have_mono = false

if cycle_start_us ~= nil then
    local cycle_last = redis.call('HGET', stats_key, 'cycle_start_last')
    -- %.0f, not tostring(): lua 5.1 renders numbers with %.14g and would drop
    -- the low digits of a large microsecond stamp.
    redis.call('HSET', stats_key, 'cycle_start_last',
               string.format('%.0f', cycle_start_us))
    if cycle_last ~= false then
        local monotonic_gap = cycle_start_us - tonumber(cycle_last)
        if monotonic_gap > 0 then
            time_since_last_poll = monotonic_gap
            have_mono = true
            stats_incr('monotonic_polls', 1)
        end
    end
end

if collect_us ~= nil then
    -- Collection is the term that scales with the number of polled objects, so
    -- this is what decides whether an interval is sustainable at a given scale.
    redis.call('HSET', stats_key, 'collect_us_last',
               string.format('%.0f', collect_us))
    stats_incr('collect_us_sum', collect_us)
    stats_extreme('collect_us_max', collect_us, true)
    stats_extreme('collect_us_min', collect_us, false)
    if poll_time > 0 and collect_us > poll_time then
        -- collection alone already blew the budget: the interval cannot hold
        stats_incr('collect_over_interval', 1)
    end
    -- What is left of the cycle after collection: plugins, the sleep, and
    -- anything blocking underneath.  A large remainder with a small collect_us
    -- says the stall is NOT stat collection.
    if time_since_last_poll > collect_us then
        local noncollect = time_since_last_poll - collect_us
        stats_incr('noncollect_us_sum', noncollect)
        stats_extreme('noncollect_us_max', noncollect, true)
    end
end

stats_incr('poll_count', 1)
redis.call('HSET', stats_key, 'configured_us', string.format('%d', poll_time))

if timestamp_last ~= false then
    if time_since_last_poll <= 0 then
        -- redis TIME is CLOCK_REALTIME, so an NTP step lands here.  The flex
        -- counter loop sleeps on steady_clock, so this is never a real stall.
        -- The correction is unconditional: the detection decrement below and
        -- the pause-duration estimate both consume time_since_last_poll.
        stats_incr('clock_anomaly', 1)
        time_since_last_poll = poll_time
    else
        redis.call('HSET', stats_key, 'effective_us_last',
                   string.format('%d', time_since_last_poll))
        stats_incr('effective_us_sum', time_since_last_poll)
        stats_extreme('effective_us_max', time_since_last_poll, true)
        stats_extreme('effective_us_min', time_since_last_poll, false)

        -- DEBUG ONLY: ordered ring of the last 4096 gaps.  Aggregates say how
        -- bad the worst poll was but not whether the bad polls are isolated or
        -- periodic, and the flex counter groups that can interfere run on 1s,
        -- 10s and 60s cycles -- their signature is the SPACING of outliers,
        -- which only an ordered series shows.
        --
        -- Off by default: two extra redis calls on every poll is not something
        -- to carry in production.  One EXISTS when off, against the ~500 calls
        -- this script already makes.  Toggle without restarting swss:
        --     enable:  sonic-db-cli COUNTERS_DB SET PFCWD_POLL_GAPS_DEBUG 1
        --     disable: sonic-db-cli COUNTERS_DB DEL PFCWD_POLL_GAPS_DEBUG
        --     read:    sonic-db-cli COUNTERS_DB LRANGE PFCWD_POLL_GAPS 0 -1
        if redis.call('EXISTS', 'PFCWD_POLL_GAPS_DEBUG') == 1 then
            redis.call('LPUSH', 'PFCWD_POLL_GAPS',
                       string.format('%d', time_since_last_poll))
            redis.call('LTRIM', 'PFCWD_POLL_GAPS', 0, 4095)
        end

        -- Histogram of actual/configured in tenths: ratio_010 is 1.0x,
        -- ratio_020 is 2.0x.  The flex counter loop sleeps
        -- pollInterval - (delay % pollInterval), so a cycle that genuinely
        -- overran lands on an integer multiple; a smeared distribution means
        -- the stall is somewhere other than the poll loop.  The top bucket
        -- saturates, so the histogram alone does not describe the tail --
        -- effective_us_max does.
        if poll_time > 0 then
            local ratio_tenths = math.floor((time_since_last_poll * 10) / poll_time)
            if ratio_tenths > 200 then
                ratio_tenths = 200
            end
            stats_incr(string.format('ratio_%03d', ratio_tenths), 1)
        end
    end
end

-- A new pause period starts at the previous poll
local recent_pause_timestamp = timestamp_last
if recent_pause_timestamp == false then
    recent_pause_timestamp = string.format('%.0f', timestamp_current - time_since_last_poll)
end

-- The detection timer is charged the whole gap since the previous poll, however
-- long.  Charging less than the time that really passed would bring back the
-- stretch this timer exists to remove: under an overrun of k intervals,
-- detection would take k times longer than configured.
--
-- "Paused for the whole gap" is inferred from the samples at either end, as it
-- always was: pause status read true at both, PFC RX advanced and ON2OFF did
-- not move in between.  Limiting the charge would not make that inference any
-- stronger, only slower to act on.  What bounds it is the per-queue cap below:
-- one sample can never finish the countdown, so every storm needs at least two
-- samples that agree.
--
-- A gap is only meaningful against a baseline taken under the current
-- registration.  orchagent deletes the countdown and the *_last baseline
-- whenever a queue is registered or unregistered, so the first poll of a new
-- registration has nothing to compare against and cannot act; a stale gap
-- (pfcwd re-enabled after minutes, say) is absorbed by that poll.
local detect_charge = time_since_last_poll
if poll_time > 0 and time_since_last_poll > 2 * poll_time then
    -- visibility only: the charge is not reduced
    stats_incr('poll_overrun_2x', 1)
end

-- Queue and port hash reads are batched: one HMGET each rather than one HGET
-- per field.  At 496 queues the per-call overhead dominates this script.
local Q_FIELDS = {
    'PFC_WD_STATUS',
    'PFC_WD_ACTION',
    'BIG_RED_SWITCH_MODE',
    'PFC_WD_DETECTION_TIME',
    'PFC_WD_DETECTION_TIME_LEFT',
    'SAI_QUEUE_STAT_CURR_OCCUPANCY_BYTES',
    'SAI_QUEUE_STAT_PACKETS',
    'SAI_QUEUE_ATTR_PAUSE_STATUS',
    'SAI_QUEUE_STAT_PACKETS_last',
    'SAI_QUEUE_ATTR_PAUSE_STATUS_last',
    'DEBUG_STORM',
    'PFC_STAT_HISTORY',
    'PFC_STAT_HISTORY_PAUSED_last',
}

-- Indices are derived, never written down twice: inserting or reordering a
-- field in Q_FIELDS cannot silently shift the reads below.
local QF = {}
for idx, name in ipairs(Q_FIELDS) do
    QF[name] = idx
end

-- Iterate through each queue
local n = table.getn(KEYS)

-- The two queue maps are looked up once for the whole key set instead of twice
-- per queue.
local queue_index_all = hmget_chunked('COUNTERS_QUEUE_INDEX_MAP', KEYS, n)
local port_id_all = hmget_chunked('COUNTERS_QUEUE_PORT_MAP', KEYS, n)

for i = n, 1, -1 do
    local queue_key = counters_table_name .. ':' .. KEYS[i]
    local qv = redis.call('HMGET', queue_key, unpack(Q_FIELDS))

    local pfc_wd_status = qv[QF.PFC_WD_STATUS]
    local pfc_wd_action = qv[QF.PFC_WD_ACTION]
    local big_red_switch_mode = qv[QF.BIG_RED_SWITCH_MODE]

    if not big_red_switch_mode and (pfc_wd_status == 'operational' or pfc_wd_action == 'alert') then
        local detection_time = qv[QF.PFC_WD_DETECTION_TIME]
        if detection_time then
            detection_time = tonumber(detection_time)
            -- A storm has to be visible in at least two samples, so one poll
            -- must never charge the whole detection time.  The port counters
            -- and the queue pause status are read at different instants, so a
            -- single sample can show a pause that never happened: a burst that
            -- starts between the two reads is counted as a pause that spanned
            -- the whole interval.  Two samples are needed to tell that apart
            -- from a real one, including when the detection time equals the
            -- poll interval, which is the default.
            local charge_cap = detection_time - 1
            local queue_charge = detect_charge
            if not have_mono then
                -- no monotonic clock: charge the configured interval, as before
                queue_charge = poll_time
            end
            if queue_charge > charge_cap then
                queue_charge = charge_cap
            end

            local time_left = qv[QF.PFC_WD_DETECTION_TIME_LEFT]
            if not time_left  then
                time_left = detection_time
            else
                time_left = tonumber(time_left)
            end

            local queue_index = queue_index_all[i]
            local port_id = port_id_all[i]
            -- If there is no entry in COUNTERS_QUEUE_INDEX_MAP or COUNTERS_QUEUE_PORT_MAP then
            -- it means KEYS[i] queue is inserted into FLEX COUNTER DB but the corresponding
            -- maps haven't been updated yet.
            if queue_index and port_id then
                local port_key = counters_table_name .. ':' .. port_id
                local pfc_rx_pkt_key = 'SAI_PORT_STAT_PFC_' .. queue_index .. '_RX_PKTS'
                local pfc_on2off_key = 'SAI_PORT_STAT_PFC_' .. queue_index .. '_ON2OFF_RX_PKTS'

                -- Get all counters
                local occupancy_bytes = qv[QF.SAI_QUEUE_STAT_CURR_OCCUPANCY_BYTES]
                local packets = qv[QF.SAI_QUEUE_STAT_PACKETS]
                local queue_pause_status = qv[QF.SAI_QUEUE_ATTR_PAUSE_STATUS]
                local pv = redis.call('HMGET', port_key,
                                      pfc_rx_pkt_key, pfc_on2off_key,
                                      pfc_rx_pkt_key .. '_last', pfc_on2off_key .. '_last')
                -- unpacked in the same order as the HMGET directly above
                local pfc_rx_packets      = pv[1]
                local pfc_on2off          = pv[2]
                local pfc_rx_packets_last = pv[3]
                local pfc_on2off_last     = pv[4]

                if occupancy_bytes and packets and pfc_rx_packets and pfc_on2off and queue_pause_status then
                    occupancy_bytes = tonumber(occupancy_bytes)
                    packets = tonumber(packets)
                    pfc_rx_packets = tonumber(pfc_rx_packets)
                    pfc_on2off = tonumber(pfc_on2off)

                    local packets_last = qv[QF.SAI_QUEUE_STAT_PACKETS_last]
                    local queue_pause_status_last = qv[QF.SAI_QUEUE_ATTR_PAUSE_STATUS_last]

                    -- DEBUG CODE START. Uncomment to enable
                    local debug_storm = qv[QF.DEBUG_STORM]
                    -- DEBUG CODE END.

                    -- If this is not a first run, then we have last values available
                    if packets_last and pfc_rx_packets_last and pfc_on2off_last and queue_pause_status_last then
                        packets_last = tonumber(packets_last)
                        pfc_rx_packets_last = tonumber(pfc_rx_packets_last)
                        pfc_on2off_last = tonumber(pfc_on2off_last)

                        -- Check actual condition of queue being in PFC storm
                        if (pfc_rx_packets - pfc_rx_packets_last > 0 and pfc_on2off - pfc_on2off_last == 0 and queue_pause_status_last == 'true' and queue_pause_status == 'true') or
                            (debug_storm == "enabled") then
                            -- Charge the detection timer the time that actually
                            -- elapsed.  Spending the configured interval instead
                            -- makes detection a poll *count* rather than a time:
                            -- it always takes ceil(detection_time / poll_interval)
                            -- samples no matter how long those samples took, so
                            -- whenever the poll loop overruns the effective
                            -- detection time stretches by the overrun ratio,
                            -- silently.
                            if time_left <= queue_charge then
                                redis.call('PUBLISH', 'PFC_WD_ACTION', '["' .. KEYS[i] .. '","storm"]')
                                time_left = detection_time
                            else
                                time_left = time_left - queue_charge
                            end
                        else
                            if pfc_wd_action == 'alert' and pfc_wd_status ~= 'operational' then
                                redis.call('PUBLISH', 'PFC_WD_ACTION', '["' .. KEYS[i] .. '","restore"]')
                            end
                            time_left = detection_time
                        end
                    end

                    -- Save values for next run
                    redis.call('HSET', queue_key,
                               'SAI_QUEUE_ATTR_PAUSE_STATUS_last', queue_pause_status,
                               'SAI_QUEUE_STAT_PACKETS_last', packets,
                               'PFC_WD_DETECTION_TIME_LEFT', time_left)
                    redis.call('HSET', port_key,
                               pfc_rx_pkt_key .. '_last', pfc_rx_packets,
                               pfc_on2off_key .. '_last', pfc_on2off)
                end
            end
        end
    end

    -- PFC stat history is kept for every watched queue, whatever the watchdog
    -- has done with it, against baselines of its own: detection's stay as they
    -- are, and pfc_restore.lua rewrites the RX one while a queue is mitigated.
    if qv[QF.PFC_STAT_HISTORY] == 'enable' then
        local queue_index = queue_index_all[i]
        local port_id = port_id_all[i]
        local queue_pause_status = qv[QF.SAI_QUEUE_ATTR_PAUSE_STATUS]
        if queue_index and port_id and queue_pause_status then
            local port_key = counters_table_name .. ':' .. port_id
            local pfc_rx_pkt_key = 'SAI_PORT_STAT_PFC_' .. queue_index .. '_RX_PKTS'
            local stepped_back_key = pfc_rx_pkt_key .. '_history_stepped_back'
            local hv = redis.call('HMGET', port_key, pfc_rx_pkt_key, pfc_rx_pkt_key .. '_history_last',
                                  stepped_back_key)
            local pfc_rx_packets = tonumber(hv[1])
            local pfc_rx_packets_last = tonumber(hv[2])
            local pfc_rx_packets_stepped_back = tonumber(hv[3])
            if pfc_rx_packets then
                local paused_last = qv[QF.PFC_STAT_HISTORY_PAUSED_last]
                -- The RX value the next poll compares with
                local rx_baseline = pfc_rx_packets

                -- PFC activity, or a paused queue, means paused for the whole
                -- interval.  Pause status can read paused a poll before the RX
                -- counter moves, and a queue the watchdog has acted on reads
                -- unpaused while PFC keeps arriving, so either one counts.
                local paused = parse_boolean(queue_pause_status)
                if pfc_rx_packets_last == nil or pfc_rx_packets >= pfc_rx_packets_last then
                    paused = (pfc_rx_packets_last ~= nil and pfc_rx_packets > pfc_rx_packets_last) or paused
                    if pfc_rx_packets_stepped_back then
                        redis.call('HDEL', port_key, stepped_back_key)
                    end
                elseif pfc_rx_packets_stepped_back then
                    -- Lower than the baseline twice running: the counter reset,
                    -- so the previous low read becomes the baseline
                    paused = pfc_rx_packets > pfc_rx_packets_stepped_back or paused
                    redis.call('HDEL', port_key, stepped_back_key)
                else
                    -- Another flex counter group can write the same RX counter
                    -- from an older read. That read must not become the
                    -- baseline, or the next fresh read would count as new PFC.
                    -- The poll keeps the previous verdict and the baseline, and
                    -- remembers the low read in case the counter has reset.
                    paused = paused_last == 'true' or paused
                    rx_baseline = pfc_rx_packets_last
                    redis.call('HSET', port_key, stepped_back_key, pfc_rx_packets)
                end

                -- The first poll after registration only records the baselines
                if pfc_rx_packets_last and paused_last and paused then
                    if paused_last ~= 'true' then
                        restartRecentTime(port_key, queue_index, recent_pause_timestamp)
                    end
                    updateTimePaused(port_key, queue_index, time_since_last_poll)
                end

                -- Written only when they change, so a queue with no PFC costs one read
                if rx_baseline ~= pfc_rx_packets_last then
                    redis.call('HSET', port_key, pfc_rx_pkt_key .. '_history_last', rx_baseline)
                end
                local paused_now = paused and 'true' or 'false'
                if paused_now ~= paused_last then
                    redis.call('HSET', queue_key, 'PFC_STAT_HISTORY_PAUSED_last', paused_now)
                end
            end
        end
    end
end

return rets
