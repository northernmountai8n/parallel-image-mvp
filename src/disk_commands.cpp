#include "disk_commands.hpp"
#include "inode_fs.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string_view>

namespace {
using inode_fs::Bytes;
using inode_fs::ImageDisk;

std::uint32_t parse_id(std::string_view text, const char* label) {
    std::uint32_t value;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || value == 0) {
        throw std::runtime_error(std::string("invalid ") + label);
    }
    return value;
}

Bytes read_host(const char* path, std::uint64_t limit) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < 0 || static_cast<std::uint64_t>(size) > limit) {
        throw std::runtime_error(std::string("cannot read input or input is too large: ") + path);
    }
    Bytes bytes(static_cast<std::size_t>(size));
    file.seekg(0);
    if (!bytes.empty()) {
        file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    if (!file) {
        throw std::runtime_error(std::string("cannot read complete input: ") + path);
    }
    return bytes;
}

void export_host(const char* path, const Bytes& bytes, const char* image_path) {
    std::error_code error;
    if (std::filesystem::equivalent(path, image_path, error)) {
        throw std::runtime_error("output path points at the disk image");
    }
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        throw std::runtime_error(std::string("cannot create output: ") + path);
    }
    if (!bytes.empty()) {
        file.write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
    }
    file.close();
    if (!file) {
        throw std::runtime_error(std::string("cannot write complete output: ") + path);
    }
}

void store_job(ImageDisk& disk, const char* source, Operation operation, const EventSink& emit) {
    const auto original = read_host(source, 64ULL * 1024 * 1024);
    const std::string pixels(original.begin(), original.end());
    std::istringstream stream(pixels);
    const auto input = decode_ppm(stream);

    std::uint32_t newest = 0;
    for (const auto& name : disk.list("/jobs")) {
        newest = std::max(newest, parse_id(name, "job directory name"));
    }
    if (newest == std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error("job ID range exhausted");
    }
    const auto id = newest + 1;
    const auto directory = "/jobs/" + std::to_string(id);
    disk.mkdir(directory);
    disk.mkdir(directory + "/tiles");
    disk.write_file(directory + "/input.ppm", original);

    Image output{input.width, input.height, Bytes(input.pixels.size())};
    run_jobs({{input, operation}}, [&](const Tile& tile) {
        disk.write_file(directory + "/tiles/" + std::to_string(tile.header.tile_id) + ".rgb",
                        tile.pixels);
        paste_tile(output, tile);
    }, emit, {}, id);
    disk.write_file(directory + "/result.ppm", encode_ppm(output));
    const auto description = "job=" + std::to_string(id) + "\nwidth=" +
        std::to_string(input.width) + "\nheight=" + std::to_string(input.height) +
        "\ntile_edge=" + std::to_string(tile_edge) + "\noperation=" +
        (operation == Operation::invert ? "invert" : "grayscale") + "\nstate=completed\n";
    disk.write_file(directory + "/meta.txt", Bytes(description.begin(), description.end()));
    disk.sync();
    std::cout << "job_saved job=" << id << '\n';
}
}

bool run_disk_command(int argc, char** argv, const EventSink& emit) {
    if (argc < 2) {
        return false;
    }
    const std::string_view option = argv[1];
    if (option == "--fs-init" && (argc == 3 || argc == 4)) {
        const auto capacity = argc == 4 ? parse_id(argv[3], "capacity") : 256;
        ImageDisk::format(argv[2], capacity);
        ImageDisk disk(argv[2]);
        disk.mkdir("/jobs");
        disk.sync();
        return true;
    }
    if (option == "--fs-fsck" && argc == 3) {
        ImageDisk disk(argv[2]);
        const auto r = disk.fsck();
        std::cout << "fsck ok=" << (r.ok ? "true" : "false")
                  << " active_gen=" << r.active_gen
                  << " inodes=" << r.checked_inodes
                  << " blocks=" << r.checked_blocks
                  << " orphans=" << r.orphan_blocks
                  << " cross_linked=" << r.cross_linked_blocks << '\n';
        if (!r.ok) {
            throw std::runtime_error("fsck detected disk inconsistency");
        }
        return true;
    }
    if ((option == "--fs-mkdir" || option == "--fs-ls" || option == "--fs-rm") && argc == 4) {
        ImageDisk disk(argv[2]);
        if (option == "--fs-ls") {
            for (const auto& name : disk.list(argv[3])) {
                std::cout << name << '\n';
            }
        } else {
            if (option == "--fs-mkdir") {
                disk.mkdir(argv[3]);
            } else {
                disk.remove(argv[3]);
            }
            disk.sync();
        }
        return true;
    }
    if ((option == "--fs-put" || option == "--fs-get" || option == "--export") && argc == 5) {
        ImageDisk disk(argv[2]);
        if (option == "--fs-put") {
            disk.write_file(argv[4], read_host(argv[3], 1024ULL * 1024 * 1024));
            disk.sync();
        } else {
            const auto path = option == "--export"
                ? "/jobs/" + std::to_string(parse_id(argv[3], "job ID")) + "/result.ppm" : argv[3];
            export_host(argv[4], disk.read_file(path), argv[2]);
        }
        return true;
    }
    if (option == "--store" && (argc == 4 || (argc == 5 && std::string_view(argv[4]) == "--gray"))) {
        ImageDisk disk(argv[2]);
        store_job(disk, argv[3], argc == 5 ? Operation::grayscale : Operation::invert, emit);
        return true;
    }
    if (option.rfind("--fs-", 0) == 0 || option == "--store" || option == "--export") {
        throw std::runtime_error("invalid disk command arguments; run image_mvp for usage");
    }
    return false;
}
