#pragma once

#include "protocol.hpp"

#include <iosfwd>
#include <string>
#include <utility>

struct Image {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> pixels;
};

Image read_ppm(const std::string& path);
Image decode_ppm(std::istream& input);
std::vector<std::uint8_t> encode_ppm(const Image& image);
void write_ppm(const std::string& path, const Image& image);
std::pair<std::uint32_t, std::uint32_t> output_dimensions(const Image& input, Operation operation);
std::vector<TileHeader> split_tiles(const Image& output, std::uint32_t job_id,
                                    Operation operation);
Tile extract_tile(const Image& image, const TileHeader& header);
Tile extract_worker_input(const Image& input, const TileHeader& output_header);
void apply_tile_operation(Tile& tile);
Image process_serial(const Image& image, Operation operation);
void paste_tile(Image& output, const Tile& tile);
