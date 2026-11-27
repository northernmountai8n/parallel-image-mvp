#include "server_jobs.hpp"

#include <algorithm>
#include <charconv>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
using inode_fs::Bytes;
constexpr std::size_t max_active = 8;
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

const char* operation_name(Operation operation) {
    return operation == Operation::grayscale ? "grayscale" : "invert";
}

const char* priority_name(Priority priority) { return priority == Priority::high ? "high" : "normal"; }

const char* name(EventKind kind) {
    switch (kind) {
    case EventKind::worker_ready: return "worker_ready";
    case EventKind::job_queued: return "job_queued";
    case EventKind::dispatch: return "dispatch";
    case EventKind::commit: return "commit";
    case EventKind::worker_exit: return "worker_exit";
    case EventKind::requeue: return "requeue";
    case EventKind::rejected: return "rejected";
    }
    return "unknown";
}

void tile_json(std::ostringstream& json, const TileHeader& tile) {
    json << "\"job\":" << tile.job_id << ",\"tile\":" << tile.tile_id
         << ",\"attempt\":" << tile.attempt_id << ",\"x\":" << tile.x << ",\"y\":" << tile.y
         << ",\"width\":" << tile.width << ",\"height\":" << tile.height;
}

Bytes bytes(const std::string& text) { return {text.begin(), text.end()}; }
}

ServerJobs::ServerJobs(std::string image_path, std::chrono::milliseconds delay)
    : image_path_(std::move(image_path)), disk_(std::make_unique<inode_fs::ImageDisk>(image_path_)),
      scheduler_([&](const Tile& tile) { store(tile); },
                 [&](const JobEvent& event) { record(event); },
                 [&](std::uint32_t id, const std::string& error) { fail(id, error); }, delay) {
    load();
}

void ServerJobs::load() {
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
        const auto operation = meta["operation"] == "grayscale" ? Operation::grayscale : Operation::invert;
        const auto priority = meta["priority"] == "high" ? Priority::high : Priority::normal;
        const bool done = meta["state"] == "completed";
        const auto& saved_owner = meta["owner"];
        const auto owner = saved_owner == "alice" || saved_owner == "bob" || saved_owner == "admin"
            ? saved_owner : "local";
        Job job{owner, operation, priority, done ? "completed" : "failed",
                width, height, std::nullopt, {}, {}, 0};
        const auto headers = split_tiles({width, height, {}}, id, operation);
        for (const auto& header : headers) {
            job.tiles.push_back({header, done ? "completed" : "waiting", 0});
        }
        job.done = done ? headers.size() : 0;
        jobs_.emplace(id, std::move(job));
    }
}

void ServerJobs::tick() {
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
    text << "job=" << id << "\nowner=" << job.owner << "\noperation=" << operation_name(job.operation)
         << "\npriority=" << priority_name(job.priority) << "\nwidth=" << job.width
         << "\nheight=" << job.height << "\ntile_edge=" << tile_edge << "\nstate=" << state << '\n';
    storage().write_file(job_path(id) + "/meta.txt", bytes(text.str()));
}

std::uint32_t ServerJobs::submit(const std::string& owner, const std::string& data, Image input,
                                 Operation operation, Priority priority) {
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
    Job job{owner, operation, priority, "queued", input.width, input.height, std::move(input),
            {}, {}, 0};
    job.output = {job.width, job.height, Bytes(job.input->pixels.size())};
    for (const auto& header : split_tiles(*job.input, id, operation)) {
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
    scheduler_.submit(id, *stored.input, operation, priority);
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
    events_.push_back({++sequence_, elapsed, event});
    if (events_.size() > max_events) {
        events_.pop_front();
    }
    if (!event.tile || event.kind == EventKind::rejected) {
        return;
    }
    auto& job = jobs_.at(event.tile->job_id);
    auto& tile = job.tiles.at(event.tile->tile_id);
    tile.header = *event.tile;
    if (event.kind == EventKind::dispatch) {
        job.state = "running";
        tile.state = "running";
        tile.pid = event.pid;
    } else if (event.kind == EventKind::requeue) {
        tile.state = "retry";
        tile.pid = 0;
    } else if (event.kind == EventKind::commit) {
        tile.state = "completed";
        if (++job.done == job.tiles.size()) {
            job.input.reset();
            job.output = {};
        }
    }
}

void ServerJobs::fail(std::uint32_t id, const std::string& reason) {
    auto& job = jobs_.at(id);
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

void ServerJobs::job_json(std::ostringstream& json, std::uint32_t id, const Job& job) const {
    json << "{\"id\":" << id << ",\"owner\":\"" << job.owner << "\",\"status\":\"" << job.state
         << "\",\"priority\":\"" << priority_name(job.priority)
         << "\",\"operation\":\"" << operation_name(job.operation) << "\",\"width\":" << job.width
         << ",\"height\":" << job.height << ",\"total\":" << job.tiles.size()
         << ",\"completed\":" << job.done << '}';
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
    json << "{\"workers\":[";
    bool comma = false;
    for (const auto& worker : scheduler_.workers()) {
        if (comma) { json << ','; }
        json << "{\"pid\":" << worker.pid << ",\"current\":";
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
        json << ",\"signal\":" << value.signal << '}';
        comma = true;
    }
    json << "]}";
    return json.str();
}

bool ServerJobs::terminate(pid_t pid, std::uint32_t id, std::uint32_t tile, std::uint32_t attempt) {
    return scheduler_.terminate(pid, id, tile, attempt);
}
