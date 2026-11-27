#include "scheduler.hpp"

#include <algorithm>
#include <csignal>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>

namespace {
constexpr std::uint32_t max_attempts = 3;
constexpr int max_restarts = 16;
}

Scheduler::Scheduler(const TileSink& store, const EventSink& emit, const FailureSink& fail,
                     std::chrono::milliseconds delay)
    : store_(store), emit_(emit), fail_(fail), pool_(delay) {
    for (const auto& worker : pool_.workers()) {
        emit_({EventKind::worker_ready, worker.pid, std::nullopt});
    }
}

std::deque<TileHeader>& Scheduler::queue(Priority priority) {
    return priority == Priority::high ? high_ : normal_;
}

void Scheduler::submit(std::uint32_t id, const Image& input, Operation operation, Priority priority) {
    const auto tiles = split_tiles(input, id, operation);
    if (!jobs_.emplace(id, Job{input, priority, std::vector<bool>(tiles.size(), false),
                               tiles.size()}).second) {
        throw std::logic_error("duplicate scheduler job ID");
    }
    auto& ready = queue(priority);
    ready.insert(ready.end(), tiles.begin(), tiles.end());
    emit_({EventKind::job_queued, 0, std::nullopt, id});
}

void Scheduler::fail(std::uint32_t id, const std::string& detail) {
    jobs_.erase(id);
    for (auto* ready : {&high_, &normal_}) {
        ready->erase(std::remove_if(ready->begin(), ready->end(),
                    [id](const TileHeader& tile) { return tile.job_id == id; }), ready->end());
    }
    fail_(id, detail);
}

void Scheduler::recover(Worker& worker) {
    const auto pid = worker.pid;
    auto failed = worker.current;
    const int status = pool_.reap(worker);
    emit_({EventKind::worker_exit, pid, failed, 0, WIFSIGNALED(status) ? WTERMSIG(status) : 0,
           WIFEXITED(status) ? WEXITSTATUS(status) : -1});
    if (failed) {
        const auto job = jobs_.find(failed->job_id);
        if (job != jobs_.end() && !job->second.committed[failed->tile_id]) {
            if (failed->attempt_id >= max_attempts) {
                fail(failed->job_id, "tile exceeded its retry limit");
            } else {
                ++failed->attempt_id;
                queue(job->second.priority).push_back(*failed);
                emit_({EventKind::requeue, pid, failed});
            }
        }
    }
    if (++consecutive_restarts_ > max_restarts) {
        throw std::runtime_error("worker restart limit exceeded");
    }
    pool_.start(worker);
    emit_({EventKind::worker_ready, worker.pid, std::nullopt});
}

void Scheduler::dispatch(const std::function<void()>& after_dispatch) {
    for (auto& worker : pool_.workers()) {
        while (!worker.current && (!high_.empty() || !normal_.empty())) {
            auto& ready = high_.empty() ? normal_ : high_;
            const auto tile = ready.front();
            if (!pool_.dispatch(worker, extract_tile(jobs_.at(tile.job_id).image, tile))) {
                recover(worker);
                continue;
            }
            ready.pop_front();
            ++dispatched_;
            emit_({EventKind::dispatch, worker.pid, tile});
            if (after_dispatch) {
                after_dispatch();
            }
        }
    }
}

void Scheduler::receive(int timeout_ms) {
    auto* worker = pool_.wait_ready(timeout_ms);
    if (!worker) {
        return;
    }
    const auto result = pool_.collect(*worker);
    if (!result) {
        recover(*worker);
        return;
    }
    const auto& tile = result->header;
    const auto job = jobs_.find(tile.job_id);
    if (!worker->current || !same_task(*worker->current, tile)) {
        emit_({EventKind::rejected, worker->pid, tile});
        return;
    }
    worker->current.reset();
    if (job == jobs_.end() || job->second.committed[tile.tile_id]) {
        emit_({EventKind::rejected, worker->pid, tile});
        return;
    }
    try {
        store_(*result);
    } catch (const std::exception& error) {
        fail(tile.job_id, error.what());
        return;
    }
    consecutive_restarts_ = 0;
    job->second.committed[tile.tile_id] = true;
    emit_({EventKind::commit, worker->pid, tile});
    if (--job->second.remaining == 0) {
        jobs_.erase(job);
    }
}

bool Scheduler::busy() const {
    for (const auto& worker : pool_.workers()) {
        if (worker.current) {
            return true;
        }
    }
    return false;
}

bool Scheduler::terminate(pid_t pid, std::uint32_t job, std::uint32_t tile, std::uint32_t attempt) {
    for (const auto& worker : pool_.workers()) {
        if (worker.pid == pid && worker.current && worker.current->job_id == job &&
            worker.current->tile_id == tile && worker.current->attempt_id == attempt) {
            return kill(pid, SIGKILL) == 0;
        }
    }
    return false;
}
