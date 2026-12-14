#include "scheduler.hpp"

#include <algorithm>
#include <csignal>
#include <limits>
#include <poll.h>
#include <cerrno>
#include <cmath>
#include <sstream>
#include <stdexcept>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {
constexpr int max_restarts = 16;
constexpr std::size_t aging_threshold = 4;
}

Scheduler::Scheduler(const TileSink& store, const EventSink& emit, const FailureSink& fail,
                     std::chrono::milliseconds delay)
    : store_(store), emit_(emit), fail_(fail), delay_(delay), pool_(delay) {
    for (const auto& worker : pool_.workers()) {
        emit_({EventKind::worker_ready, worker.pid, std::nullopt});
    }
}

std::deque<TileHeader>& Scheduler::queue(Priority priority) {
    return priority == Priority::high ? high_ : normal_;
}

void Scheduler::submit(std::uint32_t id, const Image& input, Operation operation, Priority priority) {
    submit_partial(id, input, operation, priority, {});
}

void Scheduler::submit_partial(std::uint32_t id, const Image& input, Operation operation, Priority priority,
                               const std::vector<bool>& already_committed) {
    const auto [width, height] = output_dimensions(input, operation);
    const auto tiles = split_tiles({width, height, {}}, id, operation);
    std::vector<bool> committed = already_committed.size() == tiles.size()
        ? already_committed
        : std::vector<bool>(tiles.size(), false);
    std::size_t remaining = 0;
    for (bool done : committed) {
        if (!done) {
            ++remaining;
        }
    }
    if (remaining == 0) {
        return;
    }
    if (!jobs_.emplace(id, Job{input, priority, committed, remaining, false, operation, {}, {}, {}, std::nullopt}).second) {
        throw std::logic_error("duplicate scheduler job ID");
    }
    for (auto it = observed_commits_.begin(); it != observed_commits_.end();) {
        if (it->first == id) it = observed_commits_.erase(it); else ++it;
    }
    for (std::size_t i = 0; i < committed.size(); ++i)
        if (committed[i]) observed_commits_.insert({id, static_cast<std::uint32_t>(i)});
    auto& tracked = jobs_.at(id);
    tracked.operation = operation;
    tracked.attempts.assign(tiles.size(), 1);
    tracked.failures.assign(tiles.size(), 0);
    tracked.speculated.assign(tiles.size(), false);
    auto& ready = queue(priority);
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        if (!committed[i]) {
            ready.push_back(tiles[i]);
        }
    }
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

std::size_t Scheduler::boost_priority(std::uint32_t id) {
    const auto it = jobs_.find(id);
    if (it == jobs_.end() || it->second.priority == Priority::high) {
        return 0;
    }
    it->second.priority = Priority::high;
    std::size_t moved = 0;
    std::deque<TileHeader> remaining_normal;
    for (const auto& tile : normal_) {
        if (tile.job_id == id) {
            high_.push_back(tile);
            ++moved;
        } else {
            remaining_normal.push_back(tile);
        }
    }
    normal_ = std::move(remaining_normal);
    return moved;
}

bool Scheduler::set_paused(std::uint32_t id, bool paused) {
    const auto it = jobs_.find(id);
    if (it == jobs_.end()) {
        return false;
    }
    it->second.paused = paused;
    return true;
}

bool Scheduler::cancel(std::uint32_t id) {
    const auto it = jobs_.find(id);
    if (it == jobs_.end()) {
        return false;
    }
    jobs_.erase(it);
    for (auto* ready : {&high_, &normal_}) {
        ready->erase(std::remove_if(ready->begin(), ready->end(),
                    [id](const TileHeader& tile) { return tile.job_id == id; }), ready->end());
    }
    return true;
}

void Scheduler::set_delay(std::chrono::milliseconds delay) {
    if (delay_ != delay) timings_.clear();
    delay_ = delay;
    delay_overridden_ = true;
}

void Scheduler::resize_pool(std::size_t count) {
    if (count == slots_ && policy_ == Policy::preemptive) return;
    if (policy_ == Policy::preemptive && busy())
        throw std::invalid_argument("Resize only while preemptive pool is idle");
    const auto spawned = pool_.resize(count);
    slots_ = pool_.workers().size();
    for (pid_t pid : spawned) {
        emit_({EventKind::worker_ready, pid, std::nullopt});
    }
}

