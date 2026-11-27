#pragma once

#include "inode_fs.hpp"
#include "scheduler.hpp"

#include <memory>
#include <mutex>
#include <sstream>

class ServerJobs {
public:
    ServerJobs(std::string image_path, std::chrono::milliseconds delay);

    std::mutex mutex;
    void tick();
    std::uint32_t submit(const std::string& owner, const std::string& data, Image input,
                         Operation operation, Priority priority);
    std::string list(const std::string& owner, bool admin) const;
    std::string status(std::uint32_t id) const;
    std::string state();
    std::string events(std::optional<std::uint32_t> id, std::size_t after) const;
    bool visible(std::uint32_t id, const std::string& owner, bool admin) const;
    bool complete(std::uint32_t id) const;
    inode_fs::Bytes result(std::uint32_t id) const;
    std::optional<inode_fs::Bytes> tile(std::uint32_t id, std::uint32_t index) const;
    bool terminate(pid_t pid, std::uint32_t id, std::uint32_t tile, std::uint32_t attempt);

private:
    struct TileState {
        TileHeader header;
        const char* state = "waiting";
        pid_t pid = 0;
    };
    struct Job {
        std::string owner;
        Operation operation;
        Priority priority;
        const char* state;
        std::uint32_t width;
        std::uint32_t height;
        std::optional<Image> input;
        Image output;
        std::vector<TileState> tiles;
        std::size_t done = 0;
    };
    struct Event {
        std::size_t seq;
        long long time_ms;
        JobEvent value;
    };

    void load();
    void store(const Tile& tile);
    void record(const JobEvent& event);
    void fail(std::uint32_t id, const std::string& reason);
    inode_fs::ImageDisk& storage() const;
    void reopen();
    void describe(std::uint32_t id, const Job& job, const char* state);
    void job_json(std::ostringstream& json, std::uint32_t id, const Job& job) const;

    const std::string image_path_;
    std::unique_ptr<inode_fs::ImageDisk> disk_;
    std::map<std::uint32_t, Job> jobs_;
    std::deque<Event> events_;
    std::uint32_t newest_ = 0;
    std::size_t sequence_ = 0;
    const std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
    Scheduler scheduler_;
};
