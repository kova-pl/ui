#include "kova/dev/cdp_client_compat.hpp"
#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/cdp_reload_baseline.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/cdp_screencast.hpp"
#include "kova/dev/cdp_native_capture.hpp"
#include "kova/dev/cdp_observation_barrier.hpp"
#include "kova/dev/cdp_incremental_refresh.hpp"
#include "kova/dev/cdp_resource_budget.hpp"
#include "kova/dev/cdp_edit_batch_build.hpp"
#include "kova/dev/cdp_targeted_input.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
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
#include <unordered_map>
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

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string trim_ascii(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
    return std::string(s.substr(b, e - b));
}

std::string find_http_header(std::string_view raw_req, std::string_view header_name_lower) {
    size_t pos = raw_req.find("\r\n");
    if (pos == std::string_view::npos) return {};
    pos += 2;
    while (pos < raw_req.size()) {
        const size_t eol = raw_req.find("\r\n", pos);
        const std::string_view line =
            (eol == std::string_view::npos) ? raw_req.substr(pos) : raw_req.substr(pos, eol - pos);
        if (line.empty()) break;
        const size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            if (to_lower_ascii(trim_ascii(line.substr(0, colon))) == header_name_lower) {
                return trim_ascii(line.substr(colon + 1));
            }
        }
        if (eol == std::string_view::npos) break;
        pos = eol + 2;
    }
    return {};
}

enum class ConnMode : uint8_t {
    HttpHeader = 0,
    WebSocket = 1,
};

struct ClientConnection {
    int fd = -1;
    ConnMode mode = ConnMode::HttpHeader;
    uint64_t ws_client_id = 0;
    std::string rx_buf;
    std::string tx_buf;
    size_t tx_offset = 0;
    std::string frag_buf;
    bool in_frag = false;
    bool close_after_tx = false;
    bool should_close = false;
};

