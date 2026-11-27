#include "inode_fs.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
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
}

struct ImageDisk::State {
    File file;
    Layout layout;
    Bytes bitmap;
    Bytes committed_bitmap;
    std::vector<Inode> inodes;
    std::uint64_t generation = 0;
    bool dirty = false;

    explicit State(const std::string& path, bool create = false, std::uint32_t capacity_mib = 0)
        : file(open(path.c_str(), O_RDWR | O_CLOEXEC | (create ? O_CREAT | O_EXCL : 0), 0600)),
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

        // Keep the last published data intact until a new metadata slot is flushed.
        flush(file.fd);
        disk_io(file.fd, nullptr, slot.data(), slot.size(), layout.slot_offset(next % 2));
        flush(file.fd);
        generation = next;
        committed_bitmap = bitmap;
        dirty = false;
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
            std::array<std::uint8_t, block_size> contents;
            const auto length = std::min<std::size_t>(payload_size, inode.size - offset);
            disk_io(file.fd, contents.data(), nullptr, bytes ? length + 4 : 4,
                    layout.block_offset(current));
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

        for (std::size_t i = 0; i < ids.size(); ++i) {
            std::array<std::uint8_t, block_size> contents;
            put(contents.data(), i + 1 == ids.size() ? 0 : ids[i + 1]);
            const auto offset = i * payload_size;
            const auto length = std::min<std::size_t>(payload_size, bytes.size() - offset);
            std::copy_n(bytes.data() + offset, length, contents.data() + 4);
            disk_io(file.fd, nullptr, contents.data(), length + 4, layout.block_offset(ids[i]));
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

    std::pair<std::uint32_t, std::string> parent(const std::string& path) const {
        const auto names = parts(path);
        if (names.empty()) {
            throw std::runtime_error("operation requires a non-root image path");
        }
        return {resolve(names, names.size() - 1), names.back()};
    }

    void write_entry(const std::string& path, Type type, const Bytes& bytes) {
        const auto [parent_id, name] = parent(path);
        auto entries = read_dir(parent_id);
        const auto found = entries.find(name);
        if (found != entries.end()) {
            if (type != regular || inodes[found->second].type != regular) {
                throw std::runtime_error("image path already exists: " + path);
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
        // Publish the namespace change only after both the file and directory are ready.
        const auto written = write_contents(type, bytes);
        try {
            replace(parent_id, directory, new_directory);
        } catch (...) {
            release(written.blocks);
            throw;
        }
        inodes[id] = written.inode;
    }
};

void ImageDisk::format(const std::string& path, std::uint32_t capacity_mib) {
    if (capacity_mib < 1 || capacity_mib > 1024) {
        throw std::runtime_error("disk image capacity must be 1..1024 MiB");
    }
    const State disk(path, true, capacity_mib);
}

ImageDisk::ImageDisk(const std::string& path) : state_(std::make_unique<State>(path)) {}
ImageDisk::~ImageDisk() = default;

void ImageDisk::mkdir(const std::string& path) {
    state_->write_entry(path, directory, {});
}

void ImageDisk::write_file(const std::string& path, const Bytes& bytes) {
    state_->write_entry(path, regular, bytes);
}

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

void ImageDisk::sync() {
    state_->save();
}

}
