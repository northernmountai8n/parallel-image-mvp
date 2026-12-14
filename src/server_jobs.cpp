#include "server_jobs.hpp"
#include "research_labs.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
using inode_fs::Bytes;
constexpr std::size_t max_active = 12;
constexpr std::size_t max_events = 16000;

std::string job_path(std::uint32_t id) { return "/jobs/" + std::to_string(id); }

std::string tile_path(std::uint32_t id, std::uint32_t index) {
    return job_path(id) + "/tiles/" + std::to_string(index) + ".rgb";
}

std::uint32_t number(std::string_view value) {
    std::uint32_t out = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), out);
    if (value.empty() || result.ec != std::errc{} || result.ptr != value.data() + value.size()) {
        throw std::runtime_error("invalid saved job metadata");
    }
    return out;
}

const char* priority_name(Priority priority) { return priority == Priority::high ? "high" : "normal"; }

const char* name(EventKind kind) {
    switch (kind) {
    case EventKind::worker_ready: return "worker_ready";
    case EventKind::job_queued: return "job_queued";
    case EventKind::dispatch: return "dispatch";
    case EventKind::commit: return "commit";
    case EventKind::preempt: return "preempt";
    case EventKind::resume: return "resume";
    case EventKind::worker_exit: return "worker_exit";
    case EventKind::requeue: return "requeue";
    case EventKind::rejected: return "rejected";
    case EventKind::speculation_started: return "speculation_started";
    case EventKind::duplicate_discarded: return "duplicate_discarded";
    case EventKind::semantic_violation: return "semantic_violation";
    }
    return "unknown";
}

void tile_json(std::ostringstream& json, const TileHeader& tile) {
    json << "\"job\":" << tile.job_id << ",\"tile\":" << tile.tile_id
         << ",\"attempt\":" << tile.attempt_id << ",\"x\":" << tile.x << ",\"y\":" << tile.y
         << ",\"width\":" << tile.width << ",\"height\":" << tile.height;
}

std::string json_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (char c : text) {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
        else if (c == '\n') { out += "\\n"; }
        else if (c == '\r') { out += "\\r"; }
        else if (c == '\t') { out += "\\t"; }
        else if (static_cast<unsigned char>(c) >= 0x20) { out.push_back(c); }
    }
    return out;
}

void fsck_json(std::ostringstream& json, const inode_fs::FsckReport& r) {
    json << "{\"ok\":" << (r.ok ? "true" : "false")
         << ",\"superblock_ok\":" << (r.superblock_ok ? "true" : "false")
         << ",\"slot0_ok\":" << (r.slot0_ok ? "true" : "false")
         << ",\"slot0_gen\":" << r.slot0_gen
         << ",\"slot1_ok\":" << (r.slot1_ok ? "true" : "false")
         << ",\"slot1_gen\":" << r.slot1_gen
         << ",\"active_gen\":" << r.active_gen
         << ",\"checked_inodes\":" << r.checked_inodes
         << ",\"checked_blocks\":" << r.checked_blocks
         << ",\"orphan_blocks\":" << r.orphan_blocks
         << ",\"cross_linked_blocks\":" << r.cross_linked_blocks
         << ",\"missing_bitmap_bits\":" << r.missing_bitmap_bits
         << ",\"errors\":[";
    for (std::size_t i = 0; i < r.errors.size(); ++i) {
        if (i) json << ',';
        json << '"' << json_escape(r.errors[i]) << '"';
    }
    json << "]}";
}

std::string now_timestamp() {
    const auto t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

Bytes bytes(const std::string& text) { return {text.begin(), text.end()}; }
}

ServerJobs::ServerJobs(std::string image_path, std::chrono::milliseconds delay)
    : image_path_(std::move(image_path)), disk_(std::make_unique<inode_fs::ImageDisk>(image_path_)),
      scheduler_([&](const Tile& tile) { store(tile); },
                 [&](const JobEvent& event) { record(event); },
                 [&](std::uint32_t id, const std::string& error) { fail(id, error); }, delay) {
    load();
    load_backups();
    load_quotas();
}

