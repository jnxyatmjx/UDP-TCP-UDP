#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>
#include <zstd.h>

namespace relay {
using Bytes = std::vector<uint8_t>;
using View = std::span<const uint8_t>;
using Clock = std::chrono::steady_clock;
constexpr size_t header_size = 32, max_body = 128 * 1024, max_count = 4096, max_udp = 65507;
enum Type : uint8_t { hello = 1, resume, data, ack };
inline uint64_t wall_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
// Local receipt time is journal metadata. It never enters the v2 wire payload.
struct Record { uint16_t route; Bytes payload; uint64_t received_ns=0; };
struct Header {
    Type type; uint8_t codec; uint64_t seq; uint32_t count, raw, wire, crc;
};
struct Frame { Header h; Bytes body; }; // body always decoded
void require(bool ok, const std::string& message);
uint64_t get(View bytes, size_t pos, size_t width);
void put(Bytes& bytes, uint64_t value, size_t width);
uint32_t checksum(View prefix, View raw);
Header parse_header(View bytes);
Bytes pack(Type type, uint64_t seq, uint32_t count, View raw, View wire, uint8_t codec = 0);
Frame unpack(View header, View wire, ZSTD_DCtx* decoder);
Bytes records_body(std::span<const Record> records);
std::vector<Record> parse_records(const Frame& frame);

class Encoder {
    ZSTD_CCtx* context_;
    struct Stats { double saving = .25, cost_ns = 0; uint64_t attempts = 0; };
    std::array<Stats, 4> stats_{};
    double bps_, decode_ns_byte_;
public:
    Encoder(double bps, double decode_ns_byte);
    ~Encoder();
    Encoder(const Encoder&) = delete;
    Bytes encode(uint64_t seq, std::span<const Record> records, bool compress);
};
}
