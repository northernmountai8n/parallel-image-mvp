#include "worker_pool.hpp"

#include <cerrno>
#include <poll.h>
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <system_error>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>

#include <unistd.h>

extern "C" char** environ;

namespace {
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

std::optional<Tile> receive_tile(int fd) {
    TileHeader header{};
    std::array<std::uint8_t, max_tile_bytes> pixels{};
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
    if ((message.msg_flags & MSG_TRUNC) ||
        static_cast<std::size_t>(length) < sizeof(header) ||
        header.width == 0 || header.width > tile_edge ||
        header.height == 0 || header.height > tile_edge ||
        (header.operation != Operation::invert && header.operation != Operation::grayscale) ||
        static_cast<std::size_t>(length) != sizeof(header) + pixel_bytes(header)) {
        throw std::runtime_error("invalid tile packet");
    }
    return Tile{header, {pixels.begin(), pixels.begin() + pixel_bytes(header)}};
}

void apply_operation(Tile& tile) {
    if (tile.header.operation == Operation::invert) {
        for (auto& value : tile.pixels) {
            value = static_cast<std::uint8_t>(255 - value);
        }
        return;
    }
    auto& pixels = tile.pixels;
    for (std::size_t i = 0; i < pixels.size(); i += rgb_channels) {
        const auto gray = static_cast<std::uint8_t>(
            (299U * pixels[i] + 587U * pixels[i + 1] + 114U * pixels[i + 2] + 500U) / 1000U);
        pixels[i] = pixels[i + 1] = pixels[i + 2] = gray;
    }
}

int worker_loop(int fd, std::chrono::milliseconds delay) {
    try {
        while (auto tile = receive_tile(fd)) {
            if (delay.count() > 0) {
                std::this_thread::sleep_for(delay);
            }
            apply_operation(*tile);
            send_tile(fd, *tile);
        }
        return 0;
    } catch (...) {
        return 1;
    }
}
}

int worker_process_main(std::chrono::milliseconds delay) {
    return worker_loop(STDIN_FILENO, delay);
}

WorkerPool::WorkerPool(std::chrono::milliseconds delay) : delay_(delay) {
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
    worker = {pid, endpoints[0], std::nullopt};
}

int WorkerPool::reap(Worker& worker) {
    close(worker.fd);
    worker.fd = -1;
    int status;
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

WorkerPool::~WorkerPool() {
    cleanup();
}

void WorkerPool::cleanup() noexcept {
    for (const auto& worker : workers_) {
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
    return true;
}

Worker* WorkerPool::wait_ready(int timeout_ms) {
    std::array<pollfd, worker_count> descriptors{};
    for (std::size_t i = 0; i < workers_.size(); ++i) {
        descriptors[i] = {workers_[i].fd, POLLIN, 0};
    }
    int ready;
    do {
        ready = poll(descriptors.data(), descriptors.size(), timeout_ms);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0) {
        system_failure("poll");
    }
    for (std::size_t i = 0; i < descriptors.size(); ++i) {
        const auto events = descriptors[i].revents;
        if (events) {
            return &workers_[i];
        }
    }
    return nullptr;
}

std::optional<Tile> WorkerPool::collect(const Worker& worker) {
    return receive_tile(worker.fd);
}