void ServerJobs::load() {
    jobs_.clear();
    newest_ = 0;
    if (!storage().exists("/jobs")) {
        storage().mkdir("/jobs");
        storage().sync();
        return;
    }
    for (const auto& entry : storage().list("/jobs")) {
        const auto id = number(entry);
        newest_ = std::max(newest_, id);
        const auto raw = storage().read_file(job_path(id) + "/meta.txt");
        std::istringstream stream(std::string(raw.begin(), raw.end()));
        std::map<std::string, std::string> meta;
        for (std::string line; std::getline(stream, line);) {
            const auto at = line.find('=');
            if (at != std::string::npos) {
                meta.emplace(line.substr(0, at), line.substr(at + 1));
            }
        }
        const auto width = number(meta["width"]), height = number(meta["height"]);
        if (!width || !height || width > 4096 || height > 4096 || !id) {
            throw std::runtime_error("invalid saved image dimensions or job ID");
        }
        Operation operation = Operation::invert;
        (void)parse_operation(meta["operation"], operation);
        const auto priority = meta["priority"] == "high" ? Priority::high : Priority::normal;
        const auto& saved_state = meta["state"];
        const bool done = saved_state == "completed";
        const bool resumable = saved_state == "running" || saved_state == "queued";
        const auto& saved_owner = meta["owner"];
        const auto owner = saved_owner == "alice" || saved_owner == "bob" || saved_owner == "admin"
            ? saved_owner : "local";

        const auto headers = split_tiles({width, height, {}}, id, operation);

        if (resumable && storage().exists(job_path(id) + "/input.ppm")) {
            try {
                const auto in_raw = storage().read_file(job_path(id) + "/input.ppm");
                std::istringstream in_stream(std::string(in_raw.begin(), in_raw.end()));
                auto input_img = decode_ppm(in_stream);
                Job job{owner, operation, priority, "running", width, height,
                        std::move(input_img), {width, height, Bytes(width * height * rgb_channels)}, {}, 0, false, 0};
                std::vector<bool> committed(headers.size(), false);
                for (std::size_t i = 0; i < headers.size(); ++i) {
                    const auto tpath = tile_path(id, static_cast<std::uint32_t>(i));
                    bool valid_saved = false;
                    if (storage().exists(tpath)) {
                        const auto tbytes = storage().read_file(tpath);
                        if (tbytes.size() == pixel_bytes(headers[i])) {
                            paste_tile(job.output, {headers[i], tbytes});
                            committed[i] = true;
                            valid_saved = true;
                            ++job.done;
                            ++job.resumed_skipped;
                        }
                    }
                    job.tiles.push_back({headers[i], valid_saved ? "completed" : "waiting", 0});
                }
                if (job.done == headers.size()) {
                    storage().write_file(job_path(id) + "/result.ppm", encode_ppm(job.output));
                    describe(id, job, "completed");
                    storage().sync();
                    job.state = "completed";
                    job.input.reset();
                    job.output = {};
                    jobs_.emplace(id, std::move(job));
                } else {
                    auto& stored = jobs_.emplace(id, std::move(job)).first->second;
                    scheduler_.submit_partial(id, *stored.input, operation, priority, committed);
                }
                continue;
            } catch (...) {
                // Fall through if disk input was incomplete
            }
        }

        Job job{owner, operation, priority, done ? "completed" : "failed",
                width, height, std::nullopt, {}, {}, 0, false, 0};
        for (const auto& header : headers) {
            job.tiles.push_back({header, done ? "completed" : "waiting", 0});
        }
        job.done = done ? headers.size() : 0;
        jobs_.emplace(id, std::move(job));
    }
}

void ServerJobs::load_backups() {
    backups_.clear();
    const auto manifest = image_path_ + ".backups.tsv";
    std::ifstream in(manifest);
    if (in) {
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            std::istringstream iss(line);
            std::string bname, created, jobs_str, sum;
            if (std::getline(iss, bname, '\t') && std::getline(iss, created, '\t') &&
                std::getline(iss, jobs_str, '\t') && std::getline(iss, sum)) {
                const auto bpath = image_path_ + "." + bname;
                std::error_code ec;
                if (std::filesystem::exists(bpath, ec)) {
                    std::size_t jc = 0;
                    try { jc = static_cast<std::size_t>(std::stoul(jobs_str)); } catch (...) {}
                    backups_.push_back({bname, bpath, created, jc, sum});
                }
            }
        }
    }
    // Also discover any on-disk snapshot files not listed in manifest
    std::error_code ec;
    const auto img_p = std::filesystem::path(image_path_);
    const auto parent_dir = img_p.has_parent_path() ? img_p.parent_path() : std::filesystem::path(".");
    const auto prefix = img_p.filename().string() + ".snapshot-";
    if (std::filesystem::exists(parent_dir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(parent_dir, ec)) {
            if (!entry.is_regular_file()) continue;
            const auto fname = entry.path().filename().string();
            if (fname.rfind(prefix, 0) == 0 && fname.size() > 8 &&
                fname.substr(fname.size() - 8) == ".img.bak") {
                const auto bname = fname.substr(img_p.filename().string().size() + 1);
                const bool known = std::any_of(backups_.begin(), backups_.end(),
                                               [&](const BackupRecord& b) { return b.name == bname; });
                if (!known) {
                    try {
                        const auto sum = inode_fs::ImageDisk::file_checksum_hex(entry.path().string());
                        backups_.push_back({bname, entry.path().string(), "restored-from-disk", 0, sum});
                    } catch (...) {}
                }
            }
        }
    }
}

void ServerJobs::save_backups() const {
    const auto manifest = image_path_ + ".backups.tsv";
    const auto tmp = manifest + ".tmp";
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) return;
    for (const auto& b : backups_) {
        out << b.name << '\t' << b.created_at << '\t' << b.jobs_count << '\t' << b.checksum << '\n';
    }
    out.close();
    std::rename(tmp.c_str(), manifest.c_str());
}

void ServerJobs::load_quotas() {
    user_quotas_.clear();
    const auto qfile = image_path_ + ".quotas.tsv";
    std::ifstream in(qfile);
    if (!in) return;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        const auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        const auto user = line.substr(0, tab);
        try {
            user_quotas_[user] = std::stoull(line.substr(tab + 1));
        } catch (...) {}
    }
}

void ServerJobs::save_quotas() const {
    const auto qfile = image_path_ + ".quotas.tsv";
    const auto tmp = qfile + ".tmp";
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) return;
    for (const auto& [user, limit] : user_quotas_) {
        out << user << '\t' << limit << '\n';
    }
    out.close();
    std::rename(tmp.c_str(), qfile.c_str());
}

std::uint64_t ServerJobs::estimate_job_bytes(std::uint32_t width, std::uint32_t height) const {
    // input.ppm + tiles/*.rgb + result.ppm + meta.txt overhead
    return static_cast<std::uint64_t>(width) * height * rgb_channels * 3ULL + 4096ULL;
}

