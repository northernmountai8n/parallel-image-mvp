#include "worker_pool.hpp"
#include "image.hpp"

#include <algorithm>
#include <array>
#include <csignal>
#include <cerrno>
#include <fstream>
#include <poll.h>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>

#include <unistd.h>

extern "C" char** environ;

namespace {
volatile std::sig_atomic_t corrupt_result = 0, slow_result = 0;
void mark_corrupt(int) { corrupt_result = 1; }
void mark_slow(int) { slow_result = 1; }

[[noreturn]] void system_failure(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

void send_tile(int fd, const Tile& tile) {
    TileHeader header = tile.header;
    iovec buffers[] = {{&header, sizeof(header)},
                       {const_cast<std::uint8_t*>(tile.pixels.data()), tile.pixels.size()}};
    msghdr message{};
    message.msg_iov = buffers;
    message.msg_iovlen = 2;
    ssize_t written;
    do {
        written = sendmsg(fd, &message, MSG_NOSIGNAL);
    } while (written < 0 && errno == EINTR);
    if (written < 0) {
        system_failure("sendmsg");
    }
    if (static_cast<std::size_t>(written) != sizeof(header) + tile.pixels.size()) {
        throw std::runtime_error("incomplete tile packet");
    }
}

std::optional<Tile> receive_tile(int fd, bool expect_halo) {
    TileHeader header{};
    std::array<std::uint8_t, max_dispatch_tile_bytes> pixels{};
    iovec buffers[] = {{&header, sizeof(header)}, {pixels.data(), pixels.size()}};
    msghdr message{};
    message.msg_iov = buffers;
    message.msg_iovlen = 2;
    ssize_t length;
    do {
        length = recvmsg(fd, &message, 0);
    } while (length < 0 && errno == EINTR);
    if (length < 0 && errno == ECONNRESET) {
        return std::nullopt;
    }
    if (length < 0) {
        system_failure("recvmsg");
    }
    if (length == 0) {
        return std::nullopt;
    }
    const auto expected_pixels = expect_halo ? dispatch_pixel_bytes(header) : pixel_bytes(header);
    if ((message.msg_flags & MSG_TRUNC) ||
        static_cast<std::size_t>(length) < sizeof(header) ||
        header.width == 0 || header.width > tile_edge ||
        header.height == 0 || header.height > tile_edge ||
        header.halo > max_halo_radius ||
        !valid_operation(header.operation) ||
        static_cast<std::size_t>(length) != sizeof(header) + expected_pixels) {
        throw std::runtime_error("invalid tile packet");
    }
    return Tile{header, {pixels.begin(), pixels.begin() + expected_pixels}};
}

int worker_loop(int fd, std::chrono::milliseconds delay) {
    std::signal(SIGUSR1, mark_corrupt);
    std::signal(SIGUSR2, mark_slow);
    try {
        while (auto tile = receive_tile(fd, true)) {
            const auto effective_delay = tile->header.delay_override_ms == use_default_delay
                ? delay
                : std::chrono::milliseconds(std::min<std::uint32_t>(tile->header.delay_override_ms, 5000U));
            if (effective_delay.count() > 0) {
                // A stopped process should not consume its entire demonstration delay.
                for (auto left = effective_delay; left.count() > 0; ) {
                    const auto step = std::min(left, std::chrono::milliseconds(10));
                    std::this_thread::sleep_for(step);
                    left -= step;
                }
            }
            apply_tile_operation(*tile);
            if (slow_result) {
                slow_result = 0;
                std::this_thread::sleep_for(std::chrono::milliseconds(900));
            }
            if (corrupt_result && !tile->pixels.empty()) {
                corrupt_result = 0;
                tile->pixels[0] ^= 1;
            }
            send_tile(fd, *tile);
        }
        return 0;
    } catch (...) {
        return 1;
    }
}
}

ProcStats read_proc_stats(pid_t pid) {
    ProcStats stats{};
    if (pid <= 0) {
        return stats;
    }
    {
        std::ifstream status("/proc/" + std::to_string(pid) + "/status");
        std::string line;
        while (std::getline(status, line)) {
            if (line.rfind("VmRSS:", 0) == 0) {
                std::istringstream iss(line.substr(6));
                iss >> stats.rss_kb;
                break;
            }
        }
    }
    {
        std::ifstream stat_file("/proc/" + std::to_string(pid) + "/stat");
        std::string content;
        if (std::getline(stat_file, content)) {
            const auto rparen = content.rfind(')');
            if (rparen != std::string::npos && rparen + 2 < content.size()) {
                stats.state = content[rparen + 2];
            }
        }
    }
    return stats;
}

int worker_process_main(std::chrono::milliseconds delay) {
    return worker_loop(STDIN_FILENO, delay);
}

WorkerPool::WorkerPool(std::chrono::milliseconds delay, std::size_t count)
    : delay_(delay), workers_(std::max<std::size_t>(min_worker_count, std::min<std::size_t>(max_worker_count, count))) {
    try {
        for (auto& worker : workers_) {
            start(worker);
        }
    } catch (...) {
        cleanup();
        throw;
    }
}

void WorkerPool::start(Worker& worker) {
    int endpoints[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, endpoints) < 0) {
        system_failure("socketpair");
    }
    pid_t pid = -1;
    posix_spawn_file_actions_t actions;
    auto argument = std::to_string(delay_.count());
    char program[] = "image_mvp";
    char worker_flag[] = "--worker-internal";
    char* argv[] = {program, worker_flag, argument.data(), nullptr};
    int error = posix_spawn_file_actions_init(&actions);
    if (!error) {
        error = posix_spawn_file_actions_adddup2(&actions, endpoints[1], STDIN_FILENO);
        if (!error) {
            error = posix_spawn(&pid, "/proc/self/exe", &actions, nullptr, argv, environ);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    close(endpoints[1]);
    if (error) {
        close(endpoints[0]);
        throw std::system_error(error, std::generic_category(), "posix_spawn");
    }
    worker = {pid, endpoints[0], std::nullopt, {}, 0, 0, false};
}

int WorkerPool::reap(Worker& worker) {
    if (worker.fd >= 0) {
        close(worker.fd);
        worker.fd = -1;
    }
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(worker.pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0) {
        system_failure("waitpid");
    }
    worker = {};
    return status;
}

std::vector<pid_t> WorkerPool::resize(std::size_t target_count) {
    target_count = std::max<std::size_t>(min_worker_count, std::min<std::size_t>(2 * max_worker_count, target_count));
    std::vector<pid_t> spawned;
    while (workers_.size() < target_count) {
        Worker w{};
        start(w);
        spawned.push_back(w.pid);
        workers_.push_back(std::move(w));
    }
    while (workers_.size() > target_count) {
        auto it = std::find_if(workers_.rbegin(), workers_.rend(),
                               [](const Worker& w) { return !w.current; });
        if (it == workers_.rend()) {
            break; // Do not forcibly kill busy workers during scale-down
        }
        auto base = std::prev(it.base());
        reap(*base);
        workers_.erase(base);
    }
    return spawned;
}

WorkerPool::~WorkerPool() {
    cleanup();
}

void WorkerPool::cleanup() noexcept {
    for (const auto& worker : workers_) {
        if (worker.pid > 0 && (worker.suspended || worker.hung)) kill(worker.pid, SIGCONT);
        if (worker.fd >= 0) {
            close(worker.fd);
        }
    }
    for (const auto& worker : workers_) {
        if (worker.pid > 0) {
            while (waitpid(worker.pid, nullptr, 0) < 0 && errno == EINTR) {}
        }
    }
}

bool WorkerPool::dispatch(Worker& worker, const Tile& tile) {
    if (worker.current) {
        throw std::logic_error("worker already holds a tile");
    }
    try {
        send_tile(worker.fd, tile);
    } catch (const std::system_error& error) {
        const auto code = error.code();
        if (code == std::errc::broken_pipe || code == std::errc::connection_reset ||
            code == std::errc::not_connected) {
            return false;
        }
        throw;
    }
    worker.current = tile.header;
    worker.dispatch_time = std::chrono::steady_clock::now();
    worker.ipc_bytes += sizeof(TileHeader) + tile.pixels.size();
    worker.hung = false;
    return true;
}

Worker* WorkerPool::wait_ready(int timeout_ms) {
    std::vector<pollfd> descriptors(workers_.size());
    for (std::size_t i = 0; i < workers_.size(); ++i) {
        descriptors[i] = {workers_[i].fd, static_cast<short>(workers_[i].suspended ? 0 : POLLIN), 0};
    }
    int ready;
    do {
        ready = poll(descriptors.data(), descriptors.size(), timeout_ms);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0) {
        system_failure("poll");
    }
    for (std::size_t i = 0; i < descriptors.size(); ++i) {
        if (descriptors[i].revents) {
            return &workers_[i];
        }
    }
    return nullptr;
}

std::optional<Tile> WorkerPool::collect(const Worker& worker) {
    return receive_tile(worker.fd, false);
}
