#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace inode_fs {

using Bytes = std::vector<std::uint8_t>;

enum class CrashStage { none, before_block_write, after_block_write, before_meta_publish };

struct CrashInjectedError : public std::runtime_error {
    CrashStage stage;
    CrashInjectedError(CrashStage s, const std::string& msg)
        : std::runtime_error(msg), stage(s) {}
};

struct FsckReport {
    bool ok = true;
    bool superblock_ok = true;
    bool slot0_ok = false;
    bool slot1_ok = false;
    std::uint64_t slot0_gen = 0;
    std::uint64_t slot1_gen = 0;
    std::uint64_t active_gen = 0;
    std::uint32_t checked_inodes = 0;
    std::uint32_t checked_blocks = 0;
    std::uint32_t orphan_blocks = 0;
    std::uint32_t cross_linked_blocks = 0;
    std::uint32_t missing_bitmap_bits = 0;
    std::vector<std::string> errors;
};

struct CacheStats {
    std::size_t capacity = 64;
    std::size_t size = 0;
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t evictions = 0;
    std::vector<std::uint32_t> mru_blocks;
};

struct LruBenchPoint {
    std::size_t capacity = 0;
    std::uint64_t accesses = 0;
    std::uint64_t hits = 0;
    std::uint64_t evictions = 0;
    double hit_rate = 0.0;
};

struct FsEntryInfo {
    std::string path;
    std::uint32_t inode = 0;
    bool is_dir = false;
    std::uint32_t size = 0;
};

struct DiskStats {
    std::uint64_t capacity_bytes = 0;
    std::uint32_t block_size = 4096;
    std::uint32_t total_blocks = 0;
    std::uint32_t used_blocks = 0;
    std::uint32_t reserved_blocks = 0;
    std::uint32_t total_inodes = 0;
    std::uint32_t used_inodes = 0;
    std::uint64_t generation = 0;
    std::vector<std::uint8_t> block_map; // 0=free, 1=used (sampled/full)
};

class ImageDisk {
public:
    static void format(const std::string& path, std::uint32_t capacity_mib);
    static std::string file_checksum_hex(const std::string& path);

    explicit ImageDisk(const std::string& path);
    ~ImageDisk();
    ImageDisk(const ImageDisk&) = delete;
    ImageDisk& operator=(const ImageDisk&) = delete;

    void mkdir(const std::string& path);
    void write_file(const std::string& path, const Bytes& bytes);
    Bytes read_file(const std::string& path) const;
    std::vector<std::string> list(const std::string& path) const;
    bool exists(const std::string& path) const;
    void remove(const std::string& path);
    void remove_tree(const std::string& path);
    void sync();

    // §2.6 Extensions & OS Inspection
    void set_cache_capacity(std::size_t blocks);
    CacheStats cache_stats() const;
    std::vector<LruBenchPoint> benchmark_lru(const std::vector<std::size_t>& capacities) const;
    DiskStats stats() const;
    std::vector<FsEntryInfo> walk_tree(const std::string& root = "/") const;
    std::string backup_to(const std::string& backup_path);
    void set_crash_stage(CrashStage stage, bool stop_process = false);
    FsckReport fsck() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

}
