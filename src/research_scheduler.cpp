#include "scheduler.hpp"
#include <algorithm>
#include <cmath>
#include <csignal>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace {
using Clock = std::chrono::steady_clock;
double since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }
}

void Scheduler::configure_research(bool checks, bool speculation, int threshold, int weight) {
    if (threshold < 20 || threshold > 5000 || weight < 1 || weight > 16)
        throw std::invalid_argument("threshold_ms must be 20..5000; high_weight must be 1..16");
    if (speculation && policy_ == Policy::preemptive)
        throw std::invalid_argument("Disable preemption before enabling speculation");
    semantic_checks_ = checks;
    speculation_ = speculation;
    speculation_threshold_ms_ = threshold;
    high_weight_ = weight;
    virtual_finish_[0] = virtual_finish_[1] = 0;
}

bool Scheduler::active_copy(const TileHeader& tile) const {
    return std::any_of(pool_.workers().begin(), pool_.workers().end(), [&](const Worker& w) {
        return w.current && w.current->job_id == tile.job_id && w.current->tile_id == tile.tile_id;
    });
}

void Scheduler::retry(const TileHeader& tile, pid_t pid) {
    const auto j = jobs_.find(tile.job_id);
    if (j == jobs_.end() || j->second.committed.at(tile.tile_id)) return;
    auto& job = j->second;
    ++job.failures.at(tile.tile_id);
    if (active_copy(tile)) return;
    if (job.failures.at(tile.tile_id) >= 3) {
        fail(tile.job_id, "tile exceeded failure budget");
        return;
    }
    auto next = tile;
    next.attempt_id = ++job.attempts.at(tile.tile_id);
    next.delay_override_ms = use_default_delay;
    queue(job.priority).push_back(next);
    emit_({EventKind::requeue, pid, next});
}

double Scheduler::estimated_cost(const TileHeader& tile) const {
    const auto found = timings_.find(tile.operation);
    double cost = 5.0;
    if (found != timings_.end() && found->second.pixels > 0)
        cost = found->second.total_ms * tile.width * tile.height / found->second.pixels;
    return std::max({0.01, cost, static_cast<double>(delay_.count())});
}

std::size_t Scheduler::timing_samples() const {
    std::size_t n = 0;
    for (const auto& t : timings_) n += t.second.samples;
    return n;
}

std::size_t Scheduler::prediction_samples(std::uint32_t id) const {
    const auto j = jobs_.find(id);
    if (j == jobs_.end()) return 0;
    const auto t = timings_.find(j->second.operation);
    return t == timings_.end() ? 0 : t->second.samples;
}

std::size_t Scheduler::observed_commit_count(std::uint32_t id) const {
    return std::distance(observed_commits_.lower_bound({id,0}),
                         observed_commits_.upper_bound({id,std::numeric_limits<std::uint32_t>::max()}));
}

double Scheduler::predicted_remaining_ms(std::uint32_t id) const {
    const auto found = jobs_.find(id);
    if (found == jobs_.end()) return 0;
    if (found->second.paused) return -1;
    double work = 0, count = 0;
    const auto& target = found->second;
    for (const auto& [jid, job] : jobs_) {
        if (job.paused) continue;
        bool ahead = jid == id;
        if (policy_ == Policy::fifo) ahead = jid <= id;
        else if (policy_ == Policy::sjf) ahead = job.remaining <= target.remaining;
        else ahead = ahead || (job.priority == target.priority && jid < id) ||
            (target.priority == Priority::normal && job.priority == Priority::high);
        if (!ahead && policy_ != Policy::predictable_wfq) continue;
        if (policy_ == Policy::predictable_wfq && job.priority != target.priority) continue;
        if (policy_ == Policy::predictable_wfq && jid > id) continue;
        TileHeader unit{};
        unit.operation = job.operation;
        unit.width = unit.height = tile_edge;
        work += estimated_cost(unit) * job.remaining;
        count += job.remaining;
    }
    double parallelism = static_cast<double>(slots_);
    if (policy_ == Policy::predictable_wfq) {
        const bool other = std::any_of(jobs_.begin(), jobs_.end(), [&](const auto& j) {
            return !j.second.paused && j.second.priority != target.priority;
        });
        if (other) parallelism *= target.priority == Priority::high
            ? double(high_weight_) / (high_weight_ + 1) : 1.0 / (high_weight_ + 1);
    }
    return work / std::max(0.1, parallelism) + (store_count_ ? count * store_total_ms_ / store_count_ : 0);
}

