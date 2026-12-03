#include "scheduler.hpp"

#include <algorithm>
#include <csignal>
#include <limits>
#include <stdexcept>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {
constexpr std::uint32_t max_attempts = 3;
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
    const auto tiles = split_tiles(input, id, operation);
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
    if (!jobs_.emplace(id, Job{input, priority, committed, remaining, false}).second) {
        throw std::logic_error("duplicate scheduler job ID");
    }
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
    delay_ = delay;
    delay_overridden_ = true;
}

void Scheduler::resize_pool(std::size_t count) {
    const auto spawned = pool_.resize(count);
    for (pid_t pid : spawned) {
        emit_({EventKind::worker_ready, pid, std::nullopt});
    }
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

    if (policy_ == Policy::strict_priority) {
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

void Scheduler::dispatch(const std::function<void()>& after_dispatch) {
    auto is_runnable = [&](const TileHeader& t) {
        const auto it = jobs_.find(t.job_id);
        return it != jobs_.end() && !it->second.paused;
    };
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
            if (!pool_.dispatch(worker, extract_tile(jobs_.at(next->job_id).image, *next))) {
                queue(jobs_.at(next->job_id).priority).push_front(*next);
                recover(worker);
                continue;
            }
            ++dispatched_;
            emit_({EventKind::dispatch, worker.pid, *next, 0, 0, -1, std::move(decision)});
            if (after_dispatch) {
                after_dispatch();
            }
        }
    }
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
    worker->ipc_bytes += sizeof(TileHeader) + result->pixels.size();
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
            if (kill(pid, SIGSTOP) == 0) {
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
            worker.current->tile_id == tile && worker.current->attempt_id == attempt) {
            auto bogus = *worker.current;
            bogus.attempt_id = attempt + 99;
            emit_({EventKind::rejected, worker.pid, bogus});
            return true;
        }
    }
    return false;
}