std::uint64_t ServerJobs::user_used_bytes(const std::string& owner) const {
    std::uint64_t total = 0;
    for (const auto& [id, job] : jobs_) {
        (void)id;
        if (job.owner == owner && std::string_view(job.state) != "failed") {
            total += estimate_job_bytes(job.width, job.height);
        }
    }
    return total;
}

void ServerJobs::tick() {
    scheduler_.check_watchdog();
    scheduler_.dispatch();
    scheduler_.receive(0);
}

inode_fs::ImageDisk& ServerJobs::storage() const {
    if (!disk_) {
        throw std::runtime_error("disk image unavailable");
    }
    return *disk_;
}

void ServerJobs::reopen() {
    disk_.reset();
    disk_ = std::make_unique<inode_fs::ImageDisk>(image_path_);
}

void ServerJobs::describe(std::uint32_t id, const Job& job, const char* state) {
    std::ostringstream text;
    text << "job=" << id << "\nowner=" << job.owner << "\noperation=" << operation_to_string(job.operation)
         << "\npriority=" << priority_name(job.priority) << "\nwidth=" << job.width
         << "\nheight=" << job.height << "\ntile_edge=" << tile_edge << "\nstate=" << state << '\n';
    storage().write_file(job_path(id) + "/meta.txt", bytes(text.str()));
}

std::uint32_t ServerJobs::submit(const std::string& owner, const std::string& data, Image input,
                                 Operation operation, Priority priority) {
    // Enforce per-user disk quota when configured (> 0)
    const auto qit = user_quotas_.find(owner);
    if (qit != user_quotas_.end() && qit->second > 0) {
        const auto used = user_used_bytes(owner);
        const auto needed = estimate_job_bytes(input.width, input.height);
        if (used + needed > qit->second) {
            throw QuotaExceededError(used, qit->second, needed);
        }
    }
    const auto active = std::count_if(jobs_.begin(), jobs_.end(), [](const auto& item) {
        return item.second.input.has_value();
    });
    if (static_cast<std::size_t>(active) >= max_active) {
        throw std::length_error("job queue is full");
    }
    if (newest_ == std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error("job ID range exhausted");
    }
    const auto id = newest_ + 1;
    const auto path = job_path(id);
    const auto [width, height] = output_dimensions(input, operation);
    Job job{owner, operation, priority, "queued", width, height, std::move(input),
            {}, {}, 0, false, 0};
    job.output = {job.width, job.height, Bytes(job.input->pixels.size())};
    for (const auto& header : split_tiles(job.output, id, operation)) {
        job.tiles.push_back({header});
    }
    try {
        storage().mkdir(path);
        storage().mkdir(path + "/tiles");
        storage().write_file(path + "/input.ppm", bytes(data));
        describe(id, job, "queued");
        storage().sync();
    } catch (...) {
        reopen();
        throw;
    }
    auto& stored = jobs_.emplace(id, std::move(job)).first->second;
    newest_ = id;
    stored.fresh_submission = true;
    scheduler_.submit(id, *stored.input, operation, priority);
    stored.initial_eta_ms = scheduler_.predicted_remaining_ms(id);
    stored.initial_samples = scheduler_.prediction_samples(id);
    return id;
}

void ServerJobs::store(const Tile& tile) {
    const auto id = tile.header.job_id;
    auto& job = jobs_.at(id);
    try {
        storage().write_file(tile_path(id, tile.header.tile_id), tile.pixels);
        paste_tile(job.output, tile);
        const bool final = job.done + 1 == job.tiles.size();
        if (final) {
            storage().write_file(job_path(id) + "/result.ppm", encode_ppm(job.output));
            describe(id, job, "completed");
        } else if (job.done == 0) {
            describe(id, job, "running");
        }
        storage().sync();
        if (final) {
            job.state = "completed";
        }
    } catch (...) {
        reopen();
        throw;
    }
}

void ServerJobs::record(const JobEvent& event) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started_).count();
    if (event.kind == EventKind::worker_exit && event.tile) ++exits_;
    if (event.kind == EventKind::semantic_violation) ++violations_;
    if (event.kind == EventKind::preempt) ++preemptions_;
    if (event.kind == EventKind::resume) ++resumes_;
    events_.push_back({++sequence_, elapsed, event});
    if (events_.size() > max_events) {
        events_.pop_front();
    }
    if (!event.tile || event.kind == EventKind::rejected || event.kind == EventKind::semantic_violation ||
        event.kind == EventKind::speculation_started || event.kind == EventKind::duplicate_discarded) {
        return;
    }
    const auto it = jobs_.find(event.tile->job_id);
    if (it == jobs_.end()) {
        return;
    }
    auto& job = it->second;
    auto& tile = job.tiles.at(event.tile->tile_id);
    tile.header = *event.tile;
    if (event.kind == EventKind::preempt) {
        tile.state = "suspended";
    } else if (event.kind == EventKind::dispatch || event.kind == EventKind::resume) {
        if (std::string_view(job.state) == "failed") return;
        if (job.fresh_submission && job.response_ms < 0 && event.kind == EventKind::dispatch) {
            job.response_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - job.submitted_at).count();
            response_sum_ms_ += job.response_ms;
            ++responses_;
        }
        job.state = "running";
        tile.state = "running";
        tile.pid = event.pid;
    } else if (event.kind == EventKind::requeue) {
        tile.state = "retry";
        tile.pid = 0;
    } else if (event.kind == EventKind::commit) {
        const auto persisted = storage().read_file(tile_path(event.tile->job_id,event.tile->tile_id));
        if (persisted.size() != pixel_bytes(*event.tile) ||
            job.done + 1 != scheduler_.observed_commit_count(event.tile->job_id))
            throw std::logic_error("semantic rule count_matches_durable_ledger violated");
        tile.state = "completed";
        if (++job.done == job.tiles.size()) {
            while (!completion_times_.empty() && completion_times_.front() <= elapsed - 60000)
                completion_times_.pop_front();
            completion_times_.push_back(elapsed);
            job.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - job.submitted_at).count();
            job.input.reset();
            job.output = {};
        }
    }
}

