#include "job.hpp"
#include "scheduler.hpp"

#include <limits>
#include <stdexcept>

void run_jobs(const std::vector<JobRequest>& requests, const TileSink& store_tile,
              const EventSink& emit, std::chrono::milliseconds delay,
              std::uint32_t first_job_id) {
    if (first_job_id == 0 || requests.size() >
            std::numeric_limits<std::uint32_t>::max() - first_job_id + 1ULL) {
        throw std::runtime_error("job ID range exhausted");
    }
    Scheduler scheduler(store_tile, emit, [](std::uint32_t, const std::string& detail) {
        throw std::runtime_error(detail);
    }, delay);
    std::vector<bool> admitted(requests.size(), false);
    std::size_t remaining = requests.size();
    auto admit_ready_jobs = [&] {
        for (std::size_t i = 0; i < requests.size(); ++i) {
            const auto& request = requests[i];
            if (!admitted[i] && request.admit_after_dispatches <= scheduler.dispatched()) {
                scheduler.submit(first_job_id + static_cast<std::uint32_t>(i), request.input,
                                 request.operation, request.priority);
                admitted[i] = true;
                --remaining;
            }
        }
    };
    admit_ready_jobs();
    while (remaining || !scheduler.empty()) {
        scheduler.dispatch(admit_ready_jobs);
        if (!scheduler.busy()) {
            throw std::runtime_error("cannot admit remaining jobs without more dispatches");
        }
        scheduler.receive(-1);
    }
}
