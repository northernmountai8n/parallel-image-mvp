#pragma once

#include "job.hpp"
#include "worker_pool.hpp"

#include <deque>
#include <map>

class Scheduler {
public:
    using FailureSink = std::function<void(std::uint32_t, const std::string&)>;

    Scheduler(const TileSink& store, const EventSink& emit, const FailureSink& fail,
              std::chrono::milliseconds delay);
    void submit(std::uint32_t id, const Image& input, Operation operation, Priority priority);
    void dispatch(const std::function<void()>& after_dispatch = {});
    void receive(int timeout_ms);
    bool busy() const;
    bool terminate(pid_t pid, std::uint32_t job, std::uint32_t tile, std::uint32_t attempt);

    const auto& workers() { return pool_.workers(); }
    const auto& high_queue() const { return high_; }
    const auto& normal_queue() const { return normal_; }
    std::size_t dispatched() const { return dispatched_; }
    bool empty() const { return jobs_.empty(); }

private:
    struct Job {
        const Image& image;
        Priority priority;
        std::vector<bool> committed;
        std::size_t remaining;
    };

    std::deque<TileHeader>& queue(Priority priority);
    void recover(Worker& worker);
    void fail(std::uint32_t id, const std::string& detail);

    TileSink store_;
    EventSink emit_;
    FailureSink fail_;
    WorkerPool pool_;
    std::map<std::uint32_t, Job> jobs_;
    std::deque<TileHeader> high_, normal_;
    std::size_t dispatched_ = 0;
    int consecutive_restarts_ = 0;
};
