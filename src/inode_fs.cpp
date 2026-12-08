#include "inode_fs.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <csignal>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <limits>
#include <list>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>

namespace inode_fs {
namespace {
constexpr std::uint32_t block_size = 4096;
constexpr auto payload_size = block_size - 4;
constexpr std::uint32_t inode_count = 8192;
constexpr std::uint32_t inode_size = 12;
constexpr std::uint32_t mib = 1024 * 1024;
constexpr std::size_t entry_size = 64;
constexpr std::size_t max_name = entry_size - 5;
constexpr std::size_t slot_header = 16;
constexpr auto directory_reserve = (entry_size * inode_count + payload_size - 1) / payload_size;
constexpr char magic[] = "IMGINO01";
constexpr std::uint32_t root_inode = 1;

enum Type : std::uint32_t { free_inode, regular, directory };

struct Inode {
    std::uint32_t type = free_inode;
    std::uint32_t size = 0;
    std::uint32_t first = 0;
};

struct Written {
    Inode inode;
    std::vector<std::uint32_t> blocks;
};

using Entries = std::map<std::string, std::uint32_t>;

struct File {
    int fd;
    explicit File(int value) : fd(value) {
        if (fd < 0) {
            throw std::system_error(errno, std::generic_category(), "open disk image");
        }
    }
    ~File() { close(fd); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
};

void io_fail(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

void disk_io(int fd, std::uint8_t* dest, const std::uint8_t* source,
             std::size_t size, std::uint64_t offset) {
    std::size_t done = 0;
    while (done < size) {
        const auto at = static_cast<off_t>(offset + done);
        const auto result = source ? pwrite(fd, source + done, size - done, at)
                                   : pread(fd, dest + done, size - done, at);
        if (result < 0 && errno == EINTR) {
            continue;
        }
        if (result < 0) {
            io_fail(source ? "write disk image" : "read disk image");
        }
        if (result == 0) {
            throw std::runtime_error("short disk image I/O");
        }
        done += static_cast<std::size_t>(result);
    }
}

void flush(int fd) {
    while (fsync(fd) < 0) {
        if (errno != EINTR) {
            io_fail("sync disk image");
        }
    }
}

void put(std::uint8_t* dest, std::uint64_t value, unsigned size = 4) {
    for (unsigned i = 0; i < size; ++i) {
        dest[i] = static_cast<std::uint8_t>(value >> (8 * i));
    }
}

std::uint64_t get(const std::uint8_t* bytes, unsigned size = 4) {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i) {
        value |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
    }
    return value;
}

std::uint64_t checksum(const Bytes& slot) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (std::size_t i = 0; i < slot.size(); ++i) {
        if (i < 8 || i >= slot_header) {
            hash = (hash ^ slot[i]) * 1099511628211ULL;
        }
    }
    return hash;
}

bool bit(const Bytes& map, std::uint32_t block) {
    return (map[block / 8] & (1U << (block % 8))) != 0;
}

void mark(Bytes& map, std::uint32_t block, bool used) {
    const auto mask = static_cast<std::uint8_t>(1U << (block % 8));
    auto& cell = map[block / 8];
    cell = used ? cell | mask : cell & ~mask;
}

struct Layout {
    std::uint64_t capacity;
    std::size_t bitmap_size;
    std::size_t slot_size;
    std::uint64_t data_start;
    std::uint32_t blocks;

    explicit Layout(std::uint64_t bytes) : capacity(bytes) {
        if (bytes < mib || bytes > 1024ULL * mib || bytes % mib != 0) {
            throw std::runtime_error("disk image capacity must be 1..1024 MiB");
        }
        bitmap_size = (bytes / block_size + 8) / 8;
        const auto metadata = slot_header + bitmap_size + inode_count * inode_size;
        slot_size = (metadata + block_size - 1) / block_size * block_size;
        data_start = block_size + 2 * slot_size;
        blocks = static_cast<std::uint32_t>((bytes - data_start) / block_size);
    }

