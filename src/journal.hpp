#pragma once
#include "protocol.hpp"
#include <filesystem>
#include <map>
#include <mutex>
#include <condition_variable>
#include <optional>

namespace relay {
struct Fd {
    int fd=-1;
    explicit Fd(int value);
    Fd()=default;
    ~Fd();
    Fd(const Fd&)=delete;
    Fd& operator=(const Fd&)=delete;
    Fd(Fd&& other) noexcept;
    Fd& operator=(Fd&& other) noexcept;
};
class Journal {
    struct Batch { uint64_t segment,offset; uint32_t count,length; };
    std::filesystem::path dir_;
    Fd lock_, writer_;
    std::map<uint64_t,Batch> index_;
    std::map<uint64_t,std::filesystem::path> segments_;
    uint64_t end_=0, mark_=0, size_=0;
    mutable std::mutex mutex_;
    std::chrono::seconds retention_;
    Clock::time_point last_gc_{};
    void sync_directory();
    void atomic_save(const char* file, View content);
    void open_segment(uint64_t first);
    void scan(uint64_t first,bool last);
    void collect();
    void save_mark(uint64_t value);
public:
    Journal(std::filesystem::path dir,const std::string& identity,std::chrono::seconds retention);
    uint64_t end() const;
    uint64_t mark() const;
    uint64_t first() const;
    void checkpoint(uint64_t value);
    void resume_from(uint64_t value);
    uint64_t oldest_pending_ms() const;
    void append(uint64_t first,std::span<const Record> records);
    std::vector<Record> read(uint64_t first,size_t target) const;
};
}
