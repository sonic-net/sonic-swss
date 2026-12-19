// Linux: g++ -O3 -std=c++17 -pthread ipfix_sender.cpp -lcrypto -o ipfix_sender
// Start countersyncd (features clickhouse,benchmark) with --benchmark-usersock
// 42000 and a private --benchmark-redis-socket. Once SWSS is listening, run:
//   ./ipfix_sender --templates | redis-cli -s "$PRIVATE_SOCKET" --pipe
// Wait for wide77/78/79 and use port_id from the Netlink listening log:
//   ./ipfix_sender 42000 "$PORT_ID" 6000000
// SEND_HZ changes only wall pacing for socket capacity checks. The E2E run
// uses the default 10 kHz. Kernel acceptance is not an INSERT ACK.
// Each field is an independent cumulative octet counter. Use --random-u64
// before SRC_ID to exercise out-of-range and incompressible batch fallback.
#include <arpa/inet.h>
#include <endian.h>
#include <linux/netlink.h>
#include <openssl/evp.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
constexpr unsigned widths[] = {1637, 1998, 8160, 2209};
constexpr unsigned domains[] = {77, 78, 79, 79};
constexpr unsigned fields = widths[0] + widths[1] + widths[2] + widths[3];
constexpr uint64_t epoch = 1791368985617421956ULL;
constexpr uint64_t interval = 100000; // ns between source observations

template<class T> void put(void* dest, T value) {
    std::memcpy(dest, &value, sizeof(value));
}

// Binary RESP, so the templates and the packets share a single definition.
void command(std::initializer_list<std::string_view> args) {
    std::printf("*%zu\r\n", args.size());
    for (auto arg : args) {
        std::printf("$%zu\r\n", arg.size());
        std::fwrite(arg.data(), 1, arg.size(), stdout);
        std::printf("\r\n");
    }
}

int templates() {
    command({"SELECT", "6"});
    std::string names, ids, snapshot;
    unsigned field = 0;
    for (unsigned k = 0; k < 4; ++k) {
        std::string msg(28 + 8 * widths[k], '\0');
        auto* h = msg.data();
        put(h, htons(10));
        put(h + 2, htons(msg.size()));
        put(h + 12, htonl(domains[k]));
        put(h + 16, htons(2)); // Template Set
        put(h + 18, htons(msg.size() - 16));
        put(h + 20, htons(300 + k));
        put(h + 22, htons(1 + widths[k]));
        put(h + 24, htons(325)); // observationTimeNanoseconds
        put(h + 26, htons(8));
        for (unsigned i = 0; i < widths[k]; ++i, ++field) {
            const unsigned id = field + 1;
            names += (names.empty() ? "Ethernet" : ",Ethernet") + std::to_string(field);
            ids += (ids.empty() ? "" : ",") + std::to_string(id);
            auto* spec = h + 28 + i * 8;
            put(spec, htons(0x8000 | id));
            put(spec + 2, htons(8));
            put(spec + 4, htonl((1U << 16) | (field % 2 ? 9 : 0))); // PORT, OUT/IN octets
        }
        snapshot += msg;
        if (k == 3 || domains[k] != domains[k + 1]) {
            const auto key = "HIGH_FREQUENCY_TELEMETRY_SESSION_TABLE|wide" +
                             std::to_string(domains[k]) + "|PORT";
            command({"HSET", key, "stream_status", "enabled", "session_type", "ipfix",
                     "object_names", names, "object_ids", ids, "session_config", snapshot});
            names.clear();
            ids.clear();
            snapshot.clear();
        }
    }
    return std::fflush(stdout) || std::ferror(stdout) ? 1 : 0;
}

struct Packet {
    std::vector<uint8_t> bytes;
    std::vector<uint64_t> counters;
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> stream{
        EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free};