    std::uint64_t slot_offset(unsigned slot) const { return block_size + slot * slot_size; }
    std::uint64_t block_offset(std::uint32_t block) const {
        return data_start + static_cast<std::uint64_t>(block - 1) * block_size;
    }
};

std::vector<std::string> parts(const std::string& path) {
    if (path.empty() || path[0] != '/') {
        throw std::runtime_error("image paths must be absolute");
    }
    std::vector<std::string> result;
    std::size_t start = 1;
    while (start < path.size()) {
        auto end = path.find('/', start);
        if (end == std::string::npos) {
            end = path.size();
        }
        auto component = path.substr(start, end - start);
        if (component.empty() || component.size() > max_name || component == "." ||
            component == ".." || component.find('\0') != std::string::npos ||
            (end + 1 == path.size() && end != path.size())) {
            throw std::runtime_error("invalid image path component");
        }
        result.push_back(std::move(component));
        start = end + 1;
    }
    return result;
}

Bytes encode_dir(const Entries& entries) {
    Bytes data(entries.size() * entry_size);
    std::size_t offset = 0;
    for (const auto& [name, inode] : entries) {
        put(data.data() + offset, inode);
        std::copy(name.begin(), name.end(), data.begin() + offset + 4);
        offset += entry_size;
    }
    return data;
}

// O(1) LRU Block Cache for 4096B data blocks (§2.6)
class LruBlockCache {
public:
    explicit LruBlockCache(std::size_t cap = 64) : capacity_(std::max<std::size_t>(1, cap)) {}

    void set_capacity(std::size_t cap) {
        capacity_ = std::max<std::size_t>(1, cap);
        while (order_.size() > capacity_) {
            const auto victim = order_.back().first;
            map_.erase(victim);
            order_.pop_back();
            ++evictions_;
        }
    }

    const std::array<std::uint8_t, block_size>* get(std::uint32_t block_id) {
        trace_.push_back(block_id);
        if (trace_.size() > 4096) {
            trace_.erase(trace_.begin());
        }
        const auto it = map_.find(block_id);
        if (it == map_.end()) {
            ++misses_;
            return nullptr;
        }
        ++hits_;
        order_.splice(order_.begin(), order_, it->second);
        return &it->second->second;
    }

    void put_block(std::uint32_t block_id, const std::array<std::uint8_t, block_size>& data) {
        const auto it = map_.find(block_id);
        if (it != map_.end()) {
            it->second->second = data;
            order_.splice(order_.begin(), order_, it->second);
            return;
        }
        if (order_.size() >= capacity_) {
            const auto victim = order_.back().first;
            map_.erase(victim);
            order_.pop_back();
            ++evictions_;
        }
        order_.emplace_front(block_id, data);
        map_[block_id] = order_.begin();
    }

    void invalidate(std::uint32_t block_id) {
        const auto it = map_.find(block_id);
        if (it != map_.end()) {
            order_.erase(it->second);
            map_.erase(it);
        }
    }

    CacheStats stats() const {
        CacheStats s{};
        s.capacity = capacity_;
        s.size = order_.size();
        s.hits = hits_;
        s.misses = misses_;
        s.evictions = evictions_;
        std::size_t limit = 16;
        for (const auto& entry : order_) {
            if (limit-- == 0) break;
            s.mru_blocks.push_back(entry.first);
        }
        return s;
    }

    const std::vector<std::uint32_t>& trace() const { return trace_; }

private:
    using Entry = std::pair<std::uint32_t, std::array<std::uint8_t, block_size>>;
    std::size_t capacity_;
    std::list<Entry> order_;
    std::unordered_map<std::uint32_t, std::list<Entry>::iterator> map_;
    std::uint64_t hits_ = 0;
    std::uint64_t misses_ = 0;
    std::uint64_t evictions_ = 0;
    std::vector<std::uint32_t> trace_;
};
}

struct ImageDisk::State {
    std::string path;
    File file;
    Layout layout;
    Bytes bitmap;
    Bytes committed_bitmap;
    std::vector<Inode> inodes;
    std::uint64_t generation = 0;
    bool dirty = false;
    CrashStage crash_stage = CrashStage::none;
    bool stop_on_crash = false;
    mutable LruBlockCache cache{64};

