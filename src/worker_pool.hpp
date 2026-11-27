#pragma once

#include "protocol.hpp"

#include <array>
#include <chrono>
#include <optional>
#include <sys/types.h>

struct Worker {
    pid_t pid = -1;
    int fd = -1;
    std::optional<TileHeader> current;
};

class WorkerPool {
public:
    explicit WorkerPool(std::chrono::milliseconds delay);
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

private:
    void cleanup() noexcept;
    std::chrono::milliseconds delay_;
    std::array<Worker, worker_count> workers_{};
};

int worker_process_main(std::chrono::milliseconds delay);