void Scheduler::recover(Worker& worker) {
    const auto pid = worker.pid;
    observed_assignments_.erase(pid);
    auto failed = worker.current;
    const int status = pool_.reap(worker);
    emit_({EventKind::worker_exit, pid, failed, 0, WIFSIGNALED(status) ? WTERMSIG(status) : 0,
           WIFEXITED(status) ? WEXITSTATUS(status) : -1});
    if (failed) retry(*failed, pid);
    if (++consecutive_restarts_ > max_restarts) {
        throw std::runtime_error("worker restart limit exceeded");
    }
    pool_.start(worker);
    emit_({EventKind::worker_ready, worker.pid, std::nullopt});
}

std::optional<TileHeader> Scheduler::pop_next_tile(std::string& reason) {
    auto is_runnable = [&](const TileHeader& t) {
        const auto it = jobs_.find(t.job_id);
        return it != jobs_.end() && !it->second.paused;
    };
    auto pop_first_runnable = [&](std::deque<TileHeader>& q) -> std::optional<TileHeader> {
        for (auto it = q.begin(); it != q.end(); ++it) {
            if (is_runnable(*it)) {
                TileHeader chosen = *it;
                q.erase(it);
                return chosen;
            }
        }
        return std::nullopt;
    };

    if (policy_ == Policy::strict_priority || policy_ == Policy::preemptive) {
        if (auto t = pop_first_runnable(high_)) {
            reason = t->attempt_id > 1
                ? "高优队列非空，严格优先级优先派发故障重试块 (Attempt #" + std::to_string(t->attempt_id) + ")"
                : "高优队列非空，严格双优先级优先从高优队头取块";
            return t;
        }
        if (auto t = pop_first_runnable(normal_)) {
            reason = t->attempt_id > 1
                ? "高优队列为空，从普通队列派发故障重试块 (Attempt #" + std::to_string(t->attempt_id) + ")"
                : "高优队列为空，按 FIFO 从普通队头取块";
            return t;
        }
        return std::nullopt;
    }

    if (policy_ == Policy::predictable_wfq) {
        const auto h = std::find_if(high_.begin(), high_.end(), is_runnable);
        const auto n = std::find_if(normal_.begin(), normal_.end(), is_runnable);
        if (h == high_.end() && n == normal_.end()) return std::nullopt;
        const double hf = h == high_.end() ? std::numeric_limits<double>::infinity()
            : virtual_finish_[0] + estimated_cost(*h) / high_weight_;
        const double nf = n == normal_.end() ? std::numeric_limits<double>::infinity()
            : virtual_finish_[1] + estimated_cost(*n);
        const bool one_queue = h == high_.end() || n == normal_.end();
        const bool high = hf <= nf;
        const auto chosen = high ? h : n;
        TileHeader tile = *chosen;
        (high ? high_ : normal_).erase(chosen);
        virtual_finish_[high ? 0 : 1] = high ? hf : nf;
        if (one_queue) virtual_finish_[0] = virtual_finish_[1] = high ? hf : nf;
        reason = "PCS-inspired WFQ: minimum virtual finish, class weights " + std::to_string(high_weight_) + ":1; tile non-preemptive";
        return tile;
    }

    if (policy_ == Policy::aging) {
        const bool has_normal = std::any_of(normal_.begin(), normal_.end(), is_runnable);
        const bool has_high = std::any_of(high_.begin(), high_.end(), is_runnable);
        if (has_normal && (!has_high || normal_wait_ticks_ >= aging_threshold)) {
            const bool promoted = has_high && normal_wait_ticks_ >= aging_threshold;
            normal_wait_ticks_ = 0;
            if (auto t = pop_first_runnable(normal_)) {
                reason = promoted
                    ? "普通队列等待达到老化阈值(4)，Aging 提权派发普通块防饥饿"
                    : "高优队列为空，Aging 策略从普通队头派发";
                return t;
            }
        }
        if (auto t = pop_first_runnable(high_)) {
            if (has_normal) {
                ++normal_wait_ticks_;
            }
            reason = "Aging 策略优先派发高优块（普通队列等待计数=" + std::to_string(normal_wait_ticks_) + "/4）";
            return t;
        }
        if (auto t = pop_first_runnable(normal_)) {
            reason = "Aging 策略派发普通队头块";
            return t;
        }
        return std::nullopt;
    }

    if (policy_ == Policy::fifo) {
        std::deque<TileHeader>* best_q = nullptr;
        std::size_t best_idx = 0;
        std::uint32_t best_job = std::numeric_limits<std::uint32_t>::max();
        for (auto* q : {&high_, &normal_}) {
            for (std::size_t i = 0; i < q->size(); ++i) {
                if (is_runnable((*q)[i]) && (*q)[i].job_id < best_job) {
                    best_job = (*q)[i].job_id;
                    best_q = q;
                    best_idx = i;
                    break;
                }
            }
        }
        if (best_q) {
            TileHeader chosen = (*best_q)[best_idx];
            best_q->erase(best_q->begin() + static_cast<std::ptrdiff_t>(best_idx));
            reason = "纯 FIFO 策略忽略优先级，按最早提交作业 Job #" + std::to_string(chosen.job_id) + " 派发";
            return chosen;
        }
        return std::nullopt;
    }

    // Policy::sjf — shortest remaining tiles first
    std::deque<TileHeader>* best_q = nullptr;
    std::size_t best_idx = 0;
    std::size_t best_rem = std::numeric_limits<std::size_t>::max();
    for (auto* q : {&high_, &normal_}) {
        for (std::size_t i = 0; i < q->size(); ++i) {
            const auto& t = (*q)[i];
            const auto it = jobs_.find(t.job_id);
            if (it != jobs_.end() && !it->second.paused && it->second.remaining < best_rem) {
                best_rem = it->second.remaining;
                best_q = q;
                best_idx = i;
            }
        }
    }
    if (best_q) {
        TileHeader chosen = (*best_q)[best_idx];
        best_q->erase(best_q->begin() + static_cast<std::ptrdiff_t>(best_idx));
        reason = "SJF 策略选取剩余图块最少的 Job #" + std::to_string(chosen.job_id) +
                 "（剩余 " + std::to_string(best_rem) + " 块）";
        return chosen;
    }
    return std::nullopt;
}

