#include "http_server.hpp"
#include "server_jobs.hpp"

#include <httplib.h>

#include <atomic>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <sys/random.h>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace {
using httplib::Request;
using httplib::Response;
constexpr auto upload_limit = 8 * 1024 * 1024;
constexpr auto content_type = "application/json";
volatile std::sig_atomic_t interrupted = 0;

void interrupt(int) { interrupted = 1; }

void message(Response& response, int status, const char* error) {
    response.status = status;
    response.set_content(std::string("{\"error\":\"") + error + "\"}", content_type);
}

void json(Response& response, const std::string& body, int status = 200) {
    response.status = status;
    response.set_content(body, content_type);
}

std::uint32_t number(std::string_view text) {
    std::uint32_t result = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
    if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
        throw std::invalid_argument("invalid numeric parameter");
    }
    return result;
}

int signed_number(std::string_view text) {
    int result = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
    if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
        throw std::invalid_argument("invalid integer parameter");
    }
    return result;
}

std::optional<std::string> load_web_index() {
    std::vector<std::filesystem::path> candidates = {
        std::filesystem::path("web/index.html"),
        std::filesystem::path("../web/index.html")
    };
    std::array<char, 4096> exe_buf{};
    const auto len = readlink("/proc/self/exe", exe_buf.data(), exe_buf.size() - 1);
    if (len > 0) {
        exe_buf[static_cast<std::size_t>(len)] = '\0';
        const auto exe_dir = std::filesystem::path(exe_buf.data()).parent_path();
        candidates.push_back(exe_dir / "web/index.html");
        candidates.push_back(exe_dir.parent_path() / "web/index.html");
    }
    for (const auto& path : candidates) {
        std::ifstream file(path, std::ios::binary);
        if (file) {
            return std::string((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
        }
    }
    return std::nullopt;
}

std::string cookie(const Request& request) {
    const auto header = request.get_header_value("Cookie");
    std::string_view remaining(header);
    while (!remaining.empty()) {
        const auto end = remaining.find(';');
        auto item = remaining.substr(0, end);
        const auto start = item.find_first_not_of(" \t");
        if (start != item.npos) {
            constexpr std::string_view name = "image_session=";
            item.remove_prefix(start);
            if (item.substr(0, name.size()) == name) {
                return std::string(item.substr(name.size()));
            }
        }
        if (end == remaining.npos) {
            break;
        }
        remaining.remove_prefix(end + 1);
    }
    return {};
}

std::string token() {
    std::array<unsigned char, 24> data{};
    std::size_t done = 0;
    while (done < data.size()) {
        const auto n = getrandom(data.data() + done, data.size() - done, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            throw std::runtime_error("could not create a session");
        }
        done += static_cast<std::size_t>(n);
    }
    std::string result;
    for (const auto value : data) {
        constexpr char digits[] = "0123456789abcdef";
        result += digits[value >> 4];
        result += digits[value & 15];
    }
    return result;
}

struct Account {
    std::string name;
    bool admin;
};

struct Session {
    Account account;
    std::chrono::steady_clock::time_point expires;
};

class Routes {
public:
    explicit Routes(ServerJobs& jobs) : jobs_(jobs) {}
    void mount(httplib::Server& server, int port);

private:
    using Action = std::function<void(const Request&, Response&, const Account&)>;
    auto guarded(Action action, bool admin = false);
    void login(const Request& request, Response& response);
    bool requested_job(Response& response, std::uint32_t id, const Account& account);
    std::map<std::string, Session> sessions_;
    ServerJobs& jobs_;
};

auto Routes::guarded(Action action, bool admin) {
    return [this, action = std::move(action), admin](const Request& req, Response& res) {
        std::lock_guard<std::mutex> lock(jobs_.mutex);
        const auto found = sessions_.find(cookie(req));
        if (found == sessions_.end() || found->second.expires <= std::chrono::steady_clock::now()) {
            message(res, 401, "login required");
            return;
        }
        if (admin && !found->second.account.admin) {
            message(res, 403, "administrator required");
            return;
        }
        try {
            action(req, res, found->second.account);
        } catch (const BusyConflictError& error) {
            message(res, 409, error.what());
        } catch (const QuotaExceededError& error) {
            std::ostringstream body;
            body << "{\"error\":\"user disk quota exceeded\",\"quota_exceeded\":true"
                 << ",\"used_bytes\":" << error.used_bytes
                 << ",\"limit_bytes\":" << error.limit_bytes
                 << ",\"needed_bytes\":" << error.needed_bytes << '}';
            json(res, body.str(), 507);
        } catch (const std::invalid_argument&) {
            message(res, 400, "invalid request parameter");
        } catch (const std::length_error&) {
            message(res, 429, "job queue is full");
        } catch (const std::system_error& error) {
            if (error.code() == std::errc::no_space_on_device) {
                message(res, 507, "disk image is full");
            } else {
                std::cerr << error.what() << '\n';
                message(res, 500, "disk I/O error");
            }
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            message(res, 500, "request failed");
        }
    };
}

void Routes::login(const Request& req, Response& res) {
    std::lock_guard<std::mutex> lock(jobs_.mutex);
    const auto name = req.get_param_value("user");
    const auto password = req.get_param_value("password");
    if ((name != "alice" && name != "bob" && name != "admin") || password != name + "-demo") {
        message(res, 401, "invalid credentials");
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        if (it->second.expires <= now) {
            it = sessions_.erase(it);
        } else {
            ++it;
        }
    }
    if (sessions_.size() >= 128) {
        message(res, 429, "too many sessions");
        return;
    }
    const auto session = token();
    sessions_.erase(cookie(req));
    sessions_.emplace(session, Session{{name, name == "admin"}, now + std::chrono::hours(4)});
    res.set_header("Set-Cookie", "image_session=" + session + "; HttpOnly; SameSite=Strict; Path=/");
    json(res, std::string("{\"user\":\"") + name + "\",\"admin\":" +
              (name == "admin" ? "true}" : "false}"));
}

bool Routes::requested_job(Response& res, std::uint32_t id, const Account& account) {
    if (jobs_.visible(id, account.name, account.admin)) {
        return true;
    }
    message(res, 404, "job not found");
    return false;
}

void Routes::mount(httplib::Server& server, int port) {
    const auto suffix = ":" + std::to_string(port);
    server.set_pre_routing_handler([suffix](const Request& req, Response& res) {
        const auto host = req.get_header_value("Host");
        const auto origin = req.get_header_value("Origin");
        if ((host != "127.0.0.1" + suffix && host != "localhost" + suffix) ||
            (!origin.empty() && origin != "http://" + host)) {
            message(res, 403, "local origin required");
            return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });

    server.Get("/", [](const Request&, Response& res) {
        if (const auto html = load_web_index()) {
            res.set_content(*html, "text/html; charset=UTF-8");
        } else {
            res.set_content("Parallel Image Processing API\nPlace web/index.html next to the project root.\n",
                            "text/plain; charset=UTF-8");
        }
    });
    server.Post("/api/login", [this](const Request& req, Response& res) { login(req, res); });
    server.Post("/api/logout", guarded([this](const Request& req, Response& res, const Account&) {
        sessions_.erase(cookie(req));
        res.set_header("Set-Cookie", "image_session=; Max-Age=0; HttpOnly; SameSite=Strict; Path=/");
        json(res, "{}");
    }));
    server.Get("/api/me", guarded([](const Request&, Response& res, const Account& account) {
        json(res, "{\"user\":\"" + account.name + "\",\"admin\":" +
                  (account.admin ? "true}" : "false}"));
    }));
    server.Get("/api/jobs", guarded([this](const Request&, Response& res, const Account& account) {
        json(res, jobs_.list(account.name, account.admin));
    }));
    server.Post("/api/jobs", guarded([this](const Request& req, Response& res, const Account& account) {
        const auto op_str = req.get_param_value("operation");
        const auto priority = req.get_param_value("priority");
        Operation op = Operation::invert;
        if (!parse_operation(op_str, op) || (priority != "normal" && priority != "high")) {
            message(res, 400, "choose an operation and priority");
            return;
        }
        if (req.get_header_value("Content-Type") != "application/octet-stream") {
            message(res, 415, "use application/octet-stream for a P6 PPM");
            return;
        }
        Image image{};
        try {
            std::istringstream stream(req.body);
            image = decode_ppm(stream);
        } catch (const std::runtime_error&) {
            message(res, 422, "invalid P6 PPM image");
            return;
        }
        const auto id = jobs_.submit(account.name, req.body, std::move(image),
            op, priority == "high" ? Priority::high : Priority::normal);
        json(res, "{\"id\":" + std::to_string(id) + '}', 202);
    }));
    server.Get(R"(/api/jobs/(\d+))", guarded([this](const Request& req, Response& res, const Account& a) {
        const auto id = number(req.matches[1].str());
        if (requested_job(res, id, a)) {
            json(res, jobs_.status(id));
        }
    }));
    server.Get(R"(/api/jobs/(\d+)/events)", guarded([this](const Request& req, Response& res, const Account& a) {
        const auto id = number(req.matches[1].str());
        const auto after = req.has_param("after") ? number(req.get_param_value("after")) : 0;
        if (requested_job(res, id, a)) {
            json(res, jobs_.events(id, after));
        }
    }));
    server.Get(R"(/api/jobs/(\d+)/input)", guarded([this](const Request& req, Response& res, const Account& a) {
        const auto id = number(req.matches[1].str());
        if (!requested_job(res, id, a)) return;
        const auto data = jobs_.input_image(id);
        res.set_content(std::string(data.begin(), data.end()), "image/x-portable-pixmap");
    }));
    server.Get(R"(/api/jobs/(\d+)/result)", guarded([this](const Request& req, Response& res, const Account& a) {
        const auto id = number(req.matches[1].str());
        if (!requested_job(res, id, a)) {
            return;
        }
        if (!jobs_.complete(id)) {
            message(res, 409, "result is not ready");
            return;
        }
        const auto data = jobs_.result(id);
        res.set_header("Content-Disposition", "attachment; filename=job-" + std::to_string(id) + ".ppm");
        res.set_content(std::string(data.begin(), data.end()), "image/x-portable-pixmap");
    }));
    server.Get(R"(/api/jobs/(\d+)/tiles/(\d+))", guarded([this](const Request& req, Response& res, const Account& a) {
        const auto id = number(req.matches[1].str());
        if (!requested_job(res, id, a)) {
            return;
        }
        const auto data = jobs_.tile(id, number(req.matches[2].str()));
        if (!data) {
            message(res, 404, "completed tile not found");
            return;
        }
        res.set_content(std::string(data->begin(), data->end()), "application/octet-stream");
    }));
    server.Get(R"(/api/jobs/(\d+)/verify)", guarded([this](const Request& req, Response& res, const Account& a) {
        const auto id = number(req.matches[1].str());
        if (!requested_job(res, id, a)) return;
        if (!jobs_.complete(id)) {
            message(res, 409, "result is not ready");
            return;
        }
        json(res, jobs_.verify_serial(id));
    }));
    server.Post(R"(/api/jobs/(\d+)/boost)", guarded([this](const Request& req, Response& res, const Account& a) {
        const auto id = number(req.matches[1].str());
        if (!requested_job(res, id, a)) return;
        const auto moved = jobs_.boost_job(id);
        json(res, "{\"boosted\":true,\"moved_tiles\":" + std::to_string(moved) + '}');
    }));
    server.Post(R"(/api/jobs/(\d+)/pause)", guarded([this](const Request& req, Response& res, const Account& a) {
        const auto id = number(req.matches[1].str());
        if (!requested_job(res, id, a)) return;
        if (!jobs_.toggle_pause(id)) {
            message(res, 409, "job cannot be paused");
            return;
        }
        json(res, jobs_.status(id));
    }));
    server.Delete(R"(/api/jobs/(\d+))", guarded([this](const Request& req, Response& res, const Account& a) {
        const auto id = number(req.matches[1].str());
        if (!requested_job(res, id, a)) return;
        jobs_.remove_job(id);
        json(res, "{\"deleted\":true}");
    }));

    server.Post("/api/admin/research", guarded([this](const Request& req, Response& res, const Account&) {
        const auto checks = req.get_param_value("semantic_checks");
        const auto spec = req.get_param_value("speculation");
        if ((checks != "0" && checks != "1") || (spec != "0" && spec != "1"))
            throw std::invalid_argument("semantic_checks and speculation must be 0 or 1");
        const int threshold = req.has_param("threshold_ms") ? signed_number(req.get_param_value("threshold_ms")) : 200;
        const int weight = req.has_param("high_weight") ? signed_number(req.get_param_value("high_weight")) : 3;
        json(res, jobs_.configure_research(checks == "1", spec == "1", threshold, weight));
    }, true));
    server.Post("/api/admin/recovery-demo", guarded([this](const Request& req, Response& res, const Account&) {
        json(res, jobs_.run_recovery_lab(req.get_param_value("phase")));
    }, true));

    // Admin Endpoints
    server.Get("/api/admin/state", guarded([this](const Request&, Response& res, const Account&) {
        json(res, jobs_.state());
    }, true));
    server.Get("/api/admin/events", guarded([this](const Request& req, Response& res, const Account&) {
        const auto after = req.has_param("after") ? number(req.get_param_value("after")) : 0;
        json(res, jobs_.events(std::nullopt, after));
    }, true));
    server.Post("/api/admin/terminate", guarded([this](const Request& req, Response& res, const Account&) {
        const auto pid = number(req.get_param_value("pid"));
        const auto id = number(req.get_param_value("job"));
        const auto tile = number(req.get_param_value("tile"));
        const auto attempt = number(req.get_param_value("attempt"));
        if (pid == 0 || pid > static_cast<std::uint32_t>(std::numeric_limits<pid_t>::max()) ||
            !jobs_.terminate(static_cast<pid_t>(pid), id, tile, attempt)) {
            message(res, 409, "worker is no longer running this attempt");
            return;
        }
        json(res, "{\"requested\":true}", 202);
    }, true));
    server.Post("/api/admin/fault", guarded([this](const Request& req, Response& res, const Account&) {
        const auto kind = req.get_param_value("kind");
        const auto pid = number(req.get_param_value("pid"));
        const auto id = number(req.get_param_value("job"));
        const auto tile = number(req.get_param_value("tile"));
        const auto attempt = number(req.get_param_value("attempt"));
        if (pid == 0 || !jobs_.inject_fault(kind, static_cast<pid_t>(pid), id, tile, attempt)) {
            message(res, 409, "fault injection target unavailable");
            return;
        }
        json(res, "{\"injected\":true}", 202);
    }, true));
    server.Post("/api/admin/config", guarded([this](const Request& req, Response& res, const Account&) {
        std::optional<int> delay_ms, workers, cache_cap;
        std::optional<std::string> policy;
        if (req.has_param("delay_ms")) delay_ms = signed_number(req.get_param_value("delay_ms"));
        if (req.has_param("policy")) policy = req.get_param_value("policy");
        if (req.has_param("workers")) workers = signed_number(req.get_param_value("workers"));
        if (req.has_param("cache_capacity")) cache_cap = signed_number(req.get_param_value("cache_capacity"));
        json(res, jobs_.update_config(delay_ms, policy, workers, cache_cap));
    }, true));
    server.Get("/api/admin/fs", guarded([this](const Request&, Response& res, const Account&) {
        json(res, jobs_.fs_overview());
    }, true));
    server.Get("/api/admin/fs/file", guarded([this](const Request& req, Response& res, const Account&) {
        json(res, jobs_.fs_read_text(req.get_param_value("path")));
    }, true));
    server.Get("/api/admin/fs/fsck", guarded([this](const Request&, Response& res, const Account&) {
        json(res, jobs_.fs_fsck());
    }, true));
    server.Post("/api/admin/fs/crash-test", guarded([this](const Request& req, Response& res, const Account&) {
        json(res, jobs_.run_crash_consistency_lab(req.get_param_value("stage")));
    }, true));
    server.Post("/api/admin/fs/lru-bench", guarded([this](const Request&, Response& res, const Account&) {
        json(res, jobs_.run_lru_benchmark());
    }, true));
    server.Post("/api/admin/quota", guarded([this](const Request& req, Response& res, const Account&) {
        const auto user = req.get_param_value("user");
        const auto limit_kb = number(req.get_param_value("limit_kb"));
        json(res, jobs_.set_user_quota(user, static_cast<std::uint64_t>(limit_kb) * 1024ULL));
    }, true));
    server.Get("/api/admin/policy-bench", guarded([this](const Request&, Response& res, const Account&) {
        json(res, jobs_.run_policy_benchmark());
    }, true));
    server.Post("/api/admin/speedup-bench", guarded([this](const Request& req, Response& res, const Account&) {
        Operation op = Operation::sobel;
        if (req.has_param("operation") && !parse_operation(req.get_param_value("operation"), op)) {
            message(res, 400, "invalid operation");
            return;
        }
        const auto width = req.has_param("width") ? number(req.get_param_value("width")) : 384U;
        const auto height = req.has_param("height") ? number(req.get_param_value("height")) : 256U;
        const auto rounds = req.has_param("rounds") ? number(req.get_param_value("rounds")) : 3U;
        json(res, jobs_.run_speedup_benchmark(op, width, height, rounds));
    }, true));
    server.Get("/api/admin/backups", guarded([this](const Request&, Response& res, const Account&) {
        json(res, jobs_.list_backups());
    }, true));
    server.Post("/api/admin/backups", guarded([this](const Request&, Response& res, const Account&) {
        json(res, jobs_.create_backup(), 201);
    }, true));
    server.Post("/api/admin/backups/restore", guarded([this](const Request& req, Response& res, const Account&) {
        json(res, jobs_.restore_backup(req.get_param_value("name")));
    }, true));
}
}

void serve_http(const char* image, int port, std::chrono::milliseconds delay) {
    ServerJobs jobs(image, delay);
    httplib::Server server;
    server.set_payload_max_length(upload_limit);
    server.set_read_timeout(15);
    server.set_write_timeout(30);
    server.set_default_headers({{"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"}});
    if (port == 0) {
        port = server.bind_to_any_port("127.0.0.1");
        if (port < 0) {
            throw std::runtime_error("cannot bind local HTTP port");
        }
    } else if (!server.bind_to_port("127.0.0.1", port)) {
        throw std::runtime_error("cannot bind local HTTP port");
    }
    Routes routes(jobs);
    routes.mount(server, port);

    interrupted = 0;
    const auto previous_int = std::signal(SIGINT, interrupt);
    const auto previous_term = std::signal(SIGTERM, interrupt);
    std::atomic<bool> done{false};
    std::thread listener([&] {
        server.listen_after_bind();
        done = true;
    });
    auto stop = [&] {
        server.stop();
        listener.join();
        std::signal(SIGINT, previous_int);
        std::signal(SIGTERM, previous_term);
    };
    try {
        std::cout << "server_ready port=" << port << '\n';
        while (!interrupted && !done) {
            {
                std::lock_guard<std::mutex> lock(jobs.mutex);
                jobs.tick();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    } catch (...) {
        stop();
        throw;
    }
    stop();
}