void Scheduler::dispatch_speculation() {
    for (auto it = races_.begin(); it != races_.end();) {
        const bool active = std::any_of(pool_.workers().begin(), pool_.workers().end(), [&](const Worker& w) {
            return w.current && w.current->job_id == it->first && w.current->tile_id == it->second;
        });
        if (!active) it = races_.erase(it); else ++it;
    }
    if (!speculation_ || !races_.empty()) return;
    const auto runnable = [&](const TileHeader& t) {
        auto j = jobs_.find(t.job_id);
        return j != jobs_.end() && !j->second.paused;
    };
    if (std::any_of(high_.begin(), high_.end(), runnable) || std::any_of(normal_.begin(), normal_.end(), runnable)) return;
    auto idle = std::find_if(pool_.workers().begin(), pool_.workers().end(), [](const Worker& w) { return !w.current; });
    if (idle == pool_.workers().end()) return;
    Worker* candidate = nullptr;
    double longest = 0;
    for (auto& w : pool_.workers()) {
        if (!w.current || w.hung) continue;
        const auto& t = *w.current;
        auto j = jobs_.find(t.job_id);
        if (j == jobs_.end() || j->second.paused || j->second.committed[t.tile_id] || j->second.speculated[t.tile_id]) continue;
        const double elapsed = since(w.dispatch_time);
        if (elapsed >= std::max(double(speculation_threshold_ms_), 2 * estimated_cost(t)) && elapsed > longest) {
            longest = elapsed; candidate = &w;
        }
    }
    if (!candidate) return;
    auto t = *candidate->current;
    auto& job = jobs_.at(t.job_id);
    t.attempt_id = ++job.attempts.at(t.tile_id);
    t.delay_override_ms = static_cast<std::uint32_t>(delay_.count());
    if (!pool_.dispatch(*idle, extract_worker_input(job.image, t))) { recover(*idle); return; }
    if (!observed_assignments_.emplace(idle->pid, t).second)
        throw std::logic_error("semantic rule worker_single_assignment violated");
    job.speculated[t.tile_id] = true;
    races_.insert({t.job_id, t.tile_id});
    ++speculative_dispatches_; ++dispatched_;
    emit_({EventKind::speculation_started, idle->pid, t});
    DispatchDecision d{};
    d.policy = policy_to_string(policy_);
    d.idle_pids = {idle->pid};
    d.reason = "LATE-inspired backup: queues drained, one race maximum, original keeps running";
    emit_({EventKind::dispatch, idle->pid, t, 0, 0, -1, d});
}

bool Scheduler::inject_slow(pid_t pid, std::uint32_t job, std::uint32_t tile, std::uint32_t attempt) {
    for (const auto& w : pool_.workers())
        if (!w.suspended && w.pid == pid && w.current && w.current->job_id == job && w.current->tile_id == tile && w.current->attempt_id == attempt)
            return kill(pid, SIGUSR2) == 0;
    return false;
}

std::string Scheduler::research_json() const {
    std::ostringstream s;
    s << "{\"semantic_checks\":" << (semantic_checks_ ? "true" : "false")
      << ",\"speculation\":" << (speculation_ ? "true" : "false")
      << ",\"threshold_ms\":" << speculation_threshold_ms_ << ",\"high_weight\":" << high_weight_
      << ",\"timing_samples\":" << timing_samples() << ",\"pixel_checks\":" << semantic_checks_count_
      << ",\"violations\":" << semantic_violations_ << ",\"speculative_dispatches\":" << speculative_dispatches_
      << ",\"duplicates_discarded\":" << duplicates_ << ",\"duplicate_work_ms\":" << duplicate_work_ms_
      << ",\"semantic_check_ms\":" << semantic_check_ms_ << ",\"unique_commits\":" << observed_commits_.size()
      << ",\"prediction_scope\":\"current_queue_no_future_arrivals\",\"model\":\"observed_pixel_cost_plus_serial_store\"}";
    return s.str();
}