void Scheduler::set_policy(Policy policy) {
    if (policy == Policy::preemptive && speculation_)
        throw std::invalid_argument("Disable speculation before enabling preemption");
    if (policy_ == Policy::preemptive && policy != policy_ && busy())
        throw std::invalid_argument("Wait until all suspended and running tiles finish");
    if (policy_ == Policy::preemptive && !busy()) pool_.resize(slots_);
    policy_ = policy;
}

// Park the actual PID, retaining its socket, stack, tile and attempt number.
// A replacement process takes the released execution slot. Never exceed N
// runnable assignments or N parked assignments.
void Scheduler::balance_preemption() {
    using Clock = std::chrono::steady_clock;
    auto& workers = pool_.workers();
    std::size_t available = slots_, parked = 0, pending = 0;
    for (const auto& tile : high_) {
        if (!jobs_.at(tile.job_id).paused && ++pending == slots_) break;
    }
    for (const auto& w : workers) {
        if (w.suspended) ++parked;
        else if (w.current) --available;
    }
    for (auto& w : workers) {
        if (pending <= available || parked >= slots_) break;
        if (!w.current || w.suspended || w.hung) continue;
        const auto job = jobs_.find(w.current->job_id);
        if (job == jobs_.end() || job->second.priority != Priority::normal) continue;
        pollfd socket{w.fd, POLLIN, 0};
        if (poll(&socket, 1, 0) != 0 || kill(w.pid, SIGSTOP) != 0) continue;
        siginfo_t info{};
        int rc;
        do {
            rc = waitid(P_PID, w.pid, &info, WSTOPPED | WEXITED | WNOWAIT);
        } while (rc < 0 && errno == EINTR);
        // Leave exits for normal socket recovery. A queued result already
        // finished before the stop and must never be labelled preempted.
        if (rc || info.si_code != CLD_STOPPED || poll(&socket, 1, 0) != 0) {
            kill(w.pid, SIGCONT);
            continue;
        }
        w.suspended = true;
        w.stopped_at = Clock::now();
        ++parked;
        ++available;
        emit_({EventKind::preempt, w.pid, *w.current});
    }
    for (auto& w : workers) {
        if (available <= pending) break;
        if (!w.suspended || kill(w.pid, SIGCONT) != 0) continue;
        w.suspended = false;
        w.dispatch_time += Clock::now() - w.stopped_at;
        --parked;
        --available;
        emit_({EventKind::resume, w.pid, *w.current});
    }
    if (workers.size() != slots_ + parked) {
        for (auto pid : pool_.resize(slots_ + parked))
            emit_({EventKind::worker_ready, pid, std::nullopt});
    }
}

