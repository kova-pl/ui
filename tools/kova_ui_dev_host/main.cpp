#include "kova/dev/macos_dev_host.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::atomic<bool> g_stop_requested{false};
int g_listen_fd = -1;

void handle_signal(int) {
    g_stop_requested.store(true);
    if (g_listen_fd >= 0) {
        ::shutdown(g_listen_fd, SHUT_RDWR);
    }
}

// Aligns process start_time_ns with tools/ui_dev_session/launcher.py (KOV-603)
// so verify_instance_ownership() and discover_instances() validate PID ownership
// without false PID-reuse rejections across Linux (/proc/<pid>/stat boot ticks)
// and macOS (1-second wall-clock lstart resolution).
int64_t query_self_start_time_ns(int64_t pid) {
    const std::filesystem::path stat_path = "/proc/" + std::to_string(pid) + "/stat";
    if (std::filesystem::exists(stat_path)) {
        std::ifstream in(stat_path);
        std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const size_t rparen = raw.rfind(')');
        if (rparen != std::string::npos && rparen + 2 < raw.size()) {
            std::istringstream iss(raw.substr(rparen + 2));
            std::vector<std::string> fields;
            std::string tok;
            while (iss >> tok) {
                fields.push_back(std::move(tok));
            }
            if (fields.size() > 19) {
                try {
                    const long long ticks = std::stoll(fields[19]);
                    const long clk_tck = ::sysconf(_SC_CLK_TCK);
                    if (clk_tck > 0 && ticks >= 0) {
                        const long long ns = (ticks * 1'000'000'000LL) / clk_tck;
                        return ns > 1 ? static_cast<int64_t>(ns) : 1;
                    }
                } catch (...) {
                }
            }
        }
    }
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
    return secs > 0 ? static_cast<int64_t>(secs) * 1'000'000'000LL : 1;
}

bool write_file_atomic(const std::filesystem::path& target, std::string_view content) {
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    const auto tmp = target.parent_path() /
                     ("." + target.filename().string() + "." + std::to_string(::getpid()) + ".tmp");
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    size_t written = 0;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n <= 0) {
            ::close(fd);
            std::filesystem::remove(tmp, ec);
            return false;
        }
        written += static_cast<size_t>(n);
    }
    if (::fsync(fd) != 0) {
        ::close(fd);
        std::filesystem::remove(tmp, ec);
        return false;
    }
    ::close(fd);
    std::filesystem::rename(tmp, target, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

std::string json_escape(std::string_view s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[7];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

int hex_nibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string url_decode(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '+') {
            out.push_back(' ');
        } else if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hex_nibble(in[i + 1]);
            const int lo = hex_nibble(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
            out.push_back(in[i]);
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

std::string extract_query_param(std::string_view query, std::string_view key) {
    const std::string needle = std::string(key) + "=";
    size_t pos = 0;
    while (pos < query.size()) {
        const size_t amp = query.find('&', pos);
        const std::string_view part =
            (amp == std::string_view::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
        if (part.starts_with(needle)) {
            return url_decode(part.substr(needle.size()));
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    return {};
}

void send_http_json(int client_fd, int code, std::string_view status_text, std::string_view body) {
    std::string resp = "HTTP/1.1 " + std::to_string(code) + " " + std::string(status_text) +
                       "\r\nContent-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
    resp.append(body);
    size_t sent = 0;
    while (sent < resp.size()) {
        const ssize_t n = ::send(client_fd, resp.data() + sent, resp.size() - sent, 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

} // namespace

int main(int argc, char** argv) {
    kova::dev::DevHostLaunchConfig config;
    config.pid = static_cast<int64_t>(::getpid());
    config.start_time_ns = query_self_start_time_ns(config.pid);
    bool crash_after_ready = false;
    std::string backend_choice = "auto";

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 < argc) return argv[++i];
            return {};
        };
        if (arg == "--worktree-id") config.worktree_id = next();
        else if (arg == "--worktree-root") config.worktree_root = next();
        else if (arg == "--app-name") config.app_name = next();
        else if (arg == "--run-id") config.application_run_id = next();
        else if (arg == "--source-revision") config.source_revision = next();
        else if (arg == "--build-identity") config.build_identity = next();
        else if (arg == "--resource-file") config.resource_path = next();
        else if (arg == "--profile-dir") config.profile_dir = next();
        else if (arg == "--manifest-path") config.manifest_path = next();
        else if (arg == "--run-token") config.run_token = next();
        else if (arg == "--backend") backend_choice = next();
        else if (arg == "--crash-after-ready") crash_after_ready = true;
    }

    if (config.worktree_id.empty()) config.worktree_id = "wt_0000000000000000";
    if (config.worktree_root.empty()) config.worktree_root = std::filesystem::current_path().string();
    if (config.application_run_id.empty()) {
        config.application_run_id = "run_proc_" + std::to_string(config.pid) + "_0001";
    }
    if (config.run_token.empty()) {
        config.run_token = "tok_devhost_" + std::to_string(config.pid) + "_000001";
    }
    if (config.profile_dir.empty()) {
        config.profile_dir = (std::filesystem::temp_directory_path() / config.application_run_id).string();
    }

    std::signal(SIGPIPE, SIG_IGN);

    // Bind-first localhost listener on ephemeral port 0 before publishing manifest.
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        std::cerr << "kova_ui_dev_host: failed to create socket\n";
        return 1;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::cerr << "kova_ui_dev_host: failed to bind 127.0.0.1:0\n";
        ::close(fd);
        return 1;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return 1;
    }
    if (::listen(fd, 16) != 0) {
        ::close(fd);
        return 1;
    }

    config.endpoint_host = "127.0.0.1";
    config.endpoint_port = ntohs(addr.sin_port);
    config.endpoint_bind_verified = true;
    g_listen_fd = fd;

    std::signal(SIGTERM, handle_signal);
    std::signal(SIGINT, handle_signal);

    kova::dev::DevSession session(
        config.worktree_id,
        config.worktree_root,
        config.app_name,
        [backend_choice]() -> std::unique_ptr<kova::dev::NativeDevHostAdapter> {
            if (backend_choice == "headless") {
                return std::make_unique<kova::dev::HeadlessDevHostAdapter>(false);
            }
#ifdef __APPLE__
            return kova::dev::create_macos_appkit_dev_host_adapter();
#else
            return kova::dev::create_gtk4_dev_host_adapter();
#endif
        });

    std::string err;
    if (!session.launch(config, &err)) {
        std::cerr << "kova_ui_dev_host: failed to launch: " << err << "\n";
        ::close(fd);
        return 1;
    }

    const std::string manifest = session.active_process()->manifest_json();
    if (!config.manifest_path.empty()) {
        if (!write_file_atomic(config.manifest_path, manifest + "\n")) {
            std::cerr << "kova_ui_dev_host: failed to publish manifest\n";
            session.shutdown();
            ::close(fd);
            return 1;
        }
    }

    if (crash_after_ready) {
        std::_Exit(139);
    }

    while (!g_stop_requested.load()) {
        sockaddr_in peer{};
        socklen_t peer_len = sizeof(peer);
        const int client = ::accept(fd, reinterpret_cast<sockaddr*>(&peer), &peer_len);
        if (client < 0) {
            if (g_stop_requested.load()) break;
            continue;
        }

        char buf[4096];
        const ssize_t n = ::recv(client, buf, sizeof(buf) - 1, 0);
        if (n <= 0) {
            ::close(client);
            continue;
        }
        buf[n] = '\0';
        const std::string_view req(buf, static_cast<size_t>(n));
        const size_t line_end = req.find("\r\n");
        const std::string_view first_line =
            (line_end == std::string_view::npos) ? req : req.substr(0, line_end);
        const size_t sp1 = first_line.find(' ');
        const size_t sp2 = (sp1 == std::string_view::npos) ? std::string_view::npos
                                                           : first_line.find(' ', sp1 + 1);
        const std::string_view method =
            (sp1 == std::string_view::npos) ? "" : first_line.substr(0, sp1);
        const std::string_view full_target =
            (sp1 == std::string_view::npos || sp2 == std::string_view::npos)
                ? ""
                : first_line.substr(sp1 + 1, sp2 - sp1 - 1);
        const size_t qpos = full_target.find('?');
        const std::string_view path =
            (qpos == std::string_view::npos) ? full_target : full_target.substr(0, qpos);
        const std::string_view query =
            (qpos == std::string_view::npos) ? "" : full_target.substr(qpos + 1);

        auto* proc = session.active_process();
        if (path == "/health") {
            std::string body = "{\"application_run_id\":" + json_escape(proc->config().application_run_id) +
                               ",\"worktree_id\":" + json_escape(proc->config().worktree_id) +
                               ",\"worktree_root\":" + json_escape(proc->config().worktree_root) +
                               ",\"pid\":" + std::to_string(proc->config().pid) +
                               ",\"start_time_ns\":" + std::to_string(proc->config().start_time_ns) +
                               ",\"run_token\":" + json_escape(proc->config().run_token) +
                               ",\"state\":" + json_escape(kova::dev::to_string(proc->state())) +
                               ",\"live_windows\":" + std::to_string(proc->live_window_count()) + "}";
            send_http_json(client, 200, "OK", body);
        } else if (path == "/json/version") {
            const std::string ws = "ws://127.0.0.1:" + std::to_string(config.endpoint_port) +
                                   "/devtools/browser/" + proc->config().application_run_id;
            std::string body = "{\"Browser\":" + json_escape(proc->capabilities().product) +
                               ",\"Protocol-Version\":" + json_escape(proc->capabilities().protocol_version) +
                               ",\"webSocketDebuggerUrl\":" + json_escape(ws) + "}";
            send_http_json(client, 200, "OK", body);
        } else if (path == "/json/list") {
            const auto wins = proc->live_windows();
            std::string body = "[";
            for (size_t i = 0; i < wins.size(); ++i) {
                if (i > 0) body += ",";
                const std::string ws = "ws://127.0.0.1:" + std::to_string(config.endpoint_port) +
                                       "/devtools/page/" + wins[i].target_id;
                body += "{\"id\":" + json_escape(wins[i].target_id) +
                        ",\"title\":" + json_escape(wins[i].window_title) +
                        ",\"type\":" + json_escape(kova::dev::to_string(wins[i].kind)) +
                        ",\"webSocketDebuggerUrl\":" + json_escape(ws) + "}";
            }
            body += "]";
            send_http_json(client, 200, "OK", body);
        } else if (path == "/json/protocol") {
            send_http_json(client, 200, "OK", proc->capabilities().to_cdp_capabilities_json());
        } else if (path == "/capabilities") {
            send_http_json(client, 200, "OK", proc->capabilities().to_json());
        } else if (path == "/snapshot") {
            std::string target_id = extract_query_param(query, "target_id");
            if (target_id.empty() && !proc->live_windows().empty()) {
                target_id = proc->live_windows().front().target_id;
            }
            const auto snap = proc->app_snapshot(target_id);
            std::string body = "{\"target_id\":" + json_escape(target_id) +
                               ",\"loaded_resource_label\":" + json_escape(snap.loaded_resource_label) +
                               ",\"button_clicks\":" + std::to_string(snap.button_clicks) +
                               ",\"input_text\":" + json_escape(snap.input_text) +
                               ",\"scroll_y\":" + std::to_string(snap.scroll_y) +
                               ",\"popup_open\":" + (snap.popup_open ? "true" : "false") + "}";
            send_http_json(client, 200, "OK", body);
        } else if (path == "/dispatch" && method == "POST") {
            kova::dev::HostMessageEnvelope env;
            env.application_run_id = extract_query_param(query, "run_id");
            env.target_id = extract_query_param(query, "target_id");
            env.cdp_session_id = extract_query_param(query, "session_id");
            env.method = extract_query_param(query, "action");
            env.payload = extract_query_param(query, "payload");
            const auto res = session.dispatch(env);
            std::string body = "{\"ok\":" + std::string(res.ok ? "true" : "false") +
                               ",\"cdp_error_code\":" + std::to_string(res.cdp_error_code) +
                               ",\"error_code\":" + json_escape(res.error_code) +
                               ",\"message\":" + json_escape(res.message) +
                               ",\"state_revision\":" + std::to_string(res.state_revision) +
                               ",\"frame_id\":" + std::to_string(res.frame_id) + "}";
            send_http_json(client, res.ok ? 200 : 409, res.ok ? "OK" : "Conflict", body);
        } else if (path == "/shutdown" && method == "POST") {
            send_http_json(client, 200, "OK", "{\"ok\":true,\"state\":\"stopping\"}");
            g_stop_requested.store(true);
        } else {
            send_http_json(client, 404, "Not Found", "{\"error\":\"NOT_FOUND\"}");
        }
        ::close(client);
    }

    session.shutdown();
    ::close(fd);
    g_listen_fd = -1;
    if (!config.manifest_path.empty()) {
        std::error_code ec;
        std::filesystem::remove(config.manifest_path, ec);
    }
    return 0;
}