void configure_accepted_socket(int client_fd) {
    if (client_fd < 0) return;
    const int flags = ::fcntl(client_fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(client_fd, F_SETFL, flags | O_NONBLOCK);
    }
#ifdef SO_NOSIGPIPE
    const int one = 1;
    (void)::setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    const int sndbuf = 4 * 1024 * 1024;
    (void)::setsockopt(client_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
}

bool flush_client_tx(ClientConnection& c) {
    if (c.fd < 0) return false;
#ifdef MSG_NOSIGNAL
    constexpr int kSendFlags = MSG_NOSIGNAL;
#else
    constexpr int kSendFlags = 0;
#endif
    while (c.tx_offset < c.tx_buf.size()) {
        const ssize_t n = ::send(
            c.fd,
            c.tx_buf.data() + c.tx_offset,
            c.tx_buf.size() - c.tx_offset,
            kSendFlags);
        if (n > 0) {
            c.tx_offset += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        c.tx_buf.clear();
        c.tx_offset = 0;
        return false;
    }
    if (c.tx_offset >= c.tx_buf.size()) {
        c.tx_buf.clear();
        c.tx_offset = 0;
        if (c.close_after_tx) {
            c.should_close = true;
        }
    } else if (c.tx_offset >= 65536u && c.tx_offset * 2u >= c.tx_buf.size()) {
        c.tx_buf.erase(0, c.tx_offset);
        c.tx_offset = 0;
    }
    return true;
}

bool enqueue_client_bytes(ClientConnection& c, std::string_view data) {
    if (c.fd < 0 || c.should_close) return false;
    if (data.empty()) {
        if (c.close_after_tx && c.tx_offset >= c.tx_buf.size()) {
            c.should_close = true;
        }
        return true;
    }
    constexpr size_t kMaxPendingTxBytes = 64u * 1024u * 1024u;
    const size_t pending = c.tx_buf.size() - c.tx_offset;
    if (pending + data.size() > kMaxPendingTxBytes) {
        return false;
    }
    c.tx_buf.append(data.data(), data.size());
    return flush_client_tx(c);
}

void send_http_json(ClientConnection& c, int code, std::string_view status_text, std::string_view body) {
    std::string resp = "HTTP/1.1 " + std::to_string(code) + " " + std::string(status_text) +
                       "\r\nContent-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
    resp.append(body);
    c.close_after_tx = true;
    if (!enqueue_client_bytes(c, resp)) {
        c.should_close = true;
    }
}

bool send_ws_frame(ClientConnection& c, uint8_t opcode, std::string_view payload) {
    if (c.fd < 0 || c.should_close) return false;
    const std::string frame = kova::dev::encode_websocket_frame(opcode, payload, false);
    return enqueue_client_bytes(c, frame);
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
    if (::listen(fd, 32) != 0) {
        ::close(fd);
        return 1;
    }

    config.endpoint_host = "127.0.0.1";
    config.endpoint_port = ntohs(addr.sin_port);
    config.endpoint_bind_verified = true;
    g_listen_fd = fd;

    std::signal(SIGTERM, handle_signal);
    std::signal(SIGINT, handle_signal);

    auto make_host_adapter = [backend_choice]() -> std::unique_ptr<kova::dev::NativeDevHostAdapter> {
        if (backend_choice == "headless") {
            return std::make_unique<kova::dev::HeadlessDevHostAdapter>(false);
        }
#ifdef __APPLE__
        return kova::dev::create_macos_appkit_dev_host_adapter();
#else
        return kova::dev::create_gtk4_dev_host_adapter();
#endif
    };

    kova::dev::DevSession session(
        config.worktree_id,
        config.worktree_root,
        config.app_name,
        make_host_adapter);

    std::string err;
    if (!session.launch(config, &err)) {
        std::cerr << "kova_ui_dev_host: failed to launch: " << err << "\n";
        ::close(fd);
        return 1;
    }

    kova::dev::CdpRouter router(session);
    kova::dev::install_cdp_dom_ax_handlers(router);
    kova::dev::DevReloadBaselineManager reload_mgr(session, router);
    kova::dev::install_cdp_reload_baseline_handlers(router, reload_mgr);
    kova::dev::CdpTargetedInputManager input_mgr(session, router);
    kova::dev::install_cdp_targeted_input_handlers(router, input_mgr);
    kova::dev::CdpNativeCaptureManager capture_mgr(session);
    kova::dev::install_cdp_native_capture_handlers(router, capture_mgr);
    kova::dev::CdpScreencastManager screencast_mgr(session, router, capture_mgr);
    kova::dev::install_cdp_screencast_handlers(router, screencast_mgr);
    kova::dev::CdpClientCompatFacade compat_facade(session, router);
    kova::dev::install_cdp_client_compat_handlers(router, compat_facade);
    kova::dev::CdpObservationBarrierManager barrier_mgr(session, capture_mgr);
    kova::dev::install_cdp_observation_barrier_handlers(router, barrier_mgr);
    kova::dev::CdpIncrementalRefreshRouter refresh_mgr(session, capture_mgr, barrier_mgr, false);
    kova::dev::install_cdp_incremental_refresh_handlers(router, refresh_mgr, make_host_adapter);
    kova::dev::CdpResourceBudgetManager budget_mgr(session, router);
    kova::dev::install_cdp_resource_budget_handlers(router, budget_mgr);
    kova::dev::CdpEditBatchBuildManager edit_batch_mgr(session, barrier_mgr);
    kova::dev::install_cdp_edit_batch_build_handlers(router, edit_batch_mgr);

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

    // Main-thread multiplexed poll() loop: ensures ALL AppKit (NSWindow/NSPanel/NSView)
    // and GTK4 widget mutations execute strictly on the main thread!
    std::vector<ClientConnection> conns;

    auto deliver_ws_events = [&](const std::vector<kova::dev::CdpOutboundEvent>& events) {
        for (const auto& ev : events) {
            for (auto& c : conns) {
                if (!c.should_close && c.mode == ConnMode::WebSocket &&
                    c.ws_client_id == ev.client_id) {
                    if (!send_ws_frame(c, 0x1u, ev.json_payload)) {
                        c.should_close = true;
                    }
                }
            }
        }
    };

    auto drain_ws_frames = [&](size_t idx) {
        while (!conns[idx].should_close && !conns[idx].close_after_tx && !conns[idx].rx_buf.empty()) {
            const auto frame = kova::dev::decode_websocket_frame(conns[idx].rx_buf, true);
            if (frame.status == kova::dev::WsFrameStatus::Incomplete) {
                break;
            }
            if (frame.status == kova::dev::WsFrameStatus::ProtocolError) {
                const char close_code[2] = {0x03, static_cast<char>(0xEA)}; // 1002
                conns[idx].close_after_tx = true;
                if (!send_ws_frame(conns[idx], 0x8u, std::string_view(close_code, 2))) {
                    conns[idx].should_close = true;
                }
                break;
            }
            conns[idx].rx_buf.erase(0, frame.consumed_bytes);

            if (frame.opcode == 0x8u) { // Close
                conns[idx].close_after_tx = true;
                if (!send_ws_frame(
                        conns[idx], 0x8u,
                        frame.payload.substr(0, std::min<size_t>(2, frame.payload.size())))) {
                    conns[idx].should_close = true;
                }
                break;
            } else if (frame.opcode == 0x9u) { // Ping -> Pong
                if (!send_ws_frame(conns[idx], 0xAu, frame.payload)) {
                    conns[idx].should_close = true;
                    break;
                }
            } else if (frame.opcode == 0xAu) { // Pong
                continue;
            } else if (frame.opcode == 0x1u) { // Text
                if (!frame.fin) {
                    conns[idx].in_frag = true;
                    conns[idx].frag_buf = frame.payload;
                    continue;
                }
                const uint64_t cid = conns[idx].ws_client_id;
                const auto batch = router.handle_message(cid, frame.payload);
                deliver_ws_events(batch.events);
                if (!batch.reply.empty()) {
                    if (!send_ws_frame(conns[idx], 0x1u, batch.reply)) {
                        conns[idx].should_close = true;
                        break;
                    }
                }
                deliver_ws_events(screencast_mgr.pump_all_active_streams());
            } else if (frame.opcode == 0x0u && conns[idx].in_frag) { // Continuation
                conns[idx].frag_buf.append(frame.payload);
                if (frame.fin) {
                    conns[idx].in_frag = false;
                    const std::string msg = std::move(conns[idx].frag_buf);
                    conns[idx].frag_buf.clear();
                    const uint64_t cid = conns[idx].ws_client_id;
                    const auto batch = router.handle_message(cid, msg);
                    deliver_ws_events(batch.events);
                    if (!batch.reply.empty()) {
                        if (!send_ws_frame(conns[idx], 0x1u, batch.reply)) {
                            conns[idx].should_close = true;
                            break;
                        }
                    }
                    deliver_ws_events(screencast_mgr.pump_all_active_streams());
                }
            } else {
                const char close_code[2] = {0x03, static_cast<char>(0xEB)}; // 1003
                conns[idx].close_after_tx = true;
                if (!send_ws_frame(conns[idx], 0x8u, std::string_view(close_code, 2))) {
                    conns[idx].should_close = true;
                }
                break;
            }
        }
    };

    while (!g_stop_requested.load()) {
        std::vector<pollfd> pfds;
        pfds.reserve(1 + conns.size());
        pfds.push_back(pollfd{.fd = fd, .events = POLLIN, .revents = 0});
        for (const auto& c : conns) {
            short ev = c.close_after_tx ? 0 : POLLIN;
            if (c.tx_offset < c.tx_buf.size()) {
                ev |= POLLOUT;
            }
            pfds.push_back(pollfd{.fd = c.fd, .events = ev, .revents = 0});
        }

        const int prc = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 100);
        if (prc < 0) {
            if (g_stop_requested.load()) break;
            continue;
        }
        if (prc == 0) continue;

        // 1. Existing client sockets
        const size_t existing_n = conns.size();
        for (size_t idx = 0; idx < existing_n; ++idx) {
            const short rev = pfds[idx + 1].revents;
            if (rev == 0) continue;

            if ((rev & (POLLERR | POLLNVAL)) != 0) {
                conns[idx].should_close = true;
                continue;
            }

            if ((rev & POLLOUT) != 0) {
                if (!flush_client_tx(conns[idx])) {
                    conns[idx].should_close = true;
                    continue;
                }
                if (conns[idx].should_close) {
                    continue;
                }
            }

            if (!conns[idx].close_after_tx && (rev & (POLLIN | POLLHUP)) != 0) {
                char chunk[16384];
                const ssize_t rn = ::recv(conns[idx].fd, chunk, sizeof(chunk), 0);
                if (rn > 0) {
                    conns[idx].rx_buf.append(chunk, static_cast<size_t>(rn));
                } else if (rn == 0) {
                    conns[idx].should_close = true;
                    continue;
                } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                    conns[idx].should_close = true;
                    continue;
                }
            }

            if (conns[idx].close_after_tx || conns[idx].should_close) {
                continue;
            }

            if (conns[idx].mode == ConnMode::HttpHeader) {
                if (conns[idx].rx_buf.size() > 32768u &&
                    conns[idx].rx_buf.find("\r\n\r\n") == std::string::npos) {
                    conns[idx].should_close = true;
                    continue;
                }
                const size_t hdr_end = conns[idx].rx_buf.find("\r\n\r\n");
                if (hdr_end == std::string::npos) continue;

                const std::string hdr_block = conns[idx].rx_buf.substr(0, hdr_end + 2u);
                conns[idx].rx_buf.erase(0, hdr_end + 4u);

                const std::string_view req(hdr_block);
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
                const std::string path(
                    (qpos == std::string_view::npos) ? full_target : full_target.substr(0, qpos));
                const std::string query(
                    (qpos == std::string_view::npos) ? "" : full_target.substr(qpos + 1));

                const std::string upgrade_hdr = to_lower_ascii(find_http_header(req, "upgrade"));
                if (method == "GET" && upgrade_hdr == "websocket") {
                    const std::string ws_key = find_http_header(req, "sec-websocket-key");
                    if (ws_key.empty()) {
                        send_http_json(conns[idx], 400, "Bad Request",
                                       "{\"error\":\"MISSING_WEBSOCKET_KEY\"}");
                        continue;
                    }

                    uint64_t ws_cid = 0;
                    std::string ws_err;
                    constexpr std::string_view kBrowserPrefix = "/devtools/browser/";
                    constexpr std::string_view kPagePrefix = "/devtools/page/";
                    if (std::string_view(path).starts_with(kBrowserPrefix)) {
                        ws_cid = router.connect_browser_client(
                            std::string_view(path).substr(kBrowserPrefix.size()), &ws_err);
                    } else if (std::string_view(path).starts_with(kPagePrefix)) {
                        std::string role = extract_query_param(query, "role");
                        if (role.empty()) role = "controller";
                        ws_cid = router.connect_page_client(
                            std::string_view(path).substr(kPagePrefix.size()), role, nullptr,
                            &ws_err);
                    } else {
                        send_http_json(conns[idx], 404, "Not Found",
                                       "{\"error\":\"UNKNOWN_WS_ENDPOINT\"}");
                        continue;
                    }

                    if (ws_cid == 0) {
                        send_http_json(conns[idx], 409, "Conflict",
                                       "{\"error\":" + json_escape(ws_err) + "}");
                        continue;
                    }

                    const std::string accept_key = kova::dev::compute_websocket_accept_key(ws_key);
                    const std::string handshake =
                        "HTTP/1.1 101 Switching Protocols\r\n"
                        "Upgrade: websocket\r\n"
                        "Connection: Upgrade\r\n"
                        "Sec-WebSocket-Accept: " + accept_key + "\r\n\r\n";
                    if (!enqueue_client_bytes(conns[idx], handshake)) {
                        (void)router.disconnect_client(ws_cid);
                        conns[idx].should_close = true;
                        continue;
                    }

                    conns[idx].mode = ConnMode::WebSocket;
                    conns[idx].ws_client_id = ws_cid;
                    drain_ws_frames(idx);
                    continue;
                }

                // Plain HTTP request
                ClientConnection& client = conns[idx];
                if (path == "/json/version") {
                    send_http_json(client, 200, "OK", router.http_json_version());
                } else if (path == "/json/list" || path == "/json") {
                    send_http_json(client, 200, "OK", router.http_json_list());
                } else if (path == "/json/protocol") {
                    send_http_json(client, 200, "OK", router.http_json_protocol());
                } else if (path == "/health") {
                    auto* proc = session.active_process();
                    if (!proc) {
                        send_http_json(client, 503, "Service Unavailable", "{\"state\":\"exited\"}");
                    } else {
                        std::string body =
                            "{\"application_run_id\":" + json_escape(proc->config().application_run_id) +
                            ",\"worktree_id\":" + json_escape(proc->config().worktree_id) +
                            ",\"worktree_root\":" + json_escape(proc->config().worktree_root) +
                            ",\"pid\":" + std::to_string(proc->config().pid) +
                            ",\"start_time_ns\":" + std::to_string(proc->config().start_time_ns) +
                            ",\"run_token\":" + json_escape(proc->config().run_token) +
                            ",\"state\":" + json_escape(kova::dev::to_string(proc->state())) +
                            ",\"live_windows\":" + std::to_string(proc->live_window_count()) + "}";
                        send_http_json(client, 200, "OK", body);
                    }
                } else if (path == "/capabilities") {
                    auto* proc = session.active_process();
                    send_http_json(client, 200, "OK", proc ? proc->capabilities().to_json() : "{}");
                } else if (path == "/snapshot") {
                    auto* proc = session.active_process();
                    std::string target_id = extract_query_param(query, "target_id");
                    if (proc && target_id.empty() && !proc->live_windows().empty()) {
                        target_id = proc->live_windows().front().target_id;
                    }
                    const auto snap =
                        proc ? proc->app_snapshot(target_id) : kova::dev::MinimalDevAppSnapshot{};
                    std::string body =
                        "{\"target_id\":" + json_escape(target_id) +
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
                    std::string body =
                        "{\"ok\":" + std::string(res.ok ? "true" : "false") +
                        ",\"cdp_error_code\":" + std::to_string(res.cdp_error_code) +
                        ",\"error_code\":" + json_escape(res.error_code) +
                        ",\"message\":" + json_escape(res.message) +
                        ",\"state_revision\":" + std::to_string(res.state_revision) +
                        ",\"frame_id\":" + std::to_string(res.frame_id) + "}";
                    send_http_json(client, res.ok ? 200 : 409, res.ok ? "OK" : "Conflict", body);
                } else if (path == "/restart" && method == "POST") {
                    kova::dev::DevHostLaunchConfig next_cfg = config;
                    const std::string new_run_id = extract_query_param(query, "run_id");
                    if (!new_run_id.empty()) next_cfg.application_run_id = new_run_id;
                    else next_cfg.application_run_id = config.application_run_id + "_r" +
                                                      std::to_string(session.restart_count() + 1);
                    const std::string new_rev = extract_query_param(query, "source_revision");
                    if (!new_rev.empty()) next_cfg.source_revision = new_rev;

                    std::vector<kova::dev::CdpOutboundEvent> events;
                    std::string rerr;
                    const bool ok = router.restart_process(next_cfg, &events, &rerr);
                    deliver_ws_events(events);
                    if (ok) {
                        config = session.active_process()->config();
                        if (!config.manifest_path.empty()) {
                            (void)write_file_atomic(
                                config.manifest_path,
                                session.active_process()->manifest_json() + "\n");
                        }
                        send_http_json(client, 200, "OK",
                                       "{\"ok\":true,\"application_run_id\":" +
                                           json_escape(config.application_run_id) + "}");
                    } else {
                        send_http_json(client, 500, "Internal Server Error",
                                       "{\"ok\":false,\"error\":" + json_escape(rerr) + "}");
                    }
                } else if (path == "/shutdown" && method == "POST") {
                    send_http_json(client, 200, "OK", "{\"ok\":true,\"state\":\"stopping\"}");
                    g_stop_requested.store(true);
                } else {
                    send_http_json(client, 404, "Not Found", "{\"error\":\"NOT_FOUND\"}");
                }
            } else {
                drain_ws_frames(idx);
            }
        }

        // 2. Clean up closed client sockets and notify CdpRouter on main thread
        for (size_t i = 0; i < conns.size();) {
            if (!conns[i].should_close) {
                ++i;
                continue;
            }
            const int cfd = conns[i].fd;
            const uint64_t ws_cid =
                (conns[i].mode == ConnMode::WebSocket) ? conns[i].ws_client_id : 0;
            conns.erase(conns.begin() + static_cast<std::ptrdiff_t>(i));
            if (cfd >= 0) ::close(cfd);
            if (ws_cid != 0) {
                const auto detach_events = router.disconnect_client(ws_cid);
                deliver_ws_events(detach_events);
            }
        }

        // 3. Accept any new incoming connection on listen_fd
        if ((pfds[0].revents & POLLIN) != 0 && !g_stop_requested.load()) {
            sockaddr_in peer{};
            socklen_t peer_len = sizeof(peer);
            const int client = ::accept(fd, reinterpret_cast<sockaddr*>(&peer), &peer_len);
            if (client >= 0) {
                configure_accepted_socket(client);
                conns.push_back(ClientConnection{.fd = client});
            }
        }
    }

    const auto shutdown_events = router.shutdown_session();
    deliver_ws_events(shutdown_events);
    for (auto& c : conns) {
        if (c.mode == ConnMode::WebSocket && !c.should_close) {
            (void)send_ws_frame(c, 0x8u, "");
        }
        if (c.fd >= 0) ::close(c.fd);
    }
    conns.clear();
    ::close(fd);
    g_listen_fd = -1;
    if (!config.manifest_path.empty()) {
        std::error_code ec;
        std::filesystem::remove(config.manifest_path, ec);
    }
    return 0;
}
