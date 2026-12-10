#pragma once
#include "protocol.hpp"
#include <asio.hpp>
#include <filesystem>
#include <map>

namespace relay {
using udp=asio::ip::udp;
using tcp=asio::ip::tcp;
struct Route {
    uint16_t id;
    asio::ip::address_v4 in_if, in_group, out_if, out_group;
    uint16_t in_port, out_port, source_port;
    unsigned ttl;
    std::string source_filter;
};
struct Config {
    uint8_t line=0;
    Bytes epoch;
    uint64_t map_version=0;
    tcp::endpoint endpoint;
    std::filesystem::path dir;
    size_t queue_bytes=64u<<20, window=1u<<20, target=8u<<10;
    unsigned retention=3600;
    double bps=5000000, decode_ns_byte=3;
    bool compress=true;
    std::map<uint16_t,Route> routes;
    std::string identity;
    Bytes greeting() const;
};
Config load_config(const std::filesystem::path&,bool source);
}