    explicit State(const std::string& p, bool create = false, std::uint32_t capacity_mib = 0)
        : path(p),
          file(open(p.c_str(), O_RDWR | O_CLOEXEC | (create ? O_CREAT | O_EXCL : 0), 0600)),
          layout(create ? static_cast<std::uint64_t>(capacity_mib) * mib : disk_size()),
          bitmap(layout.bitmap_size), committed_bitmap(layout.bitmap_size), inodes(inode_count) {
        if (flock(file.fd, LOCK_EX | LOCK_NB) < 0) {
            io_fail("lock disk image");
        }
        if (create) {
            if (ftruncate(file.fd, static_cast<off_t>(layout.capacity)) < 0) {
                io_fail("size disk image");
            }
            std::array<std::uint8_t, block_size> header{};
            std::memcpy(header.data(), magic, sizeof(magic) - 1);
            put(header.data() + 8, block_size);
            put(header.data() + 12, inode_count);
            put(header.data() + 16, layout.capacity, 8);
            put(header.data() + 24, layout.data_start, 8);
            disk_io(file.fd, nullptr, header.data(), header.size(), 0);
            inodes[root_inode].type = directory;
            dirty = true;
            save();
        } else {
            mount();
        }
    }

    std::uint64_t disk_size() const {
        struct stat info{};
        if (fstat(file.fd, &info) < 0) {
            io_fail("stat disk image");
        }
        if (!S_ISREG(info.st_mode)) {
            throw std::runtime_error("disk image must be a regular file");
        }
        return static_cast<std::uint64_t>(info.st_size);
    }

    void mount() {
        std::array<std::uint8_t, block_size> header{};
        disk_io(file.fd, header.data(), nullptr, header.size(), 0);
        if (std::memcmp(header.data(), magic, sizeof(magic) - 1) != 0 ||
            get(header.data() + 8) != block_size || get(header.data() + 12) != inode_count ||
            get(header.data() + 16, 8) != layout.capacity ||
            get(header.data() + 24, 8) != layout.data_start) {
            throw std::runtime_error("invalid inode image superblock");
        }
        for (unsigned index = 0; index < 2; ++index) {
            Bytes slot(layout.slot_size);
            disk_io(file.fd, slot.data(), nullptr, slot.size(), layout.slot_offset(index));
            const auto candidate = get(slot.data(), 8);
            if (candidate <= generation || candidate % 2 != index ||
                get(slot.data() + 8, 8) != checksum(slot)) {
                continue;
            }
            generation = candidate;
            std::copy_n(slot.data() + slot_header, bitmap.size(), bitmap.begin());
            auto* cursor = slot.data() + slot_header + bitmap.size();
            for (auto& inode : inodes) {
                inode = {static_cast<std::uint32_t>(get(cursor)),
                         static_cast<std::uint32_t>(get(cursor + 4)),
                         static_cast<std::uint32_t>(get(cursor + 8))};
                cursor += inode_size;
            }
        }
        if (generation == 0 || inodes[root_inode].type != directory) {
            throw std::runtime_error("no valid inode metadata");
        }
        committed_bitmap = bitmap;
    }

    void save() {
        if (!dirty) {
            return;
        }
        if (generation == std::numeric_limits<std::uint64_t>::max()) {
            throw std::runtime_error("metadata generation exhausted");
        }
        const auto next = generation + 1;
        Bytes slot(layout.slot_size);
        put(slot.data(), next, 8);
        std::copy(bitmap.begin(), bitmap.end(), slot.begin() + slot_header);
        auto* cursor = slot.data() + slot_header + bitmap.size();
        for (const auto& inode : inodes) {
            put(cursor, inode.type);
            put(cursor + 4, inode.size);
            put(cursor + 8, inode.first);
            cursor += inode_size;
        }
        put(slot.data() + 8, checksum(slot), 8);

        flush(file.fd);
        if (crash_stage == CrashStage::before_meta_publish) {
            crash_stage = CrashStage::none;
            if (stop_on_crash) { std::raise(SIGSTOP); _exit(86); }
            throw CrashInjectedError(CrashStage::before_meta_publish,
                                     "injected crash right before publishing metadata slot");
        }
        disk_io(file.fd, nullptr, slot.data(), slot.size(), layout.slot_offset(next % 2));
        flush(file.fd);
        generation = next;
        committed_bitmap = bitmap;
        dirty = false;
    }

