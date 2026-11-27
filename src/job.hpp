#pragma once

#include "image.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <sys/types.h>

enum class Priority { normal, high };
enum class EventKind { worker_ready, job_queued, dispatch, commit, worker_exit, requeue, rejected };

struct JobEvent {
    EventKind kind;
    pid_t pid = 0;
    std::optional<TileHeader> tile;
    std::uint32_t job_id = 0;
    int signal = 0;
    int exit_code = -1;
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
