#pragma once

#include "protocol.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

struct ProcStats {
    std::uint64_t rss_kb = 0;
    char state = 'S';
};

struct Worker {
    pid_t pid = -1;
    int fd = -1;
    std::optional<TileHeader> current;
    std::chrono::steady_clock::time_point dispatch_time{};
    std::size_t tiles_completed = 0;
    std::uint64_t ipc_bytes = 0;
    bool hung = false;
    bool suspended = false;
    std::chrono::steady_clock::time_point stopped_at{};
};

class WorkerPool {
public:
    explicit WorkerPool(std::chrono::milliseconds delay, std::size_t count = worker_count);
    ~WorkerPool();
    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    auto& workers() { return workers_; }
    const auto& workers() const { return workers_; }
    bool dispatch(Worker& worker, const Tile& tile);
    Worker* wait_ready(int timeout_ms);
    std::optional<Tile> collect(const Worker& worker);
    int reap(Worker& worker);
    void start(Worker& worker);
    std::vector<pid_t> resize(std::size_t target_count);

private:
    void cleanup() noexcept;
    std::chrono::milliseconds delay_;
    std::vector<Worker> workers_;
};

ProcStats read_proc_stats(pid_t pid);
int worker_process_main(std::chrono::milliseconds delay);
