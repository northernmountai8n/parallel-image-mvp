#pragma once

#include "job.hpp"
#include "worker_pool.hpp"

#include <deque>
#include <map>
#include <string>
#include <vector>

enum class Policy { strict_priority, fifo, aging, sjf };

inline const char* policy_to_string(Policy p) {
    switch (p) {
    case Policy::strict_priority: return "strict_priority";
    case Policy::fifo: return "fifo";
    case Policy::aging: return "aging";
    case Policy::sjf: return "sjf";
    }
    return "strict_priority";
}

struct PolicyBenchmarkRow {
    Policy policy;
    double high_avg_wait_ms;
    double normal_avg_turnaround_ms;
    double makespan_ms;
    std::size_t aging_promotions;
};

class Scheduler {
public:
    using FailureSink = std::function<void(std::uint32_t, const std::string&)>;

    Scheduler(const TileSink& store, const EventSink& emit, const FailureSink& fail,
              std::chrono::milliseconds delay);
    void submit(std::uint32_t id, const Image& input, Operation operation, Priority priority);
    void submit_partial(std::uint32_t id, const Image& input, Operation operation, Priority priority,
                        const std::vector<bool>& already_committed);
    void dispatch(const std::function<void()>& after_dispatch = {});
    void receive(int timeout_ms);
    void check_watchdog();
    bool busy() const;
    bool terminate(pid_t pid, std::uint32_t job, std::uint32_t tile, std::uint32_t attempt);
    bool hang_worker(pid_t pid, std::uint32_t job, std::uint32_t tile, std::uint32_t attempt);
    bool inject_rejected(pid_t pid, std::uint32_t job, std::uint32_t tile, std::uint32_t attempt);

    std::size_t boost_priority(std::uint32_t id);
    bool set_paused(std::uint32_t id, bool paused);
    bool cancel(std::uint32_t id);

    void set_delay(std::chrono::milliseconds delay);
    std::chrono::milliseconds delay() const { return delay_; }
    void set_policy(Policy policy) { policy_ = policy; }
    Policy policy() const { return policy_; }
    void resize_pool(std::size_t count);

    const auto& workers() const { return pool_.workers(); }
    const auto& high_queue() const { return high_; }
    const auto& normal_queue() const { return normal_; }
    std::size_t dispatched() const { return dispatched_; }
    bool empty() const { return jobs_.empty(); }

    static std::vector<PolicyBenchmarkRow> benchmark_policies(std::size_t workers);

private:
    struct Job {
        const Image& image;
        Priority priority;
        std::vector<bool> committed;
        std::size_t remaining;
        bool paused = false;
    };

    std::deque<TileHeader>& queue(Priority priority);
    std::optional<TileHeader> pop_next_tile();
    void recover(Worker& worker);
    void fail(std::uint32_t id, const std::string& detail);

    TileSink store_;
    EventSink emit_;
    FailureSink fail_;
    std::chrono::milliseconds delay_;
    bool delay_overridden_ = false;
    Policy policy_ = Policy::strict_priority;
    std::size_t normal_wait_ticks_ = 0;
    WorkerPool pool_;
    std::map<std::uint32_t, Job> jobs_;
    std::deque<TileHeader> high_, normal_;
    std::size_t dispatched_ = 0;
    int consecutive_restarts_ = 0;
};