void Scheduler::dispatch(const std::function<void()>& after_dispatch) {
    auto is_runnable = [&](const TileHeader& t) {
        const auto it = jobs_.find(t.job_id);
        return it != jobs_.end() && !it->second.paused;
    };
    if (policy_ == Policy::preemptive) balance_preemption();
    auto queue_head = [&](const std::deque<TileHeader>& q) -> std::optional<QueueHeadSnapshot> {
        for (const auto& t : q) {
            if (is_runnable(t)) {
                return QueueHeadSnapshot{t.job_id, t.tile_id, t.attempt_id};
            }
        }
        return std::nullopt;
    };

    for (auto& worker : pool_.workers()) {
        while (!worker.current && (!high_.empty() || !normal_.empty())) {
            DispatchDecision decision{};
            decision.policy = policy_to_string(policy_);
            decision.high_head = queue_head(high_);
            decision.normal_head = queue_head(normal_);
            decision.high_len = high_.size();
            decision.normal_len = normal_.size();
            for (const auto& w : pool_.workers()) {
                if (!w.current) {
                    decision.idle_pids.push_back(w.pid);
                }
            }

            std::string reason;
            auto next = pop_next_tile(reason);
            if (!next) {
                break;
            }
            decision.reason = std::move(reason);
            if (delay_overridden_) {
                next->delay_override_ms = static_cast<std::uint32_t>(delay_.count());
            }
            if (!pool_.dispatch(worker, extract_worker_input(jobs_.at(next->job_id).image, *next))) {
                queue(jobs_.at(next->job_id).priority).push_front(*next);
                recover(worker);
                continue;
            }
            ++dispatched_;
            if (!observed_assignments_.emplace(worker.pid, *next).second)
                throw std::logic_error("semantic rule worker_single_assignment violated");
            emit_({EventKind::dispatch, worker.pid, *next, 0, 0, -1, std::move(decision)});
            if (after_dispatch) {
                after_dispatch();
            }
        }
    }
    if (policy_ != Policy::preemptive) dispatch_speculation();
}

void Scheduler::check_watchdog() {
    const auto now = std::chrono::steady_clock::now();
    for (auto& worker : pool_.workers()) {
        if (!worker.current || !worker.hung) {
            continue;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - worker.dispatch_time);
        if (elapsed.count() >= 1500) {
            kill(worker.pid, SIGKILL);
            worker.hung = false;
        }
    }
}

void Scheduler::receive(int timeout_ms) {
    auto* worker = pool_.wait_ready(timeout_ms);
    if (!worker) {
        return;
    }
    auto result = pool_.collect(*worker);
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
    const auto observed = observed_assignments_.find(worker->pid);
    if (observed == observed_assignments_.end() || !same_task(observed->second, tile))
        throw std::logic_error("semantic rule result_matches_dispatch violated");
    observed_assignments_.erase(observed);
    worker->current.reset();
    worker->ipc_bytes += sizeof(TileHeader) + result->pixels.size();
    if (job == jobs_.end() || job->second.committed[tile.tile_id]) {
        ++duplicates_;
        duplicate_work_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - worker->dispatch_time).count();
        emit_({EventKind::duplicate_discarded, worker->pid, tile});
        return;
    }
    if (semantic_checks_) {
        const auto check_start = std::chrono::steady_clock::now();
        ++semantic_checks_count_;
        if (!job->second.reference) job->second.reference = process_serial(job->second.image, job->second.operation);
        auto core = tile;
        core.halo = 0;
        const auto expected = extract_tile(*job->second.reference, core);
        semantic_check_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - check_start).count();
        if (expected.pixels != result->pixels) {
            ++semantic_violations_;
            emit_({EventKind::semantic_violation, worker->pid, tile, 0, 0, -1, std::nullopt, "pixel_matches_serial"});
            retry(tile, worker->pid);
            return;
        }
    }
    auto& timing = timings_[tile.operation];
    timing.total_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - worker->dispatch_time).count();
    timing.pixels += static_cast<double>(tile.width) * tile.height;
    ++timing.samples;
    const auto store_start = std::chrono::steady_clock::now();
    try {
        store_(*result);
    } catch (const std::exception& error) {
        fail(tile.job_id, error.what());
        return;
    }
    store_total_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - store_start).count();
    ++store_count_;
    consecutive_restarts_ = 0;
    if (!observed_commits_.insert({tile.job_id, tile.tile_id}).second)
        throw std::logic_error("semantic rule unique_durable_commit violated");
    ++worker->tiles_completed;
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
    for (auto& worker : pool_.workers()) {
        if (worker.pid == pid && worker.current && worker.current->job_id == job &&
            worker.current->tile_id == tile && worker.current->attempt_id == attempt) {
            return kill(pid, SIGKILL) == 0;
        }
    }
    return false;
}

