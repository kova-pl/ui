#pragma once

#include "kova/common/json.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kova::dev {

enum class WsFrameStatus : uint8_t {
    Ok = 0,
    Incomplete = 1,
    ProtocolError = 2,
};

struct DecodedWsFrame {
    WsFrameStatus status = WsFrameStatus::Incomplete;
    bool fin = true;
    uint8_t opcode = 0;
    std::string payload;
    size_t consumed_bytes = 0;
    std::string error_reason;
};

// RFC 6455 Sec-WebSocket-Accept computation (SHA-1 + Base64, zero external OpenSSL dependency).
[[nodiscard]] std::string compute_websocket_accept_key(std::string_view sec_websocket_key);

// Decodes one client->server (masked) or server->client (unmasked) RFC 6455 frame.
[[nodiscard]] DecodedWsFrame decode_websocket_frame(std::string_view buffer,
                                                    bool require_client_mask = true);

// Encodes an unmasked server->client or masked client->server RFC 6455 frame.
[[nodiscard]] std::string encode_websocket_frame(uint8_t opcode,
                                                 std::string_view payload,
                                                 bool mask_frame = false,
                                                 uint32_t mask_key = 0x12345678u);

struct CdpOutboundEvent {
    uint64_t client_id = 0;
    std::string json_payload;
};

struct CdpWireBatch {
    std::string reply;
    std::vector<CdpOutboundEvent> events;
};

struct CdpDomainDispatchContext {
    uint64_t client_id = 0;
    std::string application_run_id;
    uint64_t process_generation = 0;
    std::string target_id;
    std::string cdp_session_id;
    std::string session_role;
    std::string method;
    kova::common::Json params;
};

struct CdpDomainHandlerResult {
    bool handled = false;
    bool ok = false;
    int error_code = -32601;
    std::string error_message;
    std::string result_json = "{}";
};

// Thread-safe CDP discovery, Target lifecycle, multi-observer/single-controller session router.
class CdpRouter {
public:
    using DomainHandler =
        std::function<CdpDomainHandlerResult(DevSession&, const CdpDomainDispatchContext&)>;

    explicit CdpRouter(DevSession& session);
    ~CdpRouter() = default;

    CdpRouter(const CdpRouter&) = delete;
    CdpRouter& operator=(const CdpRouter&) = delete;

    // HTTP Discovery endpoints (/json/version, /json/list, /json/protocol).
    [[nodiscard]] std::string http_json_version() const;
    [[nodiscard]] std::string http_json_list() const;
    [[nodiscard]] std::string http_json_protocol() const;

    // WebSocket connection lifecycle (/devtools/browser/<run_id> and /devtools/page/<target_id>).
    [[nodiscard]] uint64_t connect_browser_client(std::string_view requested_run_id,
                                                  std::string* error_out = nullptr);
    [[nodiscard]] uint64_t connect_page_client(std::string_view target_id,
                                               std::string_view role,
                                               std::string* out_session_id = nullptr,
                                               std::string* error_out = nullptr);
    [[nodiscard]] std::vector<CdpOutboundEvent> disconnect_client(uint64_t client_id);

    // Processes a single CDP JSON-RPC command message from `client_id`.
    [[nodiscard]] CdpWireBatch handle_message(uint64_t client_id, std::string_view raw_json);

    // Host-side window & process lifecycle hooks sharing the unified cleanup & event broadcast path.
    std::optional<WindowTarget> open_window(std::string title,
                                            WindowKind kind,
                                            std::vector<CdpOutboundEvent>* out_events = nullptr);
    bool close_window(std::string_view target_id,
                      std::vector<CdpOutboundEvent>* out_events = nullptr);
    bool restart_process(DevHostLaunchConfig new_config,
                         std::vector<CdpOutboundEvent>* out_events = nullptr,
                         std::string* error_out = nullptr);
    std::vector<CdpOutboundEvent> shutdown_session();

    // Pluggable domain registration for downstream domains (e.g. DOM, Accessibility, Page, Input).
    void register_domain_handler(std::string domain_prefix, DomainHandler handler);

    [[nodiscard]] size_t connected_client_count() const;
    [[nodiscard]] size_t attached_session_count() const;
    [[nodiscard]] std::string controller_session_for_target(std::string_view target_id) const;

private:
    struct ClientRecord {
        uint64_t client_id = 0;
        bool discover_targets = false;
        std::string default_session_id;
        std::unordered_set<std::string> owned_sessions;
    };

    struct SessionRecord {
        std::string cdp_session_id;
        uint64_t owner_client_id = 0;
        std::string application_run_id;
        std::string target_id;
        std::string role = "observer";
        uint64_t process_generation = 0;
        bool flatten = true;
    };

    [[nodiscard]] std::string format_target_info_json(const DevHostProcess& proc,
                                                      const WindowTarget& win) const;
    void detach_sessions_for_target_locked(std::string_view target_id,
                                           std::string_view reason,
                                           std::vector<CdpOutboundEvent>& out_events);

    mutable std::mutex mutex_;
    DevSession& session_;
    uint64_t next_client_id_ = 1;
    uint64_t action_sequence_ = 0;
    std::unordered_map<uint64_t, ClientRecord> clients_;
    std::unordered_map<std::string, SessionRecord> sessions_;
    std::unordered_map<std::string, std::string> target_controllers_;
    std::unordered_set<std::string> retired_sessions_;
    std::unordered_set<std::string> retired_targets_;
    std::unordered_map<std::string, DomainHandler> domain_handlers_;
};

} // namespace kova::dev