    std::array<std::uint8_t, block_size> read_block_cached(std::uint32_t block_id) const {
        if (const auto* hit = cache.get(block_id)) {
            return *hit;
        }
        std::array<std::uint8_t, block_size> contents{};
        disk_io(file.fd, contents.data(), nullptr, contents.size(), layout.block_offset(block_id));
        cache.put_block(block_id, contents);
        return contents;
    }

    std::vector<std::uint32_t> chain(const Inode& inode, Bytes* bytes = nullptr) const {
        if (inode.size > static_cast<std::uint64_t>(layout.blocks) * payload_size) {
            throw std::runtime_error("invalid inode length");
        }
        std::vector<std::uint32_t> ids;
        std::uint32_t current = inode.first;
        if (bytes) {
            bytes->resize(inode.size);
        }
        for (std::size_t offset = 0; offset < inode.size; offset += payload_size) {
            if (current == 0 || current > layout.blocks || !bit(bitmap, current)) {
                throw std::runtime_error("invalid inode block chain");
            }
            ids.push_back(current);
            const auto contents = read_block_cached(current);
            const auto length = std::min<std::size_t>(payload_size, inode.size - offset);
            if (bytes) {
                std::copy_n(contents.data() + 4, length, bytes->begin() + offset);
            }
            current = static_cast<std::uint32_t>(get(contents.data()));
        }
        if (current != 0) {
            throw std::runtime_error("overlong inode block chain");
        }
        return ids;
    }

    void release(const std::vector<std::uint32_t>& ids) {
        for (const auto id : ids) {
            mark(bitmap, id, false);
            cache.invalidate(id);
        }
    }

    Written write_contents(Type type, const Bytes& bytes, bool use_reserve = false) {
        if (bytes.size() > static_cast<std::uint64_t>(layout.blocks) * payload_size) {
            throw std::system_error(ENOSPC, std::generic_category(), "inode image");
        }
        const auto count = (bytes.size() + payload_size - 1) / payload_size;
        const auto reserve = use_reserve || count == 0 ? 0 : directory_reserve;
        std::vector<std::uint32_t> ids;
        ids.reserve(count);
        std::size_t available = 0;
        for (std::uint32_t id = 1; id <= layout.blocks && available < count + reserve; ++id) {
            if (!bit(bitmap, id) && !bit(committed_bitmap, id)) {
                if (available++ < count) {
                    ids.push_back(id);
                }
            }
        }
        if (available < count + reserve) {
            throw std::system_error(ENOSPC, std::generic_category(), "inode image");
        }

        if (!ids.empty() && crash_stage == CrashStage::before_block_write) {
            crash_stage = CrashStage::none;
            if (stop_on_crash) { std::raise(SIGSTOP); _exit(86); }
            throw CrashInjectedError(CrashStage::before_block_write,
                                     "injected crash before writing data blocks");
        }
        for (std::size_t i = 0; i < ids.size(); ++i) {
            std::array<std::uint8_t, block_size> contents{};
            put(contents.data(), i + 1 == ids.size() ? 0 : ids[i + 1]);
            const auto offset = i * payload_size;
            const auto length = std::min<std::size_t>(payload_size, bytes.size() - offset);
            std::copy_n(bytes.data() + offset, length, contents.data() + 4);
            disk_io(file.fd, nullptr, contents.data(), contents.size(), layout.block_offset(ids[i]));
            cache.put_block(ids[i], contents);
        }
        if (!ids.empty() && crash_stage == CrashStage::after_block_write) {
            flush(file.fd);
            crash_stage = CrashStage::none;
            if (stop_on_crash) { std::raise(SIGSTOP); _exit(86); }
            throw CrashInjectedError(CrashStage::after_block_write,
                                     "injected crash after writing data blocks (before metadata publish)");
        }
        for (const auto id : ids) {
            mark(bitmap, id, true);
        }
        return {{type, static_cast<std::uint32_t>(bytes.size()), ids.empty() ? 0 : ids.front()},
                std::move(ids)};
    }

