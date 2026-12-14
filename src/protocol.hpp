#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

constexpr std::uint32_t worker_count = 4;
constexpr std::uint32_t min_worker_count = 1;
constexpr std::uint32_t max_worker_count = 8;
constexpr std::uint32_t tile_edge = 64;
constexpr std::uint32_t max_halo_radius = 2;
constexpr std::size_t rgb_channels = 3;
constexpr std::size_t max_tile_bytes = tile_edge * tile_edge * rgb_channels;
constexpr std::size_t max_dispatch_tile_bytes =
    (tile_edge + 2 * max_halo_radius) * (tile_edge + 2 * max_halo_radius) * rgb_channels;
constexpr std::uint32_t use_default_delay = 0xFFFFFFFFU;

enum class Operation : std::uint32_t {
    invert = 1,
    grayscale = 2,
    blur = 3,
    sobel = 4,
    sharpen = 5,
    emboss = 6,
    rotate90 = 7
};

inline bool valid_operation(Operation op) {
    const auto v = static_cast<std::uint32_t>(op);
    return v >= static_cast<std::uint32_t>(Operation::invert) &&
           v <= static_cast<std::uint32_t>(Operation::rotate90);
}

inline std::uint32_t halo_radius(Operation op) {
    switch (op) {
    case Operation::blur: return 2;
    case Operation::sobel:
    case Operation::sharpen:
    case Operation::emboss: return 1;
    case Operation::invert:
    case Operation::grayscale:
    default: return 0;
    }
}

inline const char* operation_to_string(Operation op) {
    switch (op) {
    case Operation::invert: return "invert";
    case Operation::grayscale: return "grayscale";
    case Operation::blur: return "blur";
    case Operation::sobel: return "sobel";
    case Operation::sharpen: return "sharpen";
    case Operation::emboss: return "emboss";
    case Operation::rotate90: return "rotate90";
    }
    return "invert";
}

inline bool parse_operation(std::string_view text, Operation& out) {
    if (text == "invert") { out = Operation::invert; return true; }
    if (text == "grayscale") { out = Operation::grayscale; return true; }
    if (text == "blur") { out = Operation::blur; return true; }
    if (text == "sobel") { out = Operation::sobel; return true; }
    if (text == "sharpen") { out = Operation::sharpen; return true; }
    if (text == "emboss") { out = Operation::emboss; return true; }
    if (text == "rotate90") { out = Operation::rotate90; return true; }
    return false;
}

struct TileHeader {
    std::uint32_t job_id = 0;
    std::uint32_t tile_id = 0;
    std::uint32_t attempt_id = 1;
    Operation operation = Operation::invert;
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t halo = 0;
    std::uint32_t delay_override_ms = use_default_delay;
};

inline bool same_task(const TileHeader& a, const TileHeader& b) {
    return a.job_id == b.job_id && a.tile_id == b.tile_id &&
           a.attempt_id == b.attempt_id && a.operation == b.operation &&
           a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height &&
           a.halo == b.halo;
}

inline std::size_t pixel_bytes(const TileHeader& tile) {
    return static_cast<std::size_t>(tile.width) * tile.height * rgb_channels;
}

inline std::size_t dispatch_pixel_bytes(const TileHeader& tile) {
    const auto padded_w = static_cast<std::size_t>(tile.width) + 2ULL * tile.halo;
    const auto padded_h = static_cast<std::size_t>(tile.height) + 2ULL * tile.halo;
    return padded_w * padded_h * rgb_channels;
}

struct Tile {
    TileHeader header;
    std::vector<std::uint8_t> pixels;
};
