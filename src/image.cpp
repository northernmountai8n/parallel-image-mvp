#include "image.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <limits>
#include <stdexcept>

namespace {
constexpr std::uint32_t max_image_edge = 4096;
constexpr std::size_t max_header_token = 16;

bool is_space(int value) {
    return value != EOF && std::isspace(static_cast<unsigned char>(value));
}

std::string header_token(std::istream& input) {
    while (true) {
        if (is_space(input.peek())) {
            input.get();
        } else if (input.peek() == '#') {
            input.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
        } else {
            break;
        }
    }
    std::string token;
    while (input.peek() != EOF && !is_space(input.peek()) && input.peek() != '#') {
        if (token.size() == max_header_token) {
            throw std::runtime_error("PPM header token is too long");
        }
        token.push_back(static_cast<char>(input.get()));
    }
    return token;
}

std::uint32_t read_dimension(std::istream& input) {
    const std::string value = header_token(input);
    std::uint32_t number = 0;
    for (char digit : value) {
        if (digit < '0' || digit > '9') {
            throw std::runtime_error("invalid PPM dimension");
        }
        number = number * 10 + static_cast<std::uint32_t>(digit - '0');
        if (number > max_image_edge) {
            throw std::runtime_error("PPM dimensions must be within 1..4096");
        }
    }
    if (number == 0) {
        throw std::runtime_error("PPM dimensions must be within 1..4096");
    }
    return number;
}

std::size_t offset(const Image& image, std::uint32_t x, std::uint32_t y) {
    return (static_cast<std::size_t>(y) * image.width + x) * rgb_channels;
}
}

Image read_ppm(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("cannot open input: " + path);
    }
    return decode_ppm(input);
}

Image decode_ppm(std::istream& input) {
    if (header_token(input) != "P6") {
        throw std::runtime_error("expected a binary P6 PPM image");
    }
    const auto width = read_dimension(input);
    const auto height = read_dimension(input);
    if (header_token(input) != "255" || !is_space(input.get())) {
        throw std::runtime_error("expected PPM Maxval 255 and one raster separator");
    }
    Image image{width, height, std::vector<std::uint8_t>(
        static_cast<std::size_t>(width) * height * rgb_channels)};
    input.read(reinterpret_cast<char*>(image.pixels.data()),
               static_cast<std::streamsize>(image.pixels.size()));
    if (!input || input.peek() != EOF || input.bad()) {
        throw std::runtime_error("PPM pixel data does not match image dimensions");
    }
    return image;
}

std::vector<std::uint8_t> encode_ppm(const Image& image) {
    const auto header = "P6\n" + std::to_string(image.width) + ' ' +
                        std::to_string(image.height) + "\n255\n";
    std::vector<std::uint8_t> bytes;
    bytes.reserve(header.size() + image.pixels.size());
    bytes.insert(bytes.end(), header.begin(), header.end());
    bytes.insert(bytes.end(), image.pixels.begin(), image.pixels.end());
    return bytes;
}

void write_ppm(const std::string& path, const Image& image) {
    std::ofstream output(path, std::ios::binary);
    if (!output) {
        throw std::runtime_error("cannot open output: " + path);
    }
    output << "P6\n" << image.width << ' ' << image.height << "\n255\n";
    output.write(reinterpret_cast<const char*>(image.pixels.data()),
                 static_cast<std::streamsize>(image.pixels.size()));
    output.close();
    if (!output) {
        throw std::runtime_error("cannot write complete output: " + path);
    }
}

std::vector<TileHeader> split_tiles(const Image& image, std::uint32_t job_id,
                                   Operation operation) {
    std::vector<TileHeader> headers;
    for (std::uint32_t y = 0; y < image.height; y += tile_edge) {
        for (std::uint32_t x = 0; x < image.width; x += tile_edge) {
            headers.push_back({job_id, static_cast<std::uint32_t>(headers.size()), 1,
                               operation, x, y,
                               std::min(tile_edge, image.width - x),
                               std::min(tile_edge, image.height - y)});
        }
    }
    return headers;
}

Tile extract_tile(const Image& image, const TileHeader& header) {
    Tile tile{header, std::vector<std::uint8_t>(pixel_bytes(header))};
    const std::size_t row_size = header.width * rgb_channels;
    for (std::uint32_t row = 0; row < header.height; ++row) {
        std::copy_n(image.pixels.data() + offset(image, header.x, header.y + row),
                    row_size, tile.pixels.data() + row_size * row);
    }
    return tile;
}

void paste_tile(Image& output, const Tile& tile) {
    const auto& header = tile.header;
    if (header.x >= output.width || header.y >= output.height ||
        header.width > output.width - header.x || header.height > output.height - header.y ||
        tile.pixels.size() != pixel_bytes(header)) {
        throw std::runtime_error("result tile does not fit the output image");
    }
    const std::size_t row_size = header.width * rgb_channels;
    for (std::uint32_t row = 0; row < header.height; ++row) {
        std::copy_n(tile.pixels.data() + row_size * row, row_size,
                    output.pixels.data() + offset(output, header.x, header.y + row));
    }
}