    Packet(unsigned k, uint32_t port, bool random_u64)
        : bytes(48 + 8 * widths[k]), counters(random_u64 ? 0 : widths[k]) {
        auto* h = bytes.data();
        put(h, uint32_t(bytes.size())); // Netlink is native endian; IPFIX is network endian.
        put(h + 4, uint16_t(0x20));
        put(h + 12, port);
        h[16] = h[17] = 1; // Generic Netlink command and version
        put(h + 20, htons(10));
        put(h + 22, htons(bytes.size() - 20));
        put(h + 32, htonl(domains[k]));
        put(h + 36, htons(300 + k));
        put(h + 38, htons(bytes.size() - 36));

        // Public test seed. Use a continuous stream per template, including
        // across odd-width rows, without cycling rows or preloading a trace.
        constexpr uint8_t seed[] = {0x81, 0x86, 0x97, 0xa0, 0x33, 0xc7, 0xd8, 0x5a,
                                    0x83, 0xb8, 0x5e, 0x41, 0xe2, 0xdd, 0xfd, 0x9b};
        uint8_t iv[16]{};
        put(iv, htobe64(300 + k));
        if (!stream || !EVP_EncryptInit_ex(stream.get(), EVP_aes_128_ctr(), nullptr, seed, iv)) {
            std::fprintf(stderr, "Cannot initialize the random stream\n");
            std::exit(1);
        }
    }

    void prepare(uint32_t sequence, uint64_t stamp) {
        auto* h = bytes.data();
        put(h + 8, sequence);
        put(h + 24, htonl(stamp / 1000000000));
        put(h + 28, htonl(sequence));
        put(h + 40, htobe64(stamp));
        static const uint8_t zeros[8160 * 8]{};
        const int size = bytes.size() - 48;
        int written = 0;
        if (!EVP_EncryptUpdate(stream.get(), h + 48, &written, zeros, size) || written != size) {
            std::fprintf(stderr, "Cannot generate payload\n");
            std::exit(1);
        }
        // Start at a random UInt64, then add 64..131135 octets on active
        // ticks. Cycle activity probabilities 1/64, 1/8, 1/2 and 1 across
        // pairs of fields. Each field draws separately, even after a drop.
        constexpr unsigned masks[] = {63, 7, 1, 0};
        for (size_t i = 0; i < counters.size(); ++i) {
            auto* word = h + 48 + 8 * i;
            uint64_t draw;
            std::memcpy(&draw, word, sizeof(draw));
            draw = be64toh(draw);
            const bool active = ((draw >> 17) & masks[(i / 2) % 4]) == 0;
            const uint64_t increment = active ? 64 + (draw & 0x1ffff) : 0;
            counters[i] = stamp == epoch ? draw : counters[i] + increment;
            put(word, htobe64(counters[i]));
        }
    }
};

uint64_t now_ns() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

struct Lane {
    Packet packets[2];
    std::vector<uint64_t> sent;
    std::vector<uint8_t> accepted;
    uint64_t end = 0;

    Lane(unsigned first, uint32_t port, unsigned ticks, bool random_u64)
        : packets{{first, port, random_u64}, {first + 1, port, random_u64}},
          sent(ticks), accepted(ticks) {}

