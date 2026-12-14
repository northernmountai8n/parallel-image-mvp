#include "image.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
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

std::uint8_t clamp_byte(int v) {
    return static_cast<std::uint8_t>(std::max(0, std::min(255, v)));
}

int gray_pixel(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    return static_cast<int>((299U * r + 587U * g + 114U * b + 500U) / 1000U);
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

std::pair<std::uint32_t, std::uint32_t> output_dimensions(const Image& input, Operation operation) {
    if (operation == Operation::rotate90) {
        return {input.height, input.width};
    }
    return {input.width, input.height};
}

std::vector<TileHeader> split_tiles(const Image& output, std::uint32_t job_id,
                                    Operation operation) {
    std::vector<TileHeader> headers;
    const auto radius = halo_radius(operation);
    for (std::uint32_t y = 0; y < output.height; y += tile_edge) {
        for (std::uint32_t x = 0; x < output.width; x += tile_edge) {
            headers.push_back({job_id, static_cast<std::uint32_t>(headers.size()), 1,
                               operation, x, y,
                               std::min(tile_edge, output.width - x),
                               std::min(tile_edge, output.height - y),
                               radius, use_default_delay});
        }
    }
    return headers;
}

Tile extract_tile(const Image& image, const TileHeader& header) {
    const auto r = header.halo;
    const auto pw = header.width + 2 * r;
    const auto ph = header.height + 2 * r;
    Tile tile{header, std::vector<std::uint8_t>(dispatch_pixel_bytes(header))};
    if (r == 0) {
        const std::size_t row_size = header.width * rgb_channels;
        for (std::uint32_t row = 0; row < header.height; ++row) {
            std::copy_n(image.pixels.data() + offset(image, header.x, header.y + row),
                        row_size, tile.pixels.data() + row_size * row);
        }
        return tile;
    }
    // Extract padded region with edge clamping from original image so tiled neighborhood
    // convolution matches whole-image serial computation byte-for-byte.
    for (std::uint32_t py = 0; py < ph; ++py) {
        const int sy = std::max(0, std::min(static_cast<int>(image.height) - 1,
                                            static_cast<int>(header.y) + static_cast<int>(py) - static_cast<int>(r)));
        for (std::uint32_t px = 0; px < pw; ++px) {
            const int sx = std::max(0, std::min(static_cast<int>(image.width) - 1,
                                                static_cast<int>(header.x) + static_cast<int>(px) - static_cast<int>(r)));
            const auto src = offset(image, static_cast<std::uint32_t>(sx), static_cast<std::uint32_t>(sy));
            const auto dst = (static_cast<std::size_t>(py) * pw + px) * rgb_channels;
            tile.pixels[dst] = image.pixels[src];
            tile.pixels[dst + 1] = image.pixels[src + 1];
            tile.pixels[dst + 2] = image.pixels[src + 2];
        }
    }
    return tile;
}

Tile extract_worker_input(const Image& input, const TileHeader& output_header) {
    if (output_header.operation != Operation::rotate90) {
        return extract_tile(input, output_header);
    }
    // The task header stays in output coordinates. Send the source rectangle in row order.
    auto source = output_header;
    source.x = output_header.y;
    source.y = input.height - output_header.x - output_header.width;
    std::swap(source.width, source.height);
    auto tile = extract_tile(input, source);
    tile.header = output_header;
    return tile;
}

void apply_tile_operation(Tile& tile) {
    const auto& h = tile.header;
    const auto r = h.halo;
    const auto pw = h.width + 2 * r;
    const auto& src = tile.pixels;

    if (h.operation == Operation::rotate90) {
        std::vector<std::uint8_t> out(pixel_bytes(h));
        for (std::uint32_t y = 0; y < h.height; ++y) {
            for (std::uint32_t x = 0; x < h.width; ++x) {
                const auto from = (static_cast<std::size_t>(h.width - 1 - x) * h.height + y) * rgb_channels;
                const auto to = (static_cast<std::size_t>(y) * h.width + x) * rgb_channels;
                std::copy_n(src.data() + from, rgb_channels, out.data() + to);
            }
        }
        tile.pixels = std::move(out);
        return;
    }
    if (h.operation == Operation::invert && r == 0) {
        for (auto& value : tile.pixels) {
            value = static_cast<std::uint8_t>(255 - value);
        }
        return;
    }
    if (h.operation == Operation::grayscale && r == 0) {
        for (std::size_t i = 0; i < tile.pixels.size(); i += rgb_channels) {
            const auto g = static_cast<std::uint8_t>(gray_pixel(tile.pixels[i], tile.pixels[i + 1], tile.pixels[i + 2]));
            tile.pixels[i] = tile.pixels[i + 1] = tile.pixels[i + 2] = g;
        }
        return;
    }

    std::vector<std::uint8_t> out(pixel_bytes(h));
    auto sample = [&](std::uint32_t x, std::uint32_t y, std::size_t c) -> int {
        return src[(static_cast<std::size_t>(y) * pw + x) * rgb_channels + c];
    };
    auto lum = [&](std::uint32_t x, std::uint32_t y) -> int {
        const auto idx = (static_cast<std::size_t>(y) * pw + x) * rgb_channels;
        return gray_pixel(src[idx], src[idx + 1], src[idx + 2]);
    };

    for (std::uint32_t y = 0; y < h.height; ++y) {
        const auto py = y + r;
        for (std::uint32_t x = 0; x < h.width; ++x) {
            const auto px = x + r;
            const auto oi = (static_cast<std::size_t>(y) * h.width + x) * rgb_channels;
            if (h.operation == Operation::blur) {
                for (std::size_t c = 0; c < rgb_channels; ++c) {
                    int sum = 0;
                    for (int dy = -2; dy <= 2; ++dy) {
                        for (int dx = -2; dx <= 2; ++dx) {
                            sum += sample(static_cast<std::uint32_t>(static_cast<int>(px) + dx),
                                          static_cast<std::uint32_t>(static_cast<int>(py) + dy), c);
                        }
                    }
                    out[oi + c] = static_cast<std::uint8_t>((sum + 12) / 25);
                }
            } else if (h.operation == Operation::sobel) {
                const int gx = -lum(px - 1, py - 1) + lum(px + 1, py - 1)
                               - 2 * lum(px - 1, py) + 2 * lum(px + 1, py)
                               - lum(px - 1, py + 1) + lum(px + 1, py + 1);
                const int gy = -lum(px - 1, py - 1) - 2 * lum(px, py - 1) - lum(px + 1, py - 1)
                               + lum(px - 1, py + 1) + 2 * lum(px, py + 1) + lum(px + 1, py + 1);
                const auto mag = clamp_byte(static_cast<int>(std::lround(std::sqrt(static_cast<double>(gx * gx + gy * gy)))));
                out[oi] = out[oi + 1] = out[oi + 2] = mag;
            } else if (h.operation == Operation::sharpen) {
                for (std::size_t c = 0; c < rgb_channels; ++c) {
                    const int v = 5 * sample(px, py, c)
                                  - sample(px - 1, py, c) - sample(px + 1, py, c)
                                  - sample(px, py - 1, c) - sample(px, py + 1, c);
                    out[oi + c] = clamp_byte(v);
                }
            } else if (h.operation == Operation::emboss) {
                const int dr = sample(px + 1, py + 1, 0) - sample(px - 1, py - 1, 0);
                const int dg = sample(px + 1, py + 1, 1) - sample(px - 1, py - 1, 1);
                const int db = sample(px + 1, py + 1, 2) - sample(px - 1, py - 1, 2);
                const auto v = clamp_byte(128 + (dr + dg + db) / 3);
                out[oi] = out[oi + 1] = out[oi + 2] = v;
            }
        }
    }
    tile.pixels = std::move(out);
}

Image process_serial(const Image& image, Operation operation) {
    const auto [width, height] = output_dimensions(image, operation);
    Image output{width, height, std::vector<std::uint8_t>(image.pixels.size())};
    if (operation == Operation::rotate90) {
        for (std::uint32_t y = 0; y < image.height; ++y) {
            for (std::uint32_t x = 0; x < image.width; ++x) {
                std::copy_n(image.pixels.data() + offset(image, x, y), rgb_channels,
                            output.pixels.data() + offset(output, image.height - 1 - y, x));
            }
        }
        return output;
    }
    const auto r = halo_radius(operation);
    auto sample = [&](int x, int y, std::size_t c) -> int {
        const auto cx = static_cast<std::uint32_t>(std::max(0, std::min(static_cast<int>(image.width) - 1, x)));
        const auto cy = static_cast<std::uint32_t>(std::max(0, std::min(static_cast<int>(image.height) - 1, y)));
        return image.pixels[offset(image, cx, cy) + c];
    };
    auto lum = [&](int x, int y) -> int {
        const auto cx = static_cast<std::uint32_t>(std::max(0, std::min(static_cast<int>(image.width) - 1, x)));
        const auto cy = static_cast<std::uint32_t>(std::max(0, std::min(static_cast<int>(image.height) - 1, y)));
        const auto idx = offset(image, cx, cy);
        return gray_pixel(image.pixels[idx], image.pixels[idx + 1], image.pixels[idx + 2]);
    };

    (void)r;
    for (std::uint32_t y = 0; y < image.height; ++y) {
        for (std::uint32_t x = 0; x < image.width; ++x) {
            const auto idx = offset(image, x, y);
            const int ix = static_cast<int>(x), iy = static_cast<int>(y);
            if (operation == Operation::invert) {
                for (std::size_t c = 0; c < rgb_channels; ++c) {
                    output.pixels[idx + c] = static_cast<std::uint8_t>(255 - image.pixels[idx + c]);
                }
            } else if (operation == Operation::grayscale) {
                const auto g = static_cast<std::uint8_t>(gray_pixel(image.pixels[idx], image.pixels[idx + 1], image.pixels[idx + 2]));
                output.pixels[idx] = output.pixels[idx + 1] = output.pixels[idx + 2] = g;
            } else if (operation == Operation::blur) {
                for (std::size_t c = 0; c < rgb_channels; ++c) {
                    int sum = 0;
                    for (int dy = -2; dy <= 2; ++dy) {
                        for (int dx = -2; dx <= 2; ++dx) {
                            sum += sample(ix + dx, iy + dy, c);
                        }
                    }
                    output.pixels[idx + c] = static_cast<std::uint8_t>((sum + 12) / 25);
                }
            } else if (operation == Operation::sobel) {
                const int gx = -lum(ix - 1, iy - 1) + lum(ix + 1, iy - 1)
                               - 2 * lum(ix - 1, iy) + 2 * lum(ix + 1, iy)
                               - lum(ix - 1, iy + 1) + lum(ix + 1, iy + 1);
                const int gy = -lum(ix - 1, iy - 1) - 2 * lum(ix, iy - 1) - lum(ix + 1, iy - 1)
                               + lum(ix - 1, iy + 1) + 2 * lum(ix, iy + 1) + lum(ix + 1, iy + 1);
                const auto mag = clamp_byte(static_cast<int>(std::lround(std::sqrt(static_cast<double>(gx * gx + gy * gy)))));
                output.pixels[idx] = output.pixels[idx + 1] = output.pixels[idx + 2] = mag;
            } else if (operation == Operation::sharpen) {
                for (std::size_t c = 0; c < rgb_channels; ++c) {
                    const int v = 5 * sample(ix, iy, c) - sample(ix - 1, iy, c) - sample(ix + 1, iy, c)
                                  - sample(ix, iy - 1, c) - sample(ix, iy + 1, c);
                    output.pixels[idx + c] = clamp_byte(v);
                }
            } else if (operation == Operation::emboss) {
                const int dr = sample(ix + 1, iy + 1, 0) - sample(ix - 1, iy - 1, 0);
                const int dg = sample(ix + 1, iy + 1, 1) - sample(ix - 1, iy - 1, 1);
                const int db = sample(ix + 1, iy + 1, 2) - sample(ix - 1, iy - 1, 2);
                const auto v = clamp_byte(128 + (dr + dg + db) / 3);
                output.pixels[idx] = output.pixels[idx + 1] = output.pixels[idx + 2] = v;
            }
        }
    }
    return output;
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