std::vector<PolicyBenchmarkRow> Scheduler::benchmark_policies(std::size_t workers) {
    workers = std::max<std::size_t>(1, workers);
    // Representative deterministic workload:
    // Job 1 (Normal, 20 tiles, arrive t=0)
    // Job 2 (Normal, 16 tiles, arrive t=40ms)
    // Job 3 (High, 8 tiles, arrive t=60ms)
    // Job 4 (High, 6 tiles, arrive t=140ms)
    struct SimJob {
        int id;
        Priority prio;
        int tiles;
        double arrive;
        int remaining;
        double first_start = -1;
        double finish = 0;
    };
    const std::vector<SimJob> base = {
        {1, Priority::normal, 20, 0.0, 20},
        {2, Priority::normal, 16, 40.0, 16},
        {3, Priority::high, 8, 60.0, 8},
        {4, Priority::high, 6, 140.0, 6}
    };
    constexpr double tile_cost = 55.0;

    std::vector<PolicyBenchmarkRow> results;
    for (Policy p : {Policy::fifo, Policy::strict_priority, Policy::aging, Policy::sjf}) {
        auto jobs = base;
        std::deque<int> high_q, norm_q;
        std::vector<bool> admitted(jobs.size(), false);
        std::vector<double> worker_free(workers, 0.0);
        std::size_t wait_ticks = 0, promotions = 0;
        double now = 0.0;

        auto admit_up_to = [&](double t) {
            for (std::size_t i = 0; i < jobs.size(); ++i) {
                if (!admitted[i] && jobs[i].arrive <= t + 1e-6) {
                    admitted[i] = true;
                    auto& q = jobs[i].prio == Priority::high ? high_q : norm_q;
                    for (int k = 0; k < jobs[i].tiles; ++k) {
                        q.push_back(static_cast<int>(i));
                    }
                }
            }
        };

        auto pick = [&]() -> int {
            if (p == Policy::strict_priority) {
                if (!high_q.empty()) { int v = high_q.front(); high_q.pop_front(); return v; }
                if (!norm_q.empty()) { int v = norm_q.front(); norm_q.pop_front(); return v; }
                return -1;
            }
            if (p == Policy::aging) {
                if (!norm_q.empty() && (high_q.empty() || wait_ticks >= aging_threshold)) {
                    if (!high_q.empty()) { ++promotions; }
                    wait_ticks = 0;
                    int v = norm_q.front(); norm_q.pop_front(); return v;
                }
                if (!high_q.empty()) {
                    if (!norm_q.empty()) { ++wait_ticks; }
                    int v = high_q.front(); high_q.pop_front(); return v;
                }
                return -1;
            }
            if (p == Policy::fifo) {
                if (high_q.empty() && norm_q.empty()) return -1;
                if (high_q.empty()) { int v = norm_q.front(); norm_q.pop_front(); return v; }
                if (norm_q.empty()) { int v = high_q.front(); high_q.pop_front(); return v; }
                if (jobs[high_q.front()].arrive < jobs[norm_q.front()].arrive) {
                    int v = high_q.front(); high_q.pop_front(); return v;
                }
                int v = norm_q.front(); norm_q.pop_front(); return v;
            }
            // SJF
            std::deque<int>* bq = nullptr;
            std::size_t bi = 0;
            int best_rem = std::numeric_limits<int>::max();
            for (auto* q : {&high_q, &norm_q}) {
                for (std::size_t i = 0; i < q->size(); ++i) {
                    const int ji = (*q)[i];
                    if (jobs[ji].remaining < best_rem) {
                        best_rem = jobs[ji].remaining;
                        bq = q; bi = i;
                    }
                }
            }
            if (!bq) return -1;
            int v = (*bq)[bi];
            bq->erase(bq->begin() + static_cast<std::ptrdiff_t>(bi));
            return v;
        };

        while (true) {
            admit_up_to(now);
            bool any_dispatched = false;
            for (auto& free_at : worker_free) {
                if (free_at <= now + 1e-6) {
                    const int ji = pick();
                    if (ji >= 0) {
                        if (jobs[ji].first_start < 0) {
                            jobs[ji].first_start = now;
                        }
                        free_at = now + tile_cost;
                        jobs[ji].finish = std::max(jobs[ji].finish, free_at);
                        --jobs[ji].remaining;
                        any_dispatched = true;
                    }
                }
            }
            if (any_dispatched) continue;
            double next_t = std::numeric_limits<double>::max();
            for (const auto& f : worker_free) {
                if (f > now + 1e-6) next_t = std::min(next_t, f);
            }
            for (std::size_t i = 0; i < jobs.size(); ++i) {
                if (!admitted[i]) next_t = std::min(next_t, jobs[i].arrive);
            }
            if (next_t == std::numeric_limits<double>::max()) break;
            now = next_t;
        }

        double high_wait_sum = 0, norm_turn_sum = 0, makespan = 0;
        int hc = 0, nc = 0;
        for (const auto& j : jobs) {
            makespan = std::max(makespan, j.finish);
            if (j.prio == Priority::high) {
                high_wait_sum += (j.finish - j.arrive) - (j.tiles * tile_cost / static_cast<double>(workers));
                ++hc;
            } else {
                norm_turn_sum += (j.finish - j.arrive);
                ++nc;
            }
        }
        results.push_back({
            p,
            std::max(0.0, high_wait_sum / std::max(1, hc)),
            norm_turn_sum / std::max(1, nc),
            makespan,
            promotions
        });
    }
    return results;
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
    const auto headers = split_tiles(input, 1, op);

    double baseline_ms = 0.0;
    for (std::size_t wcount : {std::size_t{1}, std::size_t{2}, std::size_t{4}, std::size_t{8}}) {
        WorkerPool pool(std::chrono::milliseconds{0}, wcount);
        Image output{width, height, std::vector<std::uint8_t>(input.pixels.size())};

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
                        if (!pool.dispatch(worker, extract_tile(input, h))) {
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