    void replace(std::uint32_t id, Type type, const Bytes& bytes, bool use_reserve = false) {
        const auto old = chain(inodes[id]);
        inodes[id] = write_contents(type, bytes, use_reserve).inode;
        release(old);
        dirty = true;
    }

    Entries read_dir(std::uint32_t id) const {
        if (inodes[id].type != directory || inodes[id].size % entry_size != 0) {
            throw std::runtime_error("expected an image directory");
        }
        Bytes data;
        chain(inodes[id], &data);
        Entries entries;
        for (std::size_t offset = 0; offset < data.size(); offset += entry_size) {
            const auto child = get(data.data() + offset);
            const auto* name = reinterpret_cast<const char*>(data.data() + offset + 4);
            const auto* end = std::find(name, name + entry_size - 4, '\0');
            if (child <= root_inode || child >= inodes.size() ||
                (inodes[child].type != regular && inodes[child].type != directory) ||
                end == name || end == name + entry_size - 4 ||
                !entries.emplace(std::string(name, end), static_cast<std::uint32_t>(child)).second) {
                throw std::runtime_error("invalid inode directory entry");
            }
        }
        return entries;
    }

    std::uint32_t resolve(const std::vector<std::string>& names, std::size_t count) const {
        auto id = root_inode;
        for (std::size_t i = 0; i < count; ++i) {
            const auto entries = read_dir(id);
            const auto found = entries.find(names[i]);
            if (found == entries.end()) {
                throw std::runtime_error("image path does not exist: " + names[i]);
            }
            id = found->second;
        }
        return id;
    }

    std::pair<std::uint32_t, std::string> parent(const std::string& path_str) const {
        const auto names = parts(path_str);
        if (names.empty()) {
            throw std::runtime_error("operation requires a non-root image path");
        }
        return {resolve(names, names.size() - 1), names.back()};
    }

    void write_entry(const std::string& path_str, Type type, const Bytes& bytes) {
        const auto [parent_id, name] = parent(path_str);
        auto entries = read_dir(parent_id);
        const auto found = entries.find(name);
        if (found != entries.end()) {
            if (type != regular || inodes[found->second].type != regular) {
                throw std::runtime_error("image path already exists: " + path_str);
            }
            replace(found->second, type, bytes);
            return;
        }

        const auto vacant = std::find_if(inodes.begin() + root_inode + 1, inodes.end(),
                                         [](const Inode& inode) { return inode.type == free_inode; });
        if (vacant == inodes.end()) {
            throw std::system_error(ENOSPC, std::generic_category(), "inode table");
        }
        const auto id = static_cast<std::uint32_t>(vacant - inodes.begin());
        entries.emplace(name, id);
        const auto new_directory = encode_dir(entries);
        const auto written = write_contents(type, bytes);
        try {
            replace(parent_id, directory, new_directory);
        } catch (...) {
            release(written.blocks);
            throw;
        }
        inodes[id] = written.inode;
    }

