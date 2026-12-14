#include "job.hpp"
#include "research_labs.hpp"
#include "disk_commands.hpp"
#include "http_server.hpp"
#include "worker_pool.hpp"

#include <charconv>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
const char* event_name(EventKind kind) {
    switch (kind) {
    case EventKind::worker_ready: return "worker_ready";
    case EventKind::job_queued: return "job_queued";
    case EventKind::dispatch: return "dispatch";
    case EventKind::commit: return "commit";
    case EventKind::preempt: return "preempt";
    case EventKind::resume: return "resume";
    case EventKind::worker_exit: return "worker_exit";
    case EventKind::requeue: return "requeue";
    case EventKind::rejected: return "rejected";
    case EventKind::speculation_started: return "speculation_started";
    case EventKind::duplicate_discarded: return "duplicate_discarded";
    case EventKind::semantic_violation: return "semantic_violation";
    }
    return "unknown";
}

void log_event(const JobEvent& event, std::size_t sequence,
               std::chrono::steady_clock::time_point start) {
    using namespace std::chrono;
    const auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start).count();
    std::cout << event_name(event.kind) << " pid=" << event.pid
              << " seq=" << sequence << " time_ms=" << elapsed;
    if (event.tile) {
        const auto& tile = *event.tile;
        std::cout << " job=" << tile.job_id << " tile=" << tile.tile_id
                  << " attempt=" << tile.attempt_id << " x=" << tile.x
                  << " y=" << tile.y << " width=" << tile.width
                  << " height=" << tile.height;
    } else if (event.job_id) {
        std::cout << " job=" << event.job_id;
    }
    if (event.kind == EventKind::worker_exit) {
        std::cout << " signal=" << event.signal << " exit_code=" << event.exit_code;
    }
    std::cout << '\n';
}

Image blank_output(const Image& input) {
    return {input.width, input.height, std::vector<std::uint8_t>(input.pixels.size())};
}

void save_output(const char* path, const Image& output) {
    write_ppm(path, output);
    std::cout << "image_written width=" << output.width << " height=" << output.height << '\n';
}

std::chrono::milliseconds parse_delay(const char* argument) {
    std::string_view value(argument);
    int delay;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), delay);
    if (result.ec != std::errc{} || result.ptr != value.data() + value.size() ||
        delay < 0 || delay > 5000) {
        throw std::runtime_error("delay must be an integer from 0 to 5000 milliseconds");
    }
    return std::chrono::milliseconds(delay);
}
}

int main(int argc, char** argv) {
    const bool gray = argc == 4 && std::string_view(argv[1]) == "--gray";
    const bool demo = (argc == 6 || argc == 8) && std::string_view(argv[1]) == "--priority-demo";
    std::cout << std::unitbuf;
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--research-probe") return research_probe_main(argv[2], argv[3]);
        if (argc == 3 && std::string_view(argv[1]) == "--worker-internal") {
            return worker_process_main(parse_delay(argv[2]));
        }
        if (argc >= 2 && std::string_view(argv[1]) == "--serve") {
            if (argc != 4 && (argc != 6 || std::string_view(argv[4]) != "--delay-ms")) {
                throw std::runtime_error("usage: image_mvp --serve <disk.img> <port> [--delay-ms N]");
            }
            int port;
            const std::string_view address(argv[3]);
            const auto parsed = std::from_chars(address.data(), address.data() + address.size(), port);
            if (parsed.ec != std::errc{} || parsed.ptr != address.data() + address.size() ||
                port < 0 || port > 65535) {
                throw std::runtime_error("port must be an integer from 0 to 65535");
            }
            const auto delay = argc == 6 ? parse_delay(argv[5]) : std::chrono::milliseconds{};
            serve_http(argv[2], port, delay);
            return 0;
        }
        const auto start = std::chrono::steady_clock::now();
        std::size_t sequence = 0;
        const auto report = [&](const JobEvent& event) { log_event(event, ++sequence, start); };
        if (run_disk_command(argc, argv, report)) {
            return 0;
        }
        if (argc != 3 && !gray && !demo) {
            std::cerr << "Usage: image_mvp [--gray] <input.ppm> <output.ppm>\n"
                      << "       image_mvp --priority-demo <normal.ppm> <normal-out.ppm>"
                         " <high.ppm> <high-out.ppm> [--delay-ms N]\n"
                      << "       image_mvp --fs-init <disk.img> [MiB]\n"
                      << "       image_mvp --fs-mkdir|--fs-ls|--fs-rm <disk.img> </image/path>\n"
                      << "       image_mvp --fs-put <disk.img> <host-input> </image/path>\n"
                      << "       image_mvp --fs-get <disk.img> </image/path> <host-output>\n"
                      << "       image_mvp --store <disk.img> <input.ppm> [--gray]\n"
                      << "       image_mvp --export <disk.img> <job-id> <output.ppm>\n"
                      << "       image_mvp --serve <disk.img> <port> [--delay-ms N]\n";
            return 2;
        }
        if (demo) {
            if (argc == 8 && std::string_view(argv[6]) != "--delay-ms") {
                throw std::runtime_error("expected --delay-ms N");
            }
            const auto delay = argc == 8 ? parse_delay(argv[7]) : std::chrono::milliseconds{};
            const auto normal = read_ppm(argv[2]);
            const auto high = read_ppm(argv[4]);
            if (split_tiles(normal, 1, Operation::invert).size() <= worker_count) {
                throw std::runtime_error("priority demo needs at least five normal tiles");
            }
            if (std::string_view(argv[3]) == argv[5]) {
                throw std::runtime_error("priority demo needs two output paths");
            }
            auto normal_result = blank_output(normal);
            auto high_result = blank_output(high);
            const std::vector<JobRequest> jobs{{normal, Operation::invert},
                {high, Operation::invert, Priority::high, worker_count}};
            run_jobs(jobs, [&](const Tile& tile) {
                paste_tile(tile.header.job_id == 1 ? normal_result : high_result, tile);
            }, report, delay);
            save_output(argv[3], normal_result);
            save_output(argv[5], high_result);
        } else {
            const auto input = read_ppm(argv[gray ? 2 : 1]);
            auto output = blank_output(input);
            const auto operation = gray ? Operation::grayscale : Operation::invert;
            run_jobs({{input, operation}},
                     [&](const Tile& tile) { paste_tile(output, tile); }, report);
            save_output(argv[gray ? 3 : 2], output);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "image_mvp: " << error.what() << '\n';
        return 1;
    }
}