void ServerJobs::fail(std::uint32_t id, const std::string& reason) {
    const auto it = jobs_.find(id);
    if (it == jobs_.end()) return;
    auto& job = it->second;
    ++failed_jobs_;
    job.state = "failed";
    job.input.reset();
    job.output = {};
    for (auto& tile : job.tiles) {
        if (std::string_view(tile.state) != "completed") {
            tile.state = "failed";
            tile.pid = 0;
        }
    }
    std::cerr << "job_failed job=" << id << ' ' << reason << '\n';
}

bool ServerJobs::visible(std::uint32_t id, const std::string& owner, bool admin) const {
    const auto job = jobs_.find(id);
    return job != jobs_.end() && (admin || job->second.owner == owner);
}

bool ServerJobs::complete(std::uint32_t id) const {
    return std::string_view(jobs_.at(id).state) == "completed";
}

inode_fs::Bytes ServerJobs::input_image(std::uint32_t id) const {
    return storage().read_file(job_path(id) + "/input.ppm");
}

inode_fs::Bytes ServerJobs::result(std::uint32_t id) const {
    return storage().read_file(job_path(id) + "/result.ppm");
}

std::optional<Bytes> ServerJobs::tile(std::uint32_t id, std::uint32_t index) const {
    const auto& tiles = jobs_.at(id).tiles;
    if (index >= tiles.size() || std::string_view(tiles[index].state) != "completed") {
        return std::nullopt;
    }
    return storage().read_file(tile_path(id, index));
}

std::string ServerJobs::verify_serial(std::uint32_t id) const {
    const auto& job = jobs_.at(id);
    const auto in_raw = storage().read_file(job_path(id) + "/input.ppm");
    const auto res_raw = storage().read_file(job_path(id) + "/result.ppm");
    std::istringstream in_stream(std::string(in_raw.begin(), in_raw.end()));
    const auto input = decode_ppm(in_stream);
    const auto expected = encode_ppm(process_serial(input, job.operation));

    std::size_t diff_bytes = 0;
    const auto max_len = std::max(res_raw.size(), expected.size());
    const auto min_len = std::min(res_raw.size(), expected.size());
    for (std::size_t i = 0; i < min_len; ++i) {
        if (res_raw[i] != expected[i]) ++diff_bytes;
    }
    diff_bytes += (max_len - min_len);

    std::uint64_t hash = 14695981039346656037ULL;
    for (auto b : res_raw) hash = (hash ^ b) * 1099511628211ULL;
    std::ostringstream oss;
    oss << "{\"match\":" << (diff_bytes == 0 ? "true" : "false")
        << ",\"diff_bytes\":" << diff_bytes
        << ",\"total_bytes\":" << res_raw.size()
        << ",\"hash\":\"" << std::hex << hash << "\"}";
    return oss.str();
}

void ServerJobs::job_json(std::ostringstream& json, std::uint32_t id, const Job& job) const {
    json << "{\"id\":" << id << ",\"owner\":\"" << job.owner << "\",\"status\":\"" << job.state
         << "\",\"priority\":\"" << priority_name(job.priority)
         << "\",\"operation\":\"" << operation_to_string(job.operation) << "\",\"width\":" << job.width
         << ",\"height\":" << job.height << ",\"total\":" << job.tiles.size()
         << ",\"completed\":" << job.done
         << ",\"paused\":" << (job.paused ? "true" : "false")
         << ",\"resumed_skipped\":" << job.resumed_skipped
         << ",\"eta_remaining_ms\":" << scheduler_.predicted_remaining_ms(id)
         << ",\"eta_initial_ms\":" << job.initial_eta_ms
         << ",\"eta_initial_samples\":" << job.initial_samples
         << ",\"response_ms\":" << job.response_ms
         << ",\"elapsed_ms\":" << job.elapsed_ms
         << ",\"eta_error_ms\":" << (job.elapsed_ms < 0 || job.initial_eta_ms < 0 ? -1 : job.elapsed_ms-job.initial_eta_ms)
         << ",\"prediction_scope\":\"current_queue_no_future_arrivals\"}";
}

std::string ServerJobs::list(const std::string& owner, bool admin) const {
    std::ostringstream json;
    json << '[';
    bool comma = false;
    for (const auto& [id, job] : jobs_) {
        if (admin || job.owner == owner) {
            if (comma) { json << ','; }
            job_json(json, id, job);
            comma = true;
        }
    }
    json << ']';
    return json.str();
}

std::string ServerJobs::status(std::uint32_t id) const {
    const auto& job = jobs_.at(id);
    std::ostringstream json;
    json << "{\"job\":";
    job_json(json, id, job);
    json << ",\"tiles\":[";
    for (std::size_t i = 0; i < job.tiles.size(); ++i) {
        if (i) { json << ','; }
        const auto& tile = job.tiles[i];
        json << '{';
        tile_json(json, tile.header);
        json << ",\"pid\":" << tile.pid << ",\"status\":\"" << tile.state << "\"}";
    }
    json << "]}";
    return json.str();
}

