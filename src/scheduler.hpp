#pragma once

#include "job.hpp"
#include "worker_pool.hpp"

#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

enum class Policy { preemptive, strict_priority, fifo, aging, sjf, predictable_wfq };

inline const char* policy_to_string(Policy p) {
    switch (p) {
    case Policy::strict_priority: return "strict_priority";
    case Policy::preemptive: return "preemptive";
    case Policy::fifo: return "fifo";
    case Policy::aging: return "aging";
    case Policy::sjf: return "sjf";
    case Policy::predictable_wfq: return "predictable_wfq";
    }
    return "strict_priority";
}

struct BenchmarkEvent {
    EventKind kind;
    pid_t pid;
    TileHeader tile;
    double time_ms;
};
struct BenchmarkJob {
    std::uint32_t id;
    double planned_ms, admitted_ms, first_ms, finish_ms, initial_eta_ms;
};
struct BenchmarkRun {
    std::vector<BenchmarkEvent> events;
    std::vector<BenchmarkJob> jobs;
    bool serial_match = false;
};
struct PolicyBenchmarkRow {
    Policy policy;
    double high_avg_wait_ms;
    double normal_avg_turnaround_ms;
    double makespan_ms;
    std::size_t aging_promotions;
    std::vector<BenchmarkRun> runs;
};

struct SpeedupPoint {
    std::size_t workers = 1;
    double elapsed_ms = 0.0;
    double speedup = 1.0;
    double efficiency = 1.0;
    std::uint64_t ipc_bytes = 0;
    std::size_t tiles = 0;
    bool serial_match = true;
};

struct SpeedupBenchmarkReport {
    std::string os_info;
    unsigned cpu_cores = 1;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::size_t rounds = 1;
    Operation operation = Operation::sobel;
    std::vector<SpeedupPoint> points;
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
    void set_policy(Policy policy);
    std::size_t slots() const { return slots_; }
    Policy policy() const { return policy_; }
    void resize_pool(std::size_t count);
    void configure_research(bool semantic_checks, bool speculation, int threshold_ms, int high_weight);
    bool inject_slow(pid_t pid, std::uint32_t job, std::uint32_t tile, std::uint32_t attempt);
    double predicted_remaining_ms(std::uint32_t id) const;
    std::string research_json() const;
    std::size_t timing_samples() const;
    std::size_t prediction_samples(std::uint32_t id) const;
    std::size_t observed_commit_count(std::uint32_t id) const;


    const auto& workers() const { return pool_.workers(); }
    const auto& high_queue() const { return high_; }
    const auto& normal_queue() const { return normal_; }
    std::size_t dispatched() const { return dispatched_; }
    bool empty() const { return jobs_.empty(); }

    static std::vector<PolicyBenchmarkRow> benchmark_policies(std::size_t workers);
    static SpeedupBenchmarkReport benchmark_speedup(Operation op, std::uint32_t width = 384,
                                                    std::uint32_t height = 256, std::size_t rounds = 3);

private:
    struct Job {
        const Image& image;
        Priority priority;
        std::vector<bool> committed;
        std::size_t remaining;
        bool paused = false;
        Operation operation = Operation::invert;
        std::vector<std::uint32_t> attempts;
        std::vector<unsigned> failures;
        std::vector<bool> speculated;
        std::optional<Image> reference;

    };

    std::deque<TileHeader>& queue(Priority priority);
    std::optional<TileHeader> pop_next_tile(std::string& reason);
    void recover(Worker& worker);
    void retry(const TileHeader& tile, pid_t pid);
    bool active_copy(const TileHeader& tile) const;
    void dispatch_speculation();
    double estimated_cost(const TileHeader& tile) const;

    void fail(std::uint32_t id, const std::string& detail);

    TileSink store_;
    EventSink emit_;
    FailureSink fail_;
    std::chrono::milliseconds delay_;
    bool delay_overridden_ = false;
    Policy policy_ = Policy::strict_priority;
    std::size_t normal_wait_ticks_ = 0;
    void balance_preemption();
    std::size_t slots_ = worker_count;
    WorkerPool pool_;
    std::map<std::uint32_t, Job> jobs_;
    std::deque<TileHeader> high_, normal_;
    std::size_t dispatched_ = 0;
    int consecutive_restarts_ = 0;
    bool semantic_checks_ = true;
    bool speculation_ = false;
    int speculation_threshold_ms_ = 200;
    int high_weight_ = 3;
    double virtual_finish_[2] = {0, 0};
    struct Timing { double total_ms = 0; double pixels = 0; std::size_t samples = 0; };
    std::map<Operation, Timing> timings_;
    std::size_t semantic_checks_count_ = 0, semantic_violations_ = 0;
    std::size_t speculative_dispatches_ = 0, duplicates_ = 0;
    double duplicate_work_ms_ = 0;
    double semantic_check_ms_ = 0;
    std::map<pid_t, TileHeader> observed_assignments_;
    std::set<std::pair<std::uint32_t, std::uint32_t>> observed_commits_;
    double store_total_ms_ = 0;
    std::size_t store_count_ = 0;
    std::set<std::pair<std::uint32_t, std::uint32_t>> races_;

};
