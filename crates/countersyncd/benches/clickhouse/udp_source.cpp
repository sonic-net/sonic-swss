// Linux loopback-only source for countersyncd --benchmark-udp. One real
// Generic Netlink framed HFT IPFIX message per template per acquisition tick.
#include <arpa/inet.h>
#include <endian.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
constexpr unsigned count = 14000;
constexpr uint64_t epoch_ns = 1767225600000000000ULL;

uint64_t mix(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

struct Series { uint64_t base, step, salt; };

template<class T> void put(uint8_t* dest, T value) {
    std::memcpy(dest, &value, sizeof(value));
}

uint64_t monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ULL + ts.tv_nsec;
}

void pace(uint64_t target) {
    if (monotonic_ns() + 60000 < target) {
        const auto wake = target - 35000;
        timespec ts{time_t(wake / 1000000000), long(wake % 1000000000)};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
    }
    while (monotonic_ns() < target) { }
}

template<class T> bool number(const char* arg, T& result) {
    const char* end = arg + std::strlen(arg);
    const auto parsed = std::from_chars(arg, end, result);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}
} // namespace

int main(int argc, char** argv) {
    unsigned port, groups;
    uint64_t ticks, hz;
    if (argc != 6 || !number(argv[1], port) || !number(argv[2], groups) ||
        !number(argv[3], ticks) || !number(argv[4], hz) || port == 0 || port > 65535 ||
        groups < 2 || groups > count || count % groups || ticks == 0 || ticks > 100000000) {
        std::fprintf(stderr, "usage: udp_source PORT TEMPLATES TICKS TICKS_PER_WALL_SECOND (0=unpaced) CHECKSUM_FILE\n");
        return 2;
    }
    const unsigned width = count / groups;
    const unsigned len = 48 + width * 8;
    if (len > 65507) return 2;

    std::vector<Series> series(count);
    for (unsigned i = 0; i < count; ++i) {
        const auto s = mix(i + 1341657);
        series[i] = {(1ULL << 63) | (s & ((1ULL << 48) - 1)), 1ULL << (5 + s % 13), mix(s + 98761)};
    }
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); return 3; }
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(port);
    dest.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr*>(&dest), sizeof(dest))) { perror("connect"); return 3; }

    std::vector<uint8_t> buf(len);
    put(buf.data(), uint32_t(len));               // nlmsg_len, host byte order
    put(buf.data() + 4, uint16_t(0x20));          // simulated Generic Netlink family
    buf[16] = 1;                                 // Generic Netlink command
    put(buf.data() + 20, htons(10));              // IPFIX version
    put(buf.data() + 22, htons(len - 20));
    put(buf.data() + 32, htonl(77));              // observation domain
    put(buf.data() + 38, htons(len - 36));        // IPFIX Set length
    FILE* manifest = std::fopen(argv[5], "wbx");
    if (!manifest) { perror("manifest"); return 4; }
    std::setvbuf(manifest, nullptr, _IOFBF, 1024 * 1024);

    uint64_t checksum = 0, weighted = 0, sent = 0, max_late_ns = 0;
    const auto start = monotonic_ns();
    for (uint64_t t = 0; t < ticks; ++t) {
        if (hz) {
            const uint64_t due = start + t * 1000000000ULL / hz;
            pace(due);
            max_late_ns = std::max(max_late_ns, monotonic_ns() - due);
        }
        put(buf.data() + 40, htobe64(epoch_ns + t * 100000));
        for (unsigned g = 0; g < groups; ++g) {
            put(buf.data() + 8, uint32_t(sent));
            put(buf.data() + 28, htonl(uint32_t(sent)));
            put(buf.data() + 36, htons(300 + g));
            uint64_t sum = 0, position_sum = 0;
            for (unsigned k = 0; k < width; ++k) {
                const auto& p = series[g * width + k];
                const auto value = p.base + t * p.step + (mix(t * 0x9e3779b97f4a7c15ULL + p.salt) & (p.step - 1));
                put(buf.data() + 48 + 8 * k, htobe64(value));
                sum += value;
                position_sum += value * (k + 1);
            }
            if (send(fd, buf.data(), buf.size(), 0) != ssize_t(buf.size())) { perror("send"); return 3; }
            const uint64_t entry[] = {htole64(sum), htole64(position_sum)};
            if (std::fwrite(entry, sizeof(entry), 1, manifest) != 1) { perror("manifest write"); return 4; }
            checksum += sum;
            weighted += sum * (g + 1);
            ++sent;
        }
    }
    const auto end = monotonic_ns();
    if (std::fclose(manifest)) { perror("manifest close"); return 4; }
    const double seconds = double(end - start) / 1e9;
    std::printf("{\"ticks\":%llu,\"fields\":%u,\"groups\":%u,\"datagrams\":%llu,\"points\":%llu,"
                "\"bytes\":%llu,\"checksum\":\"%llu\",\"group_checksum\":\"%llu\",\"seconds\":%.9f,"
                "\"max_schedule_lag_ms\":%.3f,\"start_ns\":%llu,\"end_ns\":%llu}\n",
                (unsigned long long)ticks, count, groups, (unsigned long long)sent,
                (unsigned long long)(ticks * count), (unsigned long long)(sent * len),
                (unsigned long long)checksum, (unsigned long long)weighted, seconds, max_late_ns / 1e6,
                (unsigned long long)start, (unsigned long long)end);
    close(fd);
}