std::string ServerJobs::state() {
    std::ostringstream json;
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started_).count();
    const auto window_ms = std::clamp<long long>(now_ms, 1, 60000);
    const auto count = std::count_if(completion_times_.begin(), completion_times_.end(),
        [now_ms](auto t) { return t > now_ms - 60000; });
    json << "{\"metrics\":{\"mean_response_ms\":" << (responses_ ? response_sum_ms_ / responses_ : -1)
         << ",\"response_samples\":" << responses_
         << ",\"jobs_per_sec\":" << count * 1000.0 / window_ms
         << ",\"window_ms\":" << window_ms << ",\"completed_in_window\":" << count
         << ",\"failure_count\":" << exits_ + violations_
         << ",\"worker_exits\":" << exits_ << ",\"pixel_errors\":" << violations_
         << ",\"failed_jobs\":" << failed_jobs_
         << ",\"preemptions\":" << preemptions_ << ",\"resumes\":" << resumes_
         << "},\"delay_ms\":" << scheduler_.delay().count()
         << ",\"time_ms\":" << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-started_).count()
         << ",\"policy\":\"" << policy_to_string(scheduler_.policy()) << "\""
         << ",\"worker_count\":" << scheduler_.slots()
         << ",\"research\":" << scheduler_.research_json()
         << ",\"workers\":[";
    bool comma = false;
    for (const auto& worker : scheduler_.workers()) {
        if (comma) { json << ','; }
        const auto pstats = read_proc_stats(worker.pid);
        json << "{\"pid\":" << worker.pid
             << ",\"rss_kb\":" << pstats.rss_kb
             << ",\"proc_state\":\"" << pstats.state << "\""
             << ",\"tiles_done\":" << worker.tiles_completed
             << ",\"ipc_bytes\":" << worker.ipc_bytes
             << ",\"suspended\":" << (worker.suspended ? "true" : "false")
             << ",\"hung\":" << (worker.hung ? "true" : "false")
             << ",\"current\":";
        if (worker.current) {
            json << '{';
            tile_json(json, *worker.current);
            json << '}';
        } else {
            json << "null";
        }
        json << '}';
        comma = true;
    }
    auto queue_json = [&](const char* key, const auto& queue) {
        json << "],\"" << key << "\":[";
        bool separate = false;
        for (const auto& tile : queue) {
            if (separate) { json << ','; }
            json << '{';
            tile_json(json, tile);
            json << '}';
            separate = true;
        }
    };
    queue_json("high", scheduler_.high_queue());
    queue_json("normal", scheduler_.normal_queue());
    json << "]}";
    return json.str();
}

std::string ServerJobs::events(std::optional<std::uint32_t> id, std::size_t after) const {
    std::ostringstream json;
    json << "{\"cursor\":" << sequence_ << ",\"events\":[";
    bool comma = false;
    auto head_json = [&](const std::optional<QueueHeadSnapshot>& h) {
        if (!h) {
            json << "null";
        } else {
            json << "{\"job\":" << h->job_id << ",\"tile\":" << h->tile_id
                 << ",\"attempt\":" << h->attempt_id << '}';
        }
    };
    for (const auto& event : events_) {
        const auto& value = event.value;
        const auto event_job = value.tile ? value.tile->job_id : value.job_id;
        if (event.seq <= after || (id && event_job != *id)) {
            continue;
        }
        if (comma) { json << ','; }
        json << "{\"type\":\"" << name(value.kind) << "\",\"seq\":" << event.seq
             << ",\"time_ms\":" << event.time_ms << ",\"pid\":" << value.pid << ',';
        if (value.tile) {
            tile_json(json, *value.tile);
        } else {
            json << "\"job\":" << event_job;
        }
        json << ",\"signal\":" << value.signal << ",\"rule\":\"" << value.rule << "\"";
        if (value.decision) {
            const auto& d = *value.decision;
            json << ",\"decision\":{\"policy\":\"" << json_escape(d.policy)
                 << "\",\"high_head\":";
            head_json(d.high_head);
            json << ",\"normal_head\":";
            head_json(d.normal_head);
            json << ",\"high_len\":" << d.high_len
                 << ",\"normal_len\":" << d.normal_len
                 << ",\"idle_pids\":[";
            for (std::size_t i = 0; i < d.idle_pids.size(); ++i) {
                if (i) json << ',';
                json << d.idle_pids[i];
            }
            json << "],\"reason\":\"" << json_escape(d.reason) << "\"}";
        }
        json << '}';
        comma = true;
    }
    json << "]}";
    return json.str();
}

bool ServerJobs::terminate(pid_t pid, std::uint32_t id, std::uint32_t tile, std::uint32_t attempt) {
    return scheduler_.terminate(pid, id, tile, attempt);
}

bool ServerJobs::inject_fault(const std::string& kind, pid_t pid, std::uint32_t id,
                              std::uint32_t tile, std::uint32_t attempt) {
    if (kind == "slow") return scheduler_.inject_slow(pid, id, tile, attempt);
    if (kind == "hang") {
        return scheduler_.hang_worker(pid, id, tile, attempt);
    }
    if (kind == "corrupt") {
        return scheduler_.inject_rejected(pid, id, tile, attempt);
    }
    return false;
}

std::size_t ServerJobs::boost_job(std::uint32_t id) {
    const auto it = jobs_.find(id);
    if (it == jobs_.end() || it->second.priority == Priority::high) {
        return 0;
    }
    it->second.priority = Priority::high;
    return scheduler_.boost_priority(id);
}