    void walk(std::uint32_t dir_id, const std::string& prefix, std::vector<FsEntryInfo>& out) const {
        out.push_back({prefix, dir_id, true, inodes[dir_id].size});
        for (const auto& [name, child] : read_dir(dir_id)) {
            const auto full = prefix == "/" ? "/" + name : prefix + "/" + name;
            if (inodes[child].type == directory) {
                walk(child, full, out);
            } else {
                out.push_back({full, child, false, inodes[child].size});
            }
        }
    }
};

void ImageDisk::format(const std::string& path, std::uint32_t capacity_mib) {
    if (capacity_mib < 1 || capacity_mib > 1024) {
        throw std::runtime_error("disk image capacity must be 1..1024 MiB");
    }
    const State disk(path, true, capacity_mib);
}

std::string ImageDisk::file_checksum_hex(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot open file for checksum: " + path);
    }
    std::uint64_t h1 = 14695981039346656037ULL;
    std::uint64_t h2 = 0x9e3779b97f4a7c15ULL;
    std::array<char, 16384> buf{};
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto n = static_cast<std::size_t>(in.gcount());
        for (std::size_t i = 0; i < n; ++i) {
            const auto b = static_cast<std::uint8_t>(buf[i]);
            h1 = (h1 ^ b) * 1099511628211ULL;
            h2 = ((h2 << 7) | (h2 >> 57)) ^ (b + 0x517cc1b727220a95ULL);
        }
    }
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(16) << h1 << std::setw(16) << h2;
    return oss.str();
}

ImageDisk::ImageDisk(const std::string& path) : state_(std::make_unique<State>(path)) {}
ImageDisk::~ImageDisk() = default;

void ImageDisk::mkdir(const std::string& path) { state_->write_entry(path, directory, {}); }
void ImageDisk::write_file(const std::string& path, const Bytes& bytes) { state_->write_entry(path, regular, bytes); }

Bytes ImageDisk::read_file(const std::string& path) const {
    const auto names = parts(path);
    const auto& inode = state_->inodes[state_->resolve(names, names.size())];
    if (inode.type != regular) {
        throw std::runtime_error("expected a regular image file: " + path);
    }
    Bytes bytes;
    state_->chain(inode, &bytes);
    return bytes;
}

std::vector<std::string> ImageDisk::list(const std::string& path) const {
    const auto names = parts(path);
    const auto entries = state_->read_dir(state_->resolve(names, names.size()));
    std::vector<std::string> result;
    for (const auto& entry : entries) {
        result.push_back(entry.first);
    }
    return result;
}

bool ImageDisk::exists(const std::string& path) const {
    try {
        const auto names = parts(path);
        (void)state_->resolve(names, names.size());
        return true;
    } catch (...) {
        return false;
    }
}

void ImageDisk::remove(const std::string& path) {
    const auto [parent_id, name] = state_->parent(path);
    auto entries = state_->read_dir(parent_id);
    const auto found = entries.find(name);
    if (found == entries.end()) {
        throw std::runtime_error("image path does not exist: " + path);
    }
    const auto id = found->second;
    const auto& inode = state_->inodes[id];
    if (inode.type == directory && !state_->read_dir(id).empty()) {
        throw std::runtime_error("image directory is not empty: " + path);
    }
    const auto ids = state_->chain(inode);
    entries.erase(found);
    state_->replace(parent_id, directory, encode_dir(entries), true);
    state_->release(ids);
    state_->inodes[id] = {};
}

void ImageDisk::remove_tree(const std::string& path) {
    const auto names = parts(path);
    if (names.empty()) {
        throw std::runtime_error("cannot remove root directory");
    }
    const auto id = state_->resolve(names, names.size());
    if (state_->inodes[id].type == directory) {
        for (const auto& [name, child] : state_->read_dir(id)) {
            (void)child;
            remove_tree(path + "/" + name);
        }
    }
    remove(path);
}

void ImageDisk::sync() { state_->save(); }

void ImageDisk::set_cache_capacity(std::size_t blocks) { state_->cache.set_capacity(blocks); }
CacheStats ImageDisk::cache_stats() const { return state_->cache.stats(); }

