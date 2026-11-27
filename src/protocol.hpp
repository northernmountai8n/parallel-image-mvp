#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

constexpr std::uint32_t worker_count = 4;
constexpr std::uint32_t tile_edge = 64;
constexpr std::size_t rgb_channels = 3;
constexpr std::size_t max_tile_bytes = tile_edge * tile_edge * rgb_channels;

enum class Operation : std::uint32_t { invert = 1, grayscale = 2 };

struct TileHeader {
    std::uint32_t job_id;
    std::uint32_t tile_id;
    std::uint32_t attempt_id;
    Operation operation;
    std::uint32_t x;
    std::uint32_t y;
    std::uint32_t width;
    std::uint32_t height;
};

inline bool same_task(const TileHeader& a, const TileHeader& b) {
    return a.job_id == b.job_id && a.tile_id == b.tile_id &&
           a.attempt_id == b.attempt_id && a.operation == b.operation &&
           a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

inline std::size_t pixel_bytes(const TileHeader& tile) {
    return static_cast<std::size_t>(tile.width) * tile.height * rgb_channels;
}

struct Tile {
    TileHeader header;
    std::vector<std::uint8_t> pixels;
};