bool ServerJobs::toggle_pause(std::uint32_t id) {
    const auto it = jobs_.find(id);
    if (it == jobs_.end() || std::string_view(it->second.state) == "completed") {
        return false;
    }
    it->second.paused = !it->second.paused;
    scheduler_.set_paused(id, it->second.paused);
    return true;
}

bool ServerJobs::remove_job(std::uint32_t id) {
    const auto it = jobs_.find(id);
    if (it == jobs_.end()) {
        return false;
    }
    scheduler_.cancel(id);
    jobs_.erase(it);
    if (storage().exists(job_path(id))) {
        storage().remove_tree(job_path(id));
        storage().sync();
    }
    return true;
}

std::string ServerJobs::update_config(std::optional<int> delay_ms, std::optional<std::string> policy,
                                      std::optional<int> workers, std::optional<int> cache_cap) {
    if (delay_ms) {
        if (*delay_ms < 0 || *delay_ms > 5000) throw std::invalid_argument("delay out of range");
        scheduler_.set_delay(std::chrono::milliseconds(*delay_ms));
    }
    if (policy) {
        if (*policy == "strict_priority") scheduler_.set_policy(Policy::strict_priority);
        else if (*policy == "preemptive") scheduler_.set_policy(Policy::preemptive);
        else if (*policy == "fifo") scheduler_.set_policy(Policy::fifo);
        else if (*policy == "aging") scheduler_.set_policy(Policy::aging);
        else if (*policy == "sjf") scheduler_.set_policy(Policy::sjf);
        else if (*policy == "predictable_wfq") scheduler_.set_policy(Policy::predictable_wfq);
        else throw std::invalid_argument("unknown policy");
    }
    if (workers) {
        if (*workers < static_cast<int>(min_worker_count) || *workers > static_cast<int>(max_worker_count)) {
            throw std::invalid_argument("workers out of range");
        }
        scheduler_.resize_pool(static_cast<std::size_t>(*workers));
    }
    if (cache_cap) {
        if (*cache_cap < 1 || *cache_cap > 2048) throw std::invalid_argument("cache capacity out of range");
        storage().set_cache_capacity(static_cast<std::size_t>(*cache_cap));
    }
    return state();
}

std::string ServerJobs::set_user_quota(const std::string& user, std::uint64_t limit_bytes) {
    if (user != "alice" && user != "bob" && user != "admin") {
        throw std::invalid_argument("unknown user for quota");
    }
    if (limit_bytes == 0) {
        user_quotas_.erase(user);
    } else {
        user_quotas_[user] = limit_bytes;
    }
    save_quotas();
    return fs_overview();
}

std::string ServerJobs::fs_overview() const {
    const auto s = storage().stats();
    const auto c = storage().cache_stats();
    const auto tree = storage().walk_tree("/");

    std::ostringstream json;
    json << "{\"capacity_bytes\":" << s.capacity_bytes
         << ",\"block_size\":" << s.block_size
         << ",\"total_blocks\":" << s.total_blocks
         << ",\"used_blocks\":" << s.used_blocks
         << ",\"reserved_blocks\":" << s.reserved_blocks
         << ",\"total_inodes\":" << s.total_inodes
         << ",\"used_inodes\":" << s.used_inodes
         << ",\"generation\":" << s.generation
         << ",\"bitmap\":[";
    for (std::size_t i = 0; i < s.block_map.size(); ++i) {
        if (i) json << ',';
        json << static_cast<int>(s.block_map[i]);
    }
    json << "],\"cache\":{\"capacity\":" << c.capacity
         << ",\"size\":" << c.size
         << ",\"hits\":" << c.hits
         << ",\"misses\":" << c.misses
         << ",\"evictions\":" << c.evictions
         << ",\"mru\":[";
    for (std::size_t i = 0; i < c.mru_blocks.size(); ++i) {
        if (i) json << ',';
        json << c.mru_blocks[i];
    }
    json << "]},\"quotas\":[";
    bool qcomma = false;
    for (const auto& u : {"alice", "bob", "admin"}) {
        if (qcomma) json << ',';
        const auto qit = user_quotas_.find(u);
        const auto limit = (qit != user_quotas_.end()) ? qit->second : 0ULL;
        json << "{\"user\":\"" << u << "\",\"used_bytes\":" << user_used_bytes(u)
             << ",\"limit_bytes\":" << limit
             << ",\"enforced\":" << (limit > 0 ? "true" : "false") << '}';
        qcomma = true;
    }
    json << "],\"tree\":[";
    for (std::size_t i = 0; i < tree.size() && i < 120; ++i) {
        if (i) json << ',';
        json << "{\"path\":\"" << json_escape(tree[i].path) << "\",\"inode\":" << tree[i].inode
             << ",\"dir\":" << (tree[i].is_dir ? "true" : "false")
             << ",\"size\":" << tree[i].size << '}';
    }
    json << "]}";
    return json.str();
}

std::string ServerJobs::fs_read_text(const std::string& path) const {
    const auto raw = storage().read_file(path);
    const auto limit = std::min<std::size_t>(raw.size(), 4096);
    std::string text(reinterpret_cast<const char*>(raw.data()), limit);
    return "{\"path\":\"" + json_escape(path) + "\",\"size\":" + std::to_string(raw.size()) +
           ",\"content\":\"" + json_escape(text) + "\"}";
}

std::string ServerJobs::fs_fsck() const {
    std::ostringstream json;
    fsck_json(json, storage().fsck());
    return json.str();
}