std::vector<LruBenchPoint> ImageDisk::benchmark_lru(const std::vector<std::size_t>& capacities) const {
    // Use real recorded access sequence if rich enough; otherwise augment with realistic
    // Zipf-like hot/working-set image-tile read sequence so comparison across capacities is clear.
    std::vector<std::uint32_t> seq = state_->cache.trace();
    if (seq.size() < 400) {
        seq.clear();
        seq.reserve(1200);
        std::uint32_t rng = 0x12345678U;
        for (int i = 0; i < 1200; ++i) {
            rng = rng * 1664525U + 1013904223U;
            const auto bucket = rng % 100;
            std::uint32_t blk = 1;
            if (bucket < 55) blk = 1 + (rng >> 8) % 24;        // hot metadata + recent tiles
            else if (bucket < 85) blk = 25 + (rng >> 8) % 56;  // active job working set
            else blk = 81 + (rng >> 8) % 140;                  // cold historical tiles
            seq.push_back(blk);
        }
    }

    std::vector<LruBenchPoint> out;
    for (std::size_t cap : capacities) {
        std::list<std::uint32_t> lru;
        std::unordered_map<std::uint32_t, std::list<std::uint32_t>::iterator> idx;
        std::uint64_t hits = 0, evicts = 0;
        const auto safe_cap = std::max<std::size_t>(1, cap);
        for (std::uint32_t blk : seq) {
            auto it = idx.find(blk);
            if (it != idx.end()) {
                ++hits;
                lru.splice(lru.begin(), lru, it->second);
            } else {
                if (lru.size() >= safe_cap) {
                    idx.erase(lru.back());
                    lru.pop_back();
                    ++evicts;
                }
                lru.push_front(blk);
                idx[blk] = lru.begin();
            }
        }
        out.push_back({
            safe_cap,
            seq.size(),
            hits,
            evicts,
            seq.empty() ? 0.0 : (100.0 * static_cast<double>(hits) / static_cast<double>(seq.size()))
        });
    }
    return out;
}

DiskStats ImageDisk::stats() const {
    DiskStats s{};
    s.capacity_bytes = state_->layout.capacity;
    s.block_size = block_size;
    s.total_blocks = state_->layout.blocks;
    s.reserved_blocks = static_cast<std::uint32_t>(directory_reserve);
    s.total_inodes = inode_count;
    s.generation = state_->generation;

    for (std::uint32_t i = 1; i <= state_->layout.blocks; ++i) {
        if (bit(state_->bitmap, i)) {
            ++s.used_blocks;
        }
    }
    for (const auto& in : state_->inodes) {
        if (in.type != free_inode) {
            ++s.used_inodes;
        }
    }
    // Downsample bitmap to 256 visual buckets for crisp heatmap
    constexpr std::size_t buckets = 256;
    s.block_map.resize(buckets, 0);
    for (std::size_t b = 0; b < buckets; ++b) {
        const auto start = 1U + static_cast<std::uint32_t>((b * state_->layout.blocks) / buckets);
        const auto end = std::max(start + 1U, 1U + static_cast<std::uint32_t>(((b + 1) * state_->layout.blocks) / buckets));
        for (std::uint32_t id = start; id < end && id <= state_->layout.blocks; ++id) {
            if (bit(state_->bitmap, id)) {
                s.block_map[b] = 1;
                break;
            }
        }
    }
    return s;
}

std::vector<FsEntryInfo> ImageDisk::walk_tree(const std::string& root) const {
    std::vector<FsEntryInfo> out;
    const auto names = parts(root);
    const auto id = state_->resolve(names, names.size());
    if (state_->inodes[id].type == directory) {
        state_->walk(id, root, out);
    } else {
        out.push_back({root, id, false, state_->inodes[id].size});
    }
    return out;
}

std::string ImageDisk::backup_to(const std::string& backup_path) {
    sync();
    const auto tmp = backup_path + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error("cannot create backup file: " + backup_path);
    }
    std::vector<std::uint8_t> buf(64 * 1024);
    for (std::uint64_t off = 0; off < state_->layout.capacity; off += buf.size()) {
        const auto chunk = static_cast<std::size_t>(
            std::min<std::uint64_t>(buf.size(), state_->layout.capacity - off));
        disk_io(state_->file.fd, buf.data(), nullptr, chunk, off);
        out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(chunk));
    }
    out.close();
    if (!out) {
        throw std::runtime_error("failed writing backup image");
    }
    if (::rename(tmp.c_str(), backup_path.c_str()) != 0) {
        io_fail("finalize backup image");
    }
    return file_checksum_hex(backup_path);
}

