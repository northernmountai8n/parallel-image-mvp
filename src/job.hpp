#pragma once

#include "image.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

enum class Priority { normal, high };
enum class EventKind { worker_ready, job_queued, dispatch, commit, worker_exit, preempt, resume, requeue, rejected, speculation_started, duplicate_discarded, semantic_violation };

struct QueueHeadSnapshot {
    std::uint32_t job_id = 0;
    std::uint32_t tile_id = 0;
    std::uint32_t attempt_id = 0;
};

struct DispatchDecision {
    std::string policy;
    std::optional<QueueHeadSnapshot> high_head;
    std::optional<QueueHeadSnapshot> normal_head;
    std::size_t high_len = 0;
    std::size_t normal_len = 0;
    std::vector<pid_t> idle_pids;
    std::string reason;
};

struct JobEvent {
    EventKind kind;
    pid_t pid = 0;
    std::optional<TileHeader> tile = std::nullopt;
    std::uint32_t job_id = 0;
    int signal = 0;
    int exit_code = -1;
    std::optional<DispatchDecision> decision = std::nullopt;
    const char* rule = "";
};

struct JobRequest {
    const Image& input;
    Operation operation;
    Priority priority = Priority::normal;
    // The CLI uses this to submit a job while the pool is busy.
    std::size_t admit_after_dispatches = 0;
};

// The sink throws on a failed write. A commit event is emitted only after success.
using TileSink = std::function<void(const Tile&)>;
using EventSink = std::function<void(const JobEvent&)>;

void run_jobs(const std::vector<JobRequest>& requests, const TileSink& store_tile,
              const EventSink& emit, std::chrono::milliseconds delay = {},
              std::uint32_t first_job_id = 1);