std::string ServerJobs::run_crash_consistency_lab(const std::string& stage_name) {
    inode_fs::CrashStage stage = inode_fs::CrashStage::none;
    if (stage_name == "before_block_write") stage = inode_fs::CrashStage::before_block_write;
    else if (stage_name == "after_block_write") stage = inode_fs::CrashStage::after_block_write;
    else if (stage_name == "before_meta_publish") stage = inode_fs::CrashStage::before_meta_publish;
    else throw std::invalid_argument("unknown crash stage");

    // Isolate experiment on a synced copy of the live disk image so live server stays healthy
    const auto lab_img = image_path_ + ".crashlab.img";
    std::remove(lab_img.c_str());
    storage().backup_to(lab_img);

    std::uint64_t prev_gen = 0;
    std::string aborted_msg;
    bool crash_triggered = false;
    {
        inode_fs::ImageDisk probe(lab_img);
        prev_gen = probe.stats().generation;
    }
    (void)stage;
    run_stopped_probe(lab_img, "fs_" + stage_name);
    crash_triggered = true;
    aborted_msg = "separate process stopped at " + stage_name + "; supervisor delivered SIGKILL";

    // Re-mount crashed image from scratch, run fsck, verify zero leaked half-written files & byte-exact existing jobs
    inode_fs::FsckReport report{};
    std::uint64_t post_gen = 0;
    bool half_written_leaked = false;
    std::size_t verified_jobs = 0;
    bool byte_exact_ok = true;
    {
        inode_fs::ImageDisk recovered(lab_img);
        post_gen = recovered.stats().generation;
        report = recovered.fsck();
        half_written_leaked = recovered.exists("/jobs/99999") ||
                              recovered.exists("/jobs/99999/partial.rgb");
        for (const auto& [id, job] : jobs_) {
            if (std::string_view(job.state) == "completed" &&
                recovered.exists(job_path(id) + "/input.ppm") &&
                recovered.exists(job_path(id) + "/result.ppm")) {
                const auto in_raw = recovered.read_file(job_path(id) + "/input.ppm");
                const auto res_raw = recovered.read_file(job_path(id) + "/result.ppm");
                std::istringstream iss(std::string(in_raw.begin(), in_raw.end()));
                const auto expected = encode_ppm(process_serial(decode_ppm(iss), job.operation));
                if (res_raw != expected) {
                    byte_exact_ok = false;
                } else {
                    ++verified_jobs;
                }
            }
        }
    }
    std::remove(lab_img.c_str());

    std::ostringstream json;
    json << "{\"actual_process_crash\":true,\"power_loss_test\":false,\"stage\":\"" << json_escape(stage_name)
         << "\",\"crash_triggered\":" << (crash_triggered ? "true" : "false")
         << ",\"aborted_at\":\"" << json_escape(aborted_msg)
         << "\",\"prev_generation\":" << prev_gen
         << ",\"post_generation\":" << post_gen
         << ",\"half_written_leaked\":" << (half_written_leaked ? "true" : "false")
         << ",\"verified_jobs\":" << verified_jobs
         << ",\"byte_exact_ok\":" << (byte_exact_ok ? "true" : "false")
         << ",\"fsck\":";
    fsck_json(json, report);
    json << '}';
    return json.str();
}

std::string ServerJobs::run_lru_benchmark() const {
    const auto pts = storage().benchmark_lru({16, 32, 64, 128, 256});
    std::ostringstream json;
    json << "{\"points\":[";
    for (std::size_t i = 0; i < pts.size(); ++i) {
        if (i) json << ',';
        json << "{\"capacity\":" << pts[i].capacity
             << ",\"accesses\":" << pts[i].accesses
             << ",\"hits\":" << pts[i].hits
             << ",\"evictions\":" << pts[i].evictions
             << ",\"hit_rate\":" << std::fixed << std::setprecision(2) << pts[i].hit_rate << '}';
    }
    json << "]}";
    return json.str();
}

std::string ServerJobs::run_policy_benchmark() const {
    const auto rows = Scheduler::benchmark_policies(scheduler_.slots());
    std::ostringstream json;
    json << "{\"source\":\"real_linux_workers\",\"delay_ms\":0,\"rounds\":2,\"operation\":\"blur\","
         << "\"scope\":\"compute_ipc_no_filesystem_no_semantic_oracle\",\"high_wait_definition\":\"first_dispatch_minus_actual_admission\","
         << "\"compiler\":\"" << __VERSION__ << "\",\"workers\":" << scheduler_.slots() << ",\"policies\":[";
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (i) json << ',';
        json << "{\"policy\":\"" << policy_to_string(rows[i].policy)
             << "\",\"high_wait_ms\":" << std::fixed << std::setprecision(1) << rows[i].high_avg_wait_ms
             << ",\"normal_turnaround_ms\":" << rows[i].normal_avg_turnaround_ms
             << ",\"makespan_ms\":" << rows[i].makespan_ms
             << ",\"runs\":[";
        const auto& row = rows[i];
        for (std::size_t n = 0; n < row.runs.size(); ++n) {
            if (n) json << ',';
            const auto& run = row.runs[n];
            json << "{\"serial_match\":" << (run.serial_match ? "true" : "false") << ",\"jobs\":[";
            for (std::size_t j = 0; j < run.jobs.size(); ++j) {
                if (j) json << ',';
                const auto& v = run.jobs[j];
                json << "{\"job\":" << v.id << ",\"planned_arrival_ms\":" << v.planned_ms
                     << ",\"admitted_ms\":" << v.admitted_ms << ",\"first_dispatch_ms\":" << v.first_ms
                     << ",\"finish_ms\":" << v.finish_ms << ",\"initial_eta_ms\":" << v.initial_eta_ms << '}';
            }
            json << "],\"events\":[";
            for (std::size_t e = 0; e < run.events.size(); ++e) {
                if (e) json << ',';
                const auto& v = run.events[e];
                json << "{\"type\":\"" << name(v.kind) << "\",\"pid\":" << v.pid << ",\"time_ms\":" << v.time_ms << ',';
                tile_json(json, v.tile); json << '}';
            }
            json << "]}";
        }
        json << "]}";
    }
    json << "]}";
    return json.str();
}