    void run(int fd, unsigned hz, uint64_t start, bool shared_domain) {
        mmsghdr msgs[2]{};
        iovec parts[2];
        for (unsigned i = 0; i < 2; ++i) {
            auto& data = packets[i].bytes;
            parts[i] = {data.data(), data.size()};
            msgs[i].msg_hdr.msg_iov = &parts[i];
            msgs[i].msg_hdr.msg_iovlen = 1;
        }
        for (unsigned tick = 0; tick < sent.size(); ++tick) {
            const auto stamp = epoch + tick * interval;
            // Templates 302/303 share a domain, sequence and ordered send lane.
            for (unsigned i = 0; i < 2; ++i)
                packets[i].prepare(shared_domain ? 2 * tick + i : tick, stamp);
            const auto deadline = start + 1000000000ULL * tick / hz;
            if (now_ns() + 60000 < deadline) {
                const auto wake = deadline - 35000;
                timespec t{time_t(wake / 1000000000), long(wake % 1000000000)};
                clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, nullptr);
            }
            while (now_ns() < deadline) {}
            sent[tick] = now_ns();
            int n;
            do { n = sendmmsg(fd, msgs, 2, MSG_DONTWAIT); } while (n < 0 && errno == EINTR);
            if (n < 0 && (errno == EAGAIN || errno == ENOBUFS)) n = 0;
            if (n < 0) { std::perror("sendmmsg"); std::exit(1); }
            // No feedback or retries. A short send accepted only the prefix.
            accepted[tick] = (1U << n) - 1;
        }
        end = now_ns();
    }
};

bool number(const char* s, unsigned& value) {
    const auto end = s + std::strlen(s);
    const auto parsed = std::from_chars(s, end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end && value != 0;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--templates") == 0) return templates();
    const bool random_u64 = argc > 1 && std::strcmp(argv[1], "--random-u64") == 0;
    if (random_u64) { --argc; ++argv; }
    unsigned src, dst, ticks, hz = 10000;
    if (argc < 4 || argc > 6 || !number(argv[1], src) || !number(argv[2], dst) || src == dst ||
        !number(argv[3], ticks) || ticks > 6000000 || (argc > 4 && !number(argv[4], hz))) {
        std::fprintf(stderr, "usage: ipfix_sender --templates | [--random-u64] SRC_ID DST_ID TICKS [SEND_HZ [JOURNAL]]\n");
        return 2;
    }
    const int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_USERSOCK);
    sockaddr_nl local{AF_NETLINK, 0, src, 0}, peer{AF_NETLINK, 0, dst, 0};
    if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) ||
        connect(fd, reinterpret_cast<sockaddr*>(&peer), sizeof(peer))) {
        std::perror("NETLINK_USERSOCK");
        return 1;
    }
    FILE* journal = argc == 6 ? std::fopen(argv[5], "wbx") : nullptr;
    if (argc == 6 && !journal) { std::perror("journal"); return 1; }
    Lane a(0, src, ticks, random_u64), b(2, src, ticks, random_u64);
    const auto start = now_ns() + 20000000;
    std::thread other(&Lane::run, &b, fd, hz, start, true);
    a.run(fd, hz, start, false);
    other.join();
    close(fd);

    // All accounting and optional file I/O happen outside the send interval.
    // Journal per tick: two little-endian monotonic ns stamps, then a byte
    // whose bit k means the kernel accepted the datagram for template 300+k.
    unsigned rejected = 0;
    uint64_t lost = 0;
    for (unsigned t = 0; t < ticks; ++t) {
        const uint8_t mask = a.accepted[t] | (b.accepted[t] << 2);
        for (unsigned k = 0; k < 4; ++k) {
            if (!(mask & (1U << k))) {
                ++rejected;
                lost += widths[k];
            }
        }
        if (journal) {
            const uint64_t times[] = {htole64(a.sent[t]), htole64(b.sent[t])};
            if (std::fwrite(times, sizeof(times), 1, journal) != 1 || std::fputc(mask, journal) == EOF)
                return 1;
        }
    }
    if (journal && std::fclose(journal)) return 1;
    const auto offered = uint64_t(fields) * ticks;
    std::printf("ticks=%u counters=%llu datagrams=%u rejected=%u submitted_points=%llu "
                "rejected_points=%llu start_ns=%llu end_ns=%llu\n",
                ticks, 1ULL * offered, 4 * ticks - rejected, rejected, 1ULL * (offered - lost),
                1ULL * lost, 1ULL * std::min(a.sent[0], b.sent[0]), 1ULL * std::max(a.end, b.end));
    return rejected ? 6 : 0;
}
