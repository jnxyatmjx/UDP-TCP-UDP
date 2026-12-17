#pragma once
#include "config.hpp"
#include "journal.hpp"
#include <atomic>
#include <deque>
#include <iostream>
#include <mutex>
#include <thread>

namespace relay {
using Task=asio::awaitable<void>;
using namespace std::chrono_literals;
// Some EL7 toolchains lack syncstream; keep whole log lines serialized.
inline void note(const std::string& s){
    static std::mutex mutex;
    const std::lock_guard<std::mutex> lock(mutex);
    std::cerr<<s<<'\n';
}
[[noreturn]] inline void fatal(const std::string& s){note("FATAL "+s);std::_Exit(2);}
struct Metrics {
    std::atomic<uint64_t> captured{}, dropped{}, kernel_drops{}, raw{}, compressed{}, wire_bytes{}, published{}, reconnects{};
};
// All wait/cancel operations run on the timer's single-threaded executor.
struct Wake {
    asio::steady_timer timer;
    explicit Wake(asio::io_context& io):timer(io){}
    void notify(){timer.cancel();}
    Task wait(){timer.expires_at(Clock::time_point::max());asio::error_code ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable,ec));}
};
void run_source(asio::io_context&,const Config&,Journal&,Metrics&);
void run_receiver(asio::io_context&,const Config&,Journal&,Metrics&);
Task send_loop(asio::io_context&,const Config&,Journal&,Metrics&,Wake&);
Task receive_loop(asio::io_context&,const Config&,Journal&,Metrics&,std::function<void()>);
}