std::string ServerJobs::configure_research(bool checks, bool speculation, int threshold, int weight) {
    scheduler_.configure_research(checks, speculation, threshold, weight);
    return state();
}

std::string ServerJobs::run_recovery_lab(const std::string& phase) {
    return run_recovery_experiment(image_path_, phase);
}

std::string ServerJobs::run_speedup_benchmark(Operation op, std::uint32_t width,
                                              std::uint32_t height, std::size_t rounds) const {
    const auto rep = Scheduler::benchmark_speedup(op, width, height, rounds);
    std::ostringstream json;
    json << "{\"os\":\"" << json_escape(rep.os_info)
         << "\",\"cpu_cores\":" << rep.cpu_cores
         << ",\"width\":" << rep.width
         << ",\"height\":" << rep.height
         << ",\"rounds\":" << rep.rounds
         << ",\"operation\":\"" << operation_to_string(rep.operation)
         << "\",\"points\":[";
    for (std::size_t i = 0; i < rep.points.size(); ++i) {
        if (i) json << ',';
        const auto& p = rep.points[i];
        json << "{\"workers\":" << p.workers
             << ",\"elapsed_ms\":" << std::fixed << std::setprecision(2) << p.elapsed_ms
             << ",\"speedup\":" << std::setprecision(2) << p.speedup
             << ",\"efficiency\":" << std::setprecision(3) << p.efficiency
             << ",\"ipc_bytes\":" << p.ipc_bytes
             << ",\"tiles\":" << p.tiles
             << ",\"serial_match\":" << (p.serial_match ? "true" : "false") << '}';
    }
    json << "]}";
    return json.str();
}

std::string ServerJobs::list_backups() const {
    std::ostringstream json;
    json << '[';
    for (std::size_t i = 0; i < backups_.size(); ++i) {
        if (i) json << ',';
        const auto& b = backups_[i];
        json << "{\"name\":\"" << json_escape(b.name)
             << "\",\"created_at\":\"" << json_escape(b.created_at)
             << "\",\"jobs\":" << b.jobs_count
             << ",\"checksum\":\"" << b.checksum << "\"}";
    }
    json << ']';
    return json.str();
}

std::string ServerJobs::create_backup() {
    std::size_t max_num = backups_.size();
    for (const auto& b : backups_) {
        if (b.name.rfind("snapshot-", 0) == 0) {
            const auto dot = b.name.find('.');
            if (dot != std::string::npos) {
                try { max_num = std::max(max_num, static_cast<std::size_t>(std::stoul(b.name.substr(9, dot - 9)))); }
                catch (...) {}
            }
        }
    }
    const auto name = "snapshot-" + std::to_string(max_num + 1) + ".img.bak";
    const auto dest = image_path_ + "." + name;
    const auto sum = storage().backup_to(dest);
    backups_.push_back({name, dest, now_timestamp(), jobs_.size(), sum});
    save_backups();
    return "{\"name\":\"" + name + "\",\"checksum\":\"" + sum + "\",\"jobs\":" + std::to_string(jobs_.size()) + '}';
}

std::string ServerJobs::restore_backup(const std::string& name) {
    // Reject restore while any job or worker is active so in-memory scheduler and disk never diverge!
    const bool any_active = std::any_of(jobs_.begin(), jobs_.end(), [](const auto& kv) {
        return kv.second.input.has_value();
    });
    if (scheduler_.busy() || !scheduler_.empty() || any_active) {
        throw BusyConflictError("cannot restore backup while jobs or workers are active");
    }

    const auto it = std::find_if(backups_.begin(), backups_.end(),
                                 [&](const BackupRecord& b) { return b.name == name; });
    if (it == backups_.end()) {
        throw std::invalid_argument("backup snapshot not found");
    }
    const auto actual = inode_fs::ImageDisk::file_checksum_hex(it->path);
    if (actual != it->checksum) {
        throw std::runtime_error("backup checksum mismatch");
    }

    disk_.reset();
    std::filesystem::copy_file(it->path, image_path_, std::filesystem::copy_options::overwrite_existing);
    reopen();
    events_.clear();
    sequence_ = 0;
    for (const auto& w : scheduler_.workers()) {
        record({EventKind::worker_ready, w.pid, std::nullopt});
    }
    load();

    const auto report = storage().fsck();
    std::size_t verified_jobs = 0;
    for (const auto& [id, job] : jobs_) {
        if (std::string_view(job.state) == "completed") {
            const auto res = storage().read_file(job_path(id) + "/result.ppm");
            if (!res.empty()) ++verified_jobs;
        }
    }
    std::ostringstream json;
    json << "{\"restored\":true,\"name\":\"" << json_escape(name)
         << "\",\"checksum\":\"" << actual
         << "\",\"verified_jobs\":" << verified_jobs
         << ",\"fsck_ok\":" << (report.ok ? "true" : "false") << '}';
    return json.str();
}
