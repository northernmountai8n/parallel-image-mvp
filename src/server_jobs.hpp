#pragma once

#include "inode_fs.hpp"
#include "scheduler.hpp"

#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

class BusyConflictError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class QuotaExceededError : public std::runtime_error {
public:
    std::uint64_t used_bytes;
    std::uint64_t limit_bytes;
    std::uint64_t needed_bytes;
    QuotaExceededError(std::uint64_t used, std::uint64_t limit, std::uint64_t needed)
        : std::runtime_error("user disk quota exceeded"),
          used_bytes(used), limit_bytes(limit), needed_bytes(needed) {}
};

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
    inode_fs::Bytes input_image(std::uint32_t id) const;
    inode_fs::Bytes result(std::uint32_t id) const;
    std::optional<inode_fs::Bytes> tile(std::uint32_t id, std::uint32_t index) const;
    std::string verify_serial(std::uint32_t id) const;

    bool terminate(pid_t pid, std::uint32_t id, std::uint32_t tile, std::uint32_t attempt);
    bool inject_fault(const std::string& kind, pid_t pid, std::uint32_t id,
                      std::uint32_t tile, std::uint32_t attempt);

    std::size_t boost_job(std::uint32_t id);
    bool toggle_pause(std::uint32_t id);
    bool remove_job(std::uint32_t id);

    std::string update_config(std::optional<int> delay_ms, std::optional<std::string> policy,
                              std::optional<int> workers, std::optional<int> cache_cap);
    std::string set_user_quota(const std::string& user, std::uint64_t limit_bytes);
    std::string fs_overview() const;
    std::string fs_read_text(const std::string& path) const;
    std::string fs_fsck() const;
    std::string run_crash_consistency_lab(const std::string& stage_name);
    std::string run_recovery_lab(const std::string& phase);
    std::size_t completed_count(std::uint32_t id) const { return jobs_.at(id).done; }
    std::size_t resumed_count(std::uint32_t id) const { return jobs_.at(id).resumed_skipped; }
    std::string configure_research(bool checks, bool speculation, int threshold, int weight);
    std::string run_lru_benchmark() const;
    std::string run_policy_benchmark() const;
    std::string run_speedup_benchmark(Operation op, std::uint32_t width,
                                      std::uint32_t height, std::size_t rounds) const;

    std::string list_backups() const;
    std::string create_backup();
    std::string restore_backup(const std::string& name);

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
        bool paused = false;
        std::size_t resumed_skipped = 0;
        std::chrono::steady_clock::time_point submitted_at = std::chrono::steady_clock::now();
        double initial_eta_ms = -1;
        double elapsed_ms = -1;
        std::size_t initial_samples = 0;
        double response_ms = -1;
        bool fresh_submission = false;
    };
    struct Event {
        std::size_t seq;
        long long time_ms;
        JobEvent value;
    };
    struct BackupRecord {
        std::string name;
        std::string path;
        std::string created_at;
        std::size_t jobs_count;
        std::string checksum;
    };

    void load();
    void load_backups();
    void save_backups() const;
    void load_quotas();
    void save_quotas() const;
    std::uint64_t user_used_bytes(const std::string& owner) const;
    std::uint64_t estimate_job_bytes(std::uint32_t width, std::uint32_t height) const;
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
    std::vector<BackupRecord> backups_;
    std::map<std::string, std::uint64_t> user_quotas_;
    std::uint32_t newest_ = 0;
    std::size_t sequence_ = 0;
    const std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
    double response_sum_ms_ = 0;
    std::size_t responses_ = 0, failed_jobs_ = 0, exits_ = 0, violations_ = 0;
    std::size_t preemptions_ = 0, resumes_ = 0;
    std::deque<long long> completion_times_;
    Scheduler scheduler_;
};