void ImageDisk::set_crash_stage(CrashStage stage, bool stop_process) {
    state_->crash_stage = stage;
    state_->stop_on_crash = stop_process;
}

FsckReport ImageDisk::fsck() const {
    FsckReport report{};
    std::array<std::uint8_t, block_size> header{};
    disk_io(state_->file.fd, header.data(), nullptr, header.size(), 0);
    if (std::memcmp(header.data(), magic, sizeof(magic) - 1) != 0 ||
        get(header.data() + 8) != block_size ||
        get(header.data() + 12) != inode_count ||
        get(header.data() + 16, 8) != state_->layout.capacity ||
        get(header.data() + 24, 8) != state_->layout.data_start) {
        report.superblock_ok = false;
        report.ok = false;
        report.errors.push_back("superblock header mismatch");
    }

    for (unsigned idx = 0; idx < 2; ++idx) {
        Bytes slot(state_->layout.slot_size);
        disk_io(state_->file.fd, slot.data(), nullptr, slot.size(), state_->layout.slot_offset(idx));
        const auto gen = get(slot.data(), 8);
        const bool valid = gen > 0 && (gen % 2 == idx) && (get(slot.data() + 8, 8) == checksum(slot));
        if (idx == 0) { report.slot0_gen = gen; report.slot0_ok = valid; }
        else { report.slot1_gen = gen; report.slot1_ok = valid; }
    }
    report.active_gen = state_->generation;
    if (!report.slot0_ok && !report.slot1_ok) {
        report.ok = false;
        report.errors.push_back("no valid metadata slot checksum");
    }

    std::vector<bool> seen_inode(inode_count, false);
    std::vector<bool> seen_block(state_->layout.blocks + 1, false);
    std::vector<std::uint32_t> stack = {root_inode};

    while (!stack.empty()) {
        const auto id = stack.back();
        stack.pop_back();
        if (id == 0 || id >= inode_count) {
            report.ok = false;
            report.errors.push_back("out-of-range inode reference");
            continue;
        }
        if (seen_inode[id]) {
            report.ok = false;
            report.errors.push_back("cycle or duplicate reference to inode " + std::to_string(id));
            continue;
        }
        seen_inode[id] = true;
        ++report.checked_inodes;
        const auto& inode = state_->inodes[id];
        if (inode.type != regular && inode.type != directory) {
            report.ok = false;
            report.errors.push_back("invalid inode type on inode " + std::to_string(id));
            continue;
        }
        try {
            const auto ids = state_->chain(inode);
            for (const auto blk : ids) {
                ++report.checked_blocks;
                if (blk == 0 || blk > state_->layout.blocks) {
                    report.ok = false;
                    report.errors.push_back("block out of range");
                    continue;
                }
                if (seen_block[blk]) {
                    ++report.cross_linked_blocks;
                    report.ok = false;
                }
                seen_block[blk] = true;
                if (!bit(state_->bitmap, blk)) {
                    ++report.missing_bitmap_bits;
                    report.ok = false;
                }
            }
            if (inode.type == directory) {
                for (const auto& [name, child] : state_->read_dir(id)) {
                    (void)name;
                    stack.push_back(child);
                }
            }
        } catch (const std::exception& e) {
            report.ok = false;
            report.errors.push_back(std::string("inode ") + std::to_string(id) + ": " + e.what());
        }
    }

    for (std::uint32_t blk = 1; blk <= state_->layout.blocks; ++blk) {
        if (bit(state_->bitmap, blk) && !seen_block[blk]) {
            ++report.orphan_blocks;
            report.ok = false;
        }
    }
    return report;
}

}
