#pragma once

#include "protocol.hpp"

#include <iosfwd>
#include <string>

struct Image {
    std::uint32_t width;
    std::uint32_t height;
    std::vector<std::uint8_t> pixels;
};

Image read_ppm(const std::string& path);
Image decode_ppm(std::istream& input);
std::vector<std::uint8_t> encode_ppm(const Image& image);
void write_ppm(const std::string& path, const Image& image);
std::vector<TileHeader> split_tiles(const Image& image, std::uint32_t job_id,
                                   Operation operation);
Tile extract_tile(const Image& image, const TileHeader& header);
void paste_tile(Image& output, const Tile& tile);