std::vector<PolicyBenchmarkRow> Scheduler::benchmark_policies(std::size_t workers) {
    std::vector<PolicyBenchmarkRow> rows;
    for (const auto policy : {Policy::fifo, Policy::strict_priority, Policy::aging, Policy::sjf, Policy::predictable_wfq}) {
        PolicyBenchmarkRow row{policy, 0, 0, 0, 0, {}};
        for (int round = 0; round < 2; ++round) {
            const std::uint32_t widths[] = {384, 320, 192, 128};
            const double arrivals[] = {0, 1, 2, 3};
            std::vector<Image> inputs, outputs, references;
            for (auto w : widths) {
                Image im{w, 192, std::vector<std::uint8_t>(w * 192 * 3)};
                for (std::size_t k = 0; k < im.pixels.size(); ++k) im.pixels[k] = (k * 37 + k / 17) % 256;
                inputs.push_back(im); outputs.push_back(im);
                references.push_back(process_serial(im, Operation::blur));
            }
            BenchmarkRun run;
            for (int i = 0; i < 4; ++i) run.jobs.push_back({std::uint32_t(i+1), arrivals[i], -1, -1, -1, -1});
            auto start = Clock::now();
            Scheduler scheduler([&](const Tile& t) { paste_tile(outputs.at(t.header.job_id-1), t); },
                [&](const JobEvent& e) {
                    if (!e.tile) return;
                    const double time = since(start);
                    run.events.push_back({e.kind, e.pid, *e.tile, time});
                    auto& j = run.jobs.at(e.tile->job_id-1);
                    if (e.kind == EventKind::dispatch && j.first_ms < 0) j.first_ms = time;
                    if (e.kind == EventKind::commit) j.finish_ms = time;
                }, [](std::uint32_t, const std::string& err) { throw std::runtime_error(err); }, std::chrono::milliseconds{0});
            scheduler.resize_pool(workers);
            scheduler.configure_research(false, false, 200, 3);
            scheduler.set_policy(policy);
            start = Clock::now();
            std::size_t admitted = 0;
            while (admitted < 4 || !scheduler.empty()) {
                if (since(start) > 10000) throw std::runtime_error("real policy benchmark timeout");
                while (admitted < 4 && since(start) >= arrivals[admitted]) {
                    auto& j = run.jobs[admitted];
                    j.admitted_ms = since(start);
                    scheduler.submit(j.id, inputs[admitted], Operation::blur, admitted < 2 ? Priority::normal : Priority::high);
                    j.initial_eta_ms = scheduler.predicted_remaining_ms(j.id);
                    ++admitted;
                }
                scheduler.dispatch(); scheduler.receive(1);
            }
            run.serial_match = true;
            for (int i = 0; i < 4; ++i) run.serial_match = run.serial_match && outputs[i].pixels == references[i].pixels;
            if (!run.serial_match) throw std::runtime_error("policy benchmark serial mismatch");
            row.high_avg_wait_ms += ((run.jobs[2].first_ms-run.jobs[2].admitted_ms) + (run.jobs[3].first_ms-run.jobs[3].admitted_ms))/4;
            row.normal_avg_turnaround_ms += ((run.jobs[0].finish_ms-run.jobs[0].admitted_ms)+(run.jobs[1].finish_ms-run.jobs[1].admitted_ms))/4;
            row.makespan_ms += std::max({run.jobs[0].finish_ms,run.jobs[1].finish_ms,run.jobs[2].finish_ms,run.jobs[3].finish_ms})/2;
            row.runs.push_back(std::move(run));
        }
        rows.push_back(std::move(row));
    }
    return rows;
}
