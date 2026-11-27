#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace inode_fs {

using Bytes = std::vector<std::uint8_t>;

class ImageDisk {
public:
    static void format(const std::string& path, std::uint32_t capacity_mib);

    explicit ImageDisk(const std::string& path);
    ~ImageDisk();
    ImageDisk(const ImageDisk&) = delete;
    ImageDisk& operator=(const ImageDisk&) = delete;

    void mkdir(const std::string& path);
    void write_file(const std::string& path, const Bytes& bytes);
    Bytes read_file(const std::string& path) const;
    std::vector<std::string> list(const std::string& path) const;
    void remove(const std::string& path);
    void sync();

private:
    struct State;
    std::unique_ptr<State> state_;
};

}