bool Scheduler::hang_worker(pid_t pid, std::uint32_t job, std::uint32_t tile, std::uint32_t attempt) {
    for (auto& worker : pool_.workers()) {
        if (worker.pid == pid && worker.current && worker.current->job_id == job &&
            worker.current->tile_id == tile && worker.current->attempt_id == attempt) {
            if (!worker.suspended && kill(pid, SIGSTOP) == 0) {
                worker.hung = true;
                worker.dispatch_time = std::chrono::steady_clock::now();
                return true;
            }
        }
    }
    return false;
}

bool Scheduler::inject_rejected(pid_t pid, std::uint32_t job, std::uint32_t tile, std::uint32_t attempt) {
    for (const auto& worker : pool_.workers()) {
        if (worker.pid == pid && worker.current && worker.current->job_id == job &&
            worker.current->tile_id == tile && worker.current->attempt_id == attempt)
            return kill(pid, SIGUSR1) == 0;
    }
    return false;
}

SpeedupBenchmarkReport Scheduler::benchmark_speedup(Operation op, std::uint32_t width,
                                                    std::uint32_t height, std::size_t rounds) {
    width = std::max<std::uint32_t>(64, std::min<std::uint32_t>(1024, width));
    height = std::max<std::uint32_t>(64, std::min<std::uint32_t>(1024, height));
    rounds = std::max<std::size_t>(1, std::min<std::size_t>(8, rounds));

    SpeedupBenchmarkReport report{};
    utsname uts{};
    if (uname(&uts) == 0) {
        report.os_info = std::string(uts.sysname) + " " + uts.release + " (" + uts.machine + ")";
    } else {
        report.os_info = "Linux";
    }
    report.cpu_cores = std::max(1U, std::thread::hardware_concurrency());
    report.width = width;
    report.height = height;
    report.rounds = rounds;
    report.operation = op;

    // Build deterministic synthetic test image
    Image input{width, height, std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height * rgb_channels)};
    for (std::size_t i = 0; i < input.pixels.size(); ++i) {
        input.pixels[i] = static_cast<std::uint8_t>((i * 37U + (i / 17U) * 13U + 29U) % 256U);
    }
    const Image reference = process_serial(input, op);
    const auto headers = split_tiles(reference, 1, op);

    double baseline_ms = 0.0;
    for (std::size_t wcount : {std::size_t{1}, std::size_t{2}, std::size_t{4}, std::size_t{8}}) {
        WorkerPool pool(std::chrono::milliseconds{0}, wcount);
        Image output{reference.width, reference.height, std::vector<std::uint8_t>(input.pixels.size())};

        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t r = 0; r < rounds; ++r) {
            std::deque<TileHeader> pending(headers.begin(), headers.end());
            std::size_t remaining = pending.size();
            while (remaining > 0) {
                for (auto& worker : pool.workers()) {
                    if (!worker.current && !pending.empty()) {
                        auto h = pending.front();
                        h.delay_override_ms = 0;
                        pending.pop_front();
                        if (!pool.dispatch(worker, extract_worker_input(input, h))) {
                            throw std::runtime_error("benchmark worker dispatch failed");
                        }
                    }
                }
                auto* ready = pool.wait_ready(5000);
                if (!ready) {
                    throw std::runtime_error("benchmark worker timed out");
                }
                const auto res = pool.collect(*ready);
                if (!res) {
                    throw std::runtime_error("benchmark worker exited unexpectedly");
                }
                ready->current.reset();
                ready->ipc_bytes += sizeof(TileHeader) + res->pixels.size();
                if (r + 1 == rounds) {
                    paste_tile(output, *res);
                }
                --remaining;
            }
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (wcount == 1) {
            baseline_ms = std::max(0.01, elapsed_ms);
        }
        std::uint64_t total_ipc = 0;
        for (const auto& w : pool.workers()) {
            total_ipc += w.ipc_bytes;
        }
        const double speedup = baseline_ms / std::max(0.01, elapsed_ms);
        report.points.push_back({
            wcount,
            elapsed_ms,
            speedup,
            speedup / static_cast<double>(wcount),
            total_ipc,
            headers.size() * rounds,
            output.pixels == reference.pixels
        });
    }
    return report;
}
