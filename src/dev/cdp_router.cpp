#include "kova/dev/cdp_router.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <utility>

namespace kova::dev {

namespace {

constexpr int kCdpErrParseError = -32700;
constexpr int kCdpErrInvalidRequest = -32600;
constexpr int kCdpErrMethodNotSupported = -32601;
constexpr int kCdpErrCapabilityUnsupported = -32001;
constexpr int kCdpErrStaleTargetOrSession = -32002;

void append_json_escaped(std::string& out, std::string_view text) {
    out.push_back('"');
    for (unsigned char ch : text) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (ch < 0x20) {
                char buf[7];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                out += buf;
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    out.push_back('"');
}

std::string json_quote(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 2);
    append_json_escaped(out, text);
    return out;
}

std::string format_rpc_result(std::string_view id_raw,
                              std::string_view session_id,
                              std::string_view result_obj_json) {
    std::string out;
    out.reserve(result_obj_json.size() + 64);
    out += "{\"id\":";
    out += id_raw;
    if (!session_id.empty()) {
        out += ",\"sessionId\":";
        append_json_escaped(out, session_id);
    }
    out += ",\"result\":";
    out += result_obj_json;
    out += "}";
    return out;
}

std::string format_rpc_error(std::string_view id_raw,
                             std::string_view session_id,
                             int code,
                             std::string_view message) {
    std::string out;
    out.reserve(message.size() + 96);
    out += "{\"id\":";
    out += id_raw.empty() ? "null" : id_raw;
    if (!session_id.empty()) {
        out += ",\"sessionId\":";
        append_json_escaped(out, session_id);
    }
    out += ",\"error\":{\"code\":" + std::to_string(code) + ",\"message\":";
    append_json_escaped(out, message);
    out += "}}";
    return out;
}

std::string format_rpc_event(std::string_view method,
                             std::string_view params_json,
                             std::string_view session_id = {}) {
    std::string out;
    out.reserve(method.size() + params_json.size() + 64);
    out += "{\"method\":";
    append_json_escaped(out, method);
    out += ",\"params\":";
    out += params_json;
    if (!session_id.empty()) {
        out += ",\"sessionId\":";
        append_json_escaped(out, session_id);
    }
    out += "}";
    return out;
}

// Minimal self-contained SHA-1 solely for RFC 6455 Sec-WebSocket-Accept handshake.
uint32_t rol32(uint32_t v, unsigned bits) noexcept {
    return (v << bits) | (v >> (32u - bits));
}

std::array<uint8_t, 20> sha1_digest(std::string_view input) {
    uint32_t h0 = 0x67452301u;
    uint32_t h1 = 0xEFCDAB89u;
    uint32_t h2 = 0x98BADCFEu;
    uint32_t h3 = 0x10325476u;
    uint32_t h4 = 0xC3D2E1F0u;

    const uint64_t bit_len = static_cast<uint64_t>(input.size()) * 8ULL;
    std::vector<uint8_t> msg(input.begin(), input.end());
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) {
        msg.push_back(0x00u);
    }
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu));
    }

    uint32_t w[80]{};
    for (size_t offset = 0; offset < msg.size(); offset += 64u) {
        for (size_t i = 0; i < 16u; ++i) {
            const size_t b = offset + i * 4u;
            w[i] = (static_cast<uint32_t>(msg[b]) << 24u) |
                   (static_cast<uint32_t>(msg[b + 1]) << 16u) |
                   (static_cast<uint32_t>(msg[b + 2]) << 8u) |
                   static_cast<uint32_t>(msg[b + 3]);
        }
        for (size_t i = 16u; i < 80u; ++i) {
            w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1u);
        }

        uint32_t a = h0;
        uint32_t b = h1;
        uint32_t c = h2;
        uint32_t d = h3;
        uint32_t e = h4;

        for (size_t i = 0; i < 80u; ++i) {
            uint32_t f = 0;
            uint32_t k = 0;
            if (i < 20u) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999u;
            } else if (i < 40u) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60u) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            const uint32_t temp = rol32(a, 5u) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol32(b, 30u);
            b = a;
            a = temp;
        }

        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    }

    std::array<uint8_t, 20> digest{};
    const uint32_t words[5] = {h0, h1, h2, h3, h4};
    for (size_t i = 0; i < 5u; ++i) {
        digest[i * 4u + 0] = static_cast<uint8_t>((words[i] >> 24u) & 0xFFu);
        digest[i * 4u + 1] = static_cast<uint8_t>((words[i] >> 16u) & 0xFFu);
        digest[i * 4u + 2] = static_cast<uint8_t>((words[i] >> 8u) & 0xFFu);
        digest[i * 4u + 3] = static_cast<uint8_t>(words[i] & 0xFFu);
    }
    return digest;
}

std::string base64_encode(const uint8_t* data, size_t len) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2u) / 3u) * 4u);
    for (size_t i = 0; i < len; i += 3u) {
        const uint32_t b0 = data[i];
        const uint32_t b1 = (i + 1u < len) ? data[i + 1u] : 0u;
        const uint32_t b2 = (i + 2u < len) ? data[i + 2u] : 0u;
        const uint32_t triple = (b0 << 16u) | (b1 << 8u) | b2;
        out.push_back(kTable[(triple >> 18u) & 0x3Fu]);
        out.push_back(kTable[(triple >> 12u) & 0x3Fu]);
        out.push_back((i + 1u < len) ? kTable[(triple >> 6u) & 0x3Fu] : '=');
        out.push_back((i + 2u < len) ? kTable[triple & 0x3Fu] : '=');
    }
    return out;
}

WindowKind parse_window_kind(std::string_view s) noexcept {
    if (s == "native_popup") return WindowKind::NativePopup;
    if (s == "canvas_surface") return WindowKind::CanvasSurface;
    return WindowKind::NativeWindow;
}

} // namespace

std::string format_cdp_session_event(std::string_view method,
                                     std::string_view session_id,
                                     std::string_view params_json) {
    return format_rpc_event(method, params_json, session_id);
}

std::string compute_websocket_accept_key(std::string_view sec_websocket_key) {
    static constexpr std::string_view kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::string combined;
    combined.reserve(sec_websocket_key.size() + kGuid.size());
    combined.append(sec_websocket_key);
    combined.append(kGuid);
    const auto digest = sha1_digest(combined);
    return base64_encode(digest.data(), digest.size());
}

DecodedWsFrame decode_websocket_frame(std::string_view buffer, bool require_client_mask) {
    DecodedWsFrame res;
    if (buffer.size() < 2u) {
        res.status = WsFrameStatus::Incomplete;
        return res;
    }

    const uint8_t b0 = static_cast<uint8_t>(buffer[0]);
    const uint8_t b1 = static_cast<uint8_t>(buffer[1]);
    if ((b0 & 0x70u) != 0u) {
        res.status = WsFrameStatus::ProtocolError;
        res.error_reason = "rsv_bits_must_be_zero";
        return res;
    }

    res.fin = (b0 & 0x80u) != 0u;
    res.opcode = static_cast<uint8_t>(b0 & 0x0Fu);
    const bool masked = (b1 & 0x80u) != 0u;
    if (require_client_mask && !masked) {
        res.status = WsFrameStatus::ProtocolError;
        res.error_reason = "client_frame_must_be_masked";
        return res;
    }

    uint64_t payload_len = static_cast<uint64_t>(b1 & 0x7Fu);
    size_t pos = 2u;

    // Control frames (opcode >= 0x8) must not be fragmented or exceed 125 bytes.
    if ((res.opcode & 0x08u) != 0u && (!res.fin || payload_len > 125u)) {
        res.status = WsFrameStatus::ProtocolError;
        res.error_reason = "invalid_control_frame";
        return res;
    }

    if (payload_len == 126u) {
        if (buffer.size() < pos + 2u) {
            res.status = WsFrameStatus::Incomplete;
            return res;
        }
        payload_len = (static_cast<uint64_t>(static_cast<uint8_t>(buffer[pos])) << 8u) |
                      static_cast<uint64_t>(static_cast<uint8_t>(buffer[pos + 1u]));
        pos += 2u;
    } else if (payload_len == 127u) {
        if (buffer.size() < pos + 8u) {
            res.status = WsFrameStatus::Incomplete;
            return res;
        }
        payload_len = 0;
        for (size_t i = 0; i < 8u; ++i) {
            payload_len = (payload_len << 8u) |
                          static_cast<uint64_t>(static_cast<uint8_t>(buffer[pos + i]));
        }
        if ((payload_len >> 63u) != 0u || payload_len > (16ULL * 1024ULL * 1024ULL)) {
            res.status = WsFrameStatus::ProtocolError;
            res.error_reason = "frame_payload_too_large";
            return res;
        }
        pos += 8u;
    }

    uint8_t mask[4]{};
    if (masked) {
        if (buffer.size() < pos + 4u) {
            res.status = WsFrameStatus::Incomplete;
            return res;
        }
        for (size_t i = 0; i < 4u; ++i) {
            mask[i] = static_cast<uint8_t>(buffer[pos + i]);
        }
        pos += 4u;
    }

    if (buffer.size() < pos + payload_len) {
        res.status = WsFrameStatus::Incomplete;
        return res;
    }

    res.payload.resize(static_cast<size_t>(payload_len));
    for (size_t i = 0; i < static_cast<size_t>(payload_len); ++i) {
        const uint8_t byte = static_cast<uint8_t>(buffer[pos + i]);
        res.payload[i] = static_cast<char>(masked ? (byte ^ mask[i & 3u]) : byte);
    }
    res.consumed_bytes = pos + static_cast<size_t>(payload_len);
    res.status = WsFrameStatus::Ok;
    return res;
}

std::string encode_websocket_frame(uint8_t opcode,
                                   std::string_view payload,
                                   bool mask_frame,
                                   uint32_t mask_key) {
    std::string out;
    out.reserve(payload.size() + 14u);
    out.push_back(static_cast<char>(0x80u | (opcode & 0x0Fu)));

    const uint8_t mask_bit = mask_frame ? 0x80u : 0x00u;
    if (payload.size() <= 125u) {
        out.push_back(static_cast<char>(mask_bit | static_cast<uint8_t>(payload.size())));
    } else if (payload.size() <= 0xFFFFu) {
        out.push_back(static_cast<char>(mask_bit | 126u));
        out.push_back(static_cast<char>((payload.size() >> 8u) & 0xFFu));
        out.push_back(static_cast<char>(payload.size() & 0xFFu));
    } else {
        out.push_back(static_cast<char>(mask_bit | 127u));
        const uint64_t len64 = static_cast<uint64_t>(payload.size());
        for (int i = 7; i >= 0; --i) {
            out.push_back(static_cast<char>((len64 >> (i * 8)) & 0xFFu));
        }
    }

    if (mask_frame) {
        const uint8_t mask[4] = {
            static_cast<uint8_t>((mask_key >> 24u) & 0xFFu),
            static_cast<uint8_t>((mask_key >> 16u) & 0xFFu),
            static_cast<uint8_t>((mask_key >> 8u) & 0xFFu),
            static_cast<uint8_t>(mask_key & 0xFFu),
        };
        out.append(reinterpret_cast<const char*>(mask), 4u);
        for (size_t i = 0; i < payload.size(); ++i) {
            out.push_back(static_cast<char>(static_cast<uint8_t>(payload[i]) ^ mask[i & 3u]));
        }
    } else {
        out.append(payload);
    }
    return out;
}

// --- CdpRouter ---

CdpRouter::CdpRouter(DevSession& session) : session_(session) {}

std::string CdpRouter::http_json_version() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto* proc = session_.active_process();
    if (!proc) {
        return "{\"error\":\"STALE_TARGET_OR_SESSION\"}";
    }
    const std::string ws = "ws://" + proc->config().endpoint_host + ":" +
                           std::to_string(proc->config().endpoint_port) + "/devtools/browser/" +
                           proc->config().application_run_id;
    std::string out = "{\"Browser\":" + json_quote(proc->capabilities().product) +
                      ",\"Protocol-Version\":" + json_quote(proc->capabilities().protocol_version) +
                      ",\"User-Agent\":" + json_quote(proc->capabilities().product) +
                      ",\"webSocketDebuggerUrl\":" + json_quote(ws) + "}";
    return out;
}

std::string CdpRouter::http_json_list() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto* proc = session_.active_process();
    if (!proc) {
        return "[]";
    }
    const auto wins = proc->live_windows();
    std::string out = "[";
    for (size_t i = 0; i < wins.size(); ++i) {
        if (i > 0) out += ",";
        const std::string ws = "ws://" + proc->config().endpoint_host + ":" +
                               std::to_string(proc->config().endpoint_port) + "/devtools/page/" +
                               wins[i].target_id;
        out += "{\"id\":" + json_quote(wins[i].target_id) +
               ",\"title\":" + json_quote(wins[i].window_title) +
               ",\"type\":" + json_quote(to_string(wins[i].kind)) +
               ",\"description\":" + json_quote(proc->config().worktree_id) +
               ",\"url\":" + json_quote("kova://window/" + wins[i].target_id) +
               ",\"webSocketDebuggerUrl\":" + json_quote(ws) + "}";
    }
    out += "]";
    return out;
}

std::string CdpRouter::http_json_protocol() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto* proc = session_.active_process();
    if (!proc) {
        return "{\"error\":\"STALE_TARGET_OR_SESSION\"}";
    }
    return proc->capabilities().to_cdp_capabilities_json();
}

uint64_t CdpRouter::connect_browser_client(std::string_view requested_run_id,
                                           std::string* error_out) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        if (error_out) *error_out = "STALE_TARGET_OR_SESSION: no active process";
        return 0;
    }
    if (!requested_run_id.empty() &&
        requested_run_id != proc->config().application_run_id) {
        if (error_out) *error_out = "STALE_TARGET_OR_SESSION: run_id mismatch";
        return 0;
    }
    const uint64_t cid = next_client_id_++;
    clients_.emplace(cid, ClientRecord{.client_id = cid});
    return cid;
}

uint64_t CdpRouter::connect_page_client(std::string_view target_id,
                                        std::string_view role,
                                        std::string* out_session_id,
                                        std::string* error_out) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        if (error_out) *error_out = "STALE_TARGET_OR_SESSION: no active process";
        return 0;
    }
    if (retired_targets_.contains(std::string(target_id))) {
        if (error_out) *error_out = "STALE_TARGET_OR_SESSION: target retired";
        return 0;
    }
    const std::string normalized_role = (role == "controller") ? "controller" : "observer";
    if (normalized_role == "controller" &&
        target_controllers_.contains(std::string(target_id))) {
        if (error_out) *error_out = "CONTROLLER_ALREADY_ATTACHED";
        return 0;
    }
    auto handle = proc->attach_cdp_session(target_id, normalized_role);
    if (!handle.has_value()) {
        if (error_out) *error_out = "STALE_TARGET_OR_SESSION: target not open";
        return 0;
    }

    const uint64_t cid = next_client_id_++;
    ClientRecord crec;
    crec.client_id = cid;
    crec.default_session_id = handle->cdp_session_id;
    crec.owned_sessions.insert(handle->cdp_session_id);
    clients_.emplace(cid, std::move(crec));

    SessionRecord srec{
        .cdp_session_id = handle->cdp_session_id,
        .owner_client_id = cid,
        .application_run_id = proc->config().application_run_id,
        .target_id = std::string(target_id),
        .role = normalized_role,
        .process_generation = proc->process_generation(),
        .flatten = true,
    };
    sessions_.emplace(handle->cdp_session_id, std::move(srec));
    if (normalized_role == "controller") {
        target_controllers_[std::string(target_id)] = handle->cdp_session_id;
    }
    if (out_session_id) *out_session_id = handle->cdp_session_id;
    return cid;
}

std::vector<CdpOutboundEvent> CdpRouter::disconnect_client(uint64_t client_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CdpOutboundEvent> events;
    auto cit = clients_.find(client_id);
    if (cit == clients_.end()) {
        return events;
    }
    auto* proc = session_.active_process();
    for (const auto& sid : cit->second.owned_sessions) {
        auto sit = sessions_.find(sid);
        if (sit != sessions_.end()) {
            const std::string tid = sit->second.target_id;
            auto ctrl_it = target_controllers_.find(tid);
            if (ctrl_it != target_controllers_.end() && ctrl_it->second == sid) {
                target_controllers_.erase(ctrl_it);
            }
            if (proc) {
                proc->detach_cdp_session(sid);
            }
            retired_sessions_.insert(sid);
            sessions_.erase(sit);
            notify_session_detached_locked(sid, tid);

            // Notify discovering clients that target attachment state changed.
            if (proc) {
                for (const auto& w : proc->live_windows()) {
                    if (w.target_id == tid) {
                        const std::string info = format_target_info_json(*proc, w);
                        const std::string ev = format_rpc_event(
                            "Target.targetInfoChanged", "{\"targetInfo\":" + info + "}");
                        for (const auto& [other_id, other_client] : clients_) {
                            if (other_id != client_id && other_client.discover_targets) {
                                events.push_back(CdpOutboundEvent{other_id, ev});
                            }
                        }
                        break;
                    }
                }
            }
        }
    }
    clients_.erase(cit);
    return events;
}

std::string CdpRouter::format_target_info_json(const DevHostProcess& proc,
                                               const WindowTarget& win) const {
    bool is_attached = false;
    for (const auto& [_, srec] : sessions_) {
        if (srec.target_id == win.target_id) {
            is_attached = true;
            break;
        }
    }
    std::string out = "{\"targetId\":" + json_quote(win.target_id) +
                      ",\"type\":" + json_quote(to_string(win.kind)) +
                      ",\"title\":" + json_quote(win.window_title) +
                      ",\"url\":" + json_quote("kova://window/" + win.target_id) +
                      ",\"attached\":" + std::string(is_attached ? "true" : "false") +
                      ",\"canAccessOpener\":false" +
                      ",\"browserContextId\":" + json_quote(proc.config().worktree_id) + "}";
    return out;
}

void CdpRouter::detach_sessions_for_target_locked(std::string_view target_id,
                                                  std::string_view reason,
                                                  std::vector<CdpOutboundEvent>& out_events) {
    target_controllers_.erase(std::string(target_id));
    std::vector<std::string> to_remove;
    for (const auto& [sid, srec] : sessions_) {
        if (srec.target_id == target_id) {
            to_remove.push_back(sid);
        }
    }
    std::sort(to_remove.begin(), to_remove.end());
    for (const auto& sid : to_remove) {
        const auto& srec = sessions_.at(sid);
        const std::string params = "{\"sessionId\":" + json_quote(sid) +
                                   ",\"targetId\":" + json_quote(srec.target_id) +
                                   ",\"reason\":" + json_quote(reason) + "}";
        if (clients_.contains(srec.owner_client_id)) {
            clients_[srec.owner_client_id].owned_sessions.erase(sid);
            out_events.push_back(CdpOutboundEvent{
                .client_id = srec.owner_client_id,
                .json_payload = format_rpc_event("Target.detachedFromTarget", params),
            });
        }
        const std::string stid = srec.target_id;
        retired_sessions_.insert(sid);
        sessions_.erase(sid);
        notify_session_detached_locked(sid, stid);
    }
}

void CdpRouter::notify_session_detached_locked(std::string_view cdp_session_id,
                                               std::string_view target_id) {
    for (const auto& fn : detach_listeners_) {
        if (fn) fn(cdp_session_id, target_id);
    }
}

std::optional<WindowTarget> CdpRouter::open_window(std::string title,
                                                   WindowKind kind,
                                                   std::vector<CdpOutboundEvent>* out_events) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto* proc = session_.active_process();
    if (!proc) return std::nullopt;
    auto created = proc->open_window(std::move(title), kind);
    if (!created.has_value()) return std::nullopt;

    if (out_events) {
        const std::string info = format_target_info_json(*proc, *created);
        const std::string payload =
            format_rpc_event("Target.targetCreated", "{\"targetInfo\":" + info + "}");
        for (const auto& [cid, crec] : clients_) {
            if (crec.discover_targets) {
                out_events->push_back(CdpOutboundEvent{cid, payload});
            }
        }
    }
    return created;
}

bool CdpRouter::close_window(std::string_view target_id,
                             std::vector<CdpOutboundEvent>* out_events) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto* proc = session_.active_process();
    if (!proc) return false;

    std::vector<CdpOutboundEvent> local_events;
    auto& events = out_events ? *out_events : local_events;

    const bool exists = std::any_of(
        proc->live_windows().begin(), proc->live_windows().end(),
        [&](const WindowTarget& w) { return w.target_id == target_id && w.open; });
    if (!exists) {
        return false;
    }

    detach_sessions_for_target_locked(target_id, "target_closed", events);
    const bool closed = proc->close_window(target_id);
    if (closed) {
        retired_targets_.insert(std::string(target_id));
        const std::string payload = format_rpc_event(
            "Target.targetDestroyed", "{\"targetId\":" + json_quote(target_id) + "}");
        for (const auto& [cid, crec] : clients_) {
            if (crec.discover_targets) {
                events.push_back(CdpOutboundEvent{cid, payload});
            }
        }
    }
    return closed;
}

bool CdpRouter::restart_process(DevHostLaunchConfig new_config,
                                std::vector<CdpOutboundEvent>* out_events,
                                std::string* error_out) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CdpOutboundEvent> local_events;
    auto& events = out_events ? *out_events : local_events;

    if (auto* old_proc = session_.active_process()) {
        for (const auto& w : old_proc->live_windows()) {
            detach_sessions_for_target_locked(w.target_id, "process_restarted", events);
            retired_targets_.insert(w.target_id);
            const std::string payload = format_rpc_event(
                "Target.targetDestroyed", "{\"targetId\":" + json_quote(w.target_id) + "}");
            for (const auto& [cid, crec] : clients_) {
                if (crec.discover_targets) {
                    events.push_back(CdpOutboundEvent{cid, payload});
                }
            }
        }
    }
    target_controllers_.clear();
    for (const auto& [sid, _] : sessions_) {
        retired_sessions_.insert(sid);
    }
    sessions_.clear();
    for (auto& [_, crec] : clients_) {
        crec.owned_sessions.clear();
        crec.default_session_id.clear();
    }

    const bool ok = session_.restart(std::move(new_config), error_out);
    if (ok) {
        if (auto* new_proc = session_.active_process()) {
            for (const auto& w : new_proc->live_windows()) {
                const std::string info = format_target_info_json(*new_proc, w);
                const std::string payload =
                    format_rpc_event("Target.targetCreated", "{\"targetInfo\":" + info + "}");
                for (const auto& [cid, crec] : clients_) {
                    if (crec.discover_targets) {
                        events.push_back(CdpOutboundEvent{cid, payload});
                    }
                }
            }
        }
    }
    return ok;
}

std::vector<CdpOutboundEvent> CdpRouter::shutdown_session() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<CdpOutboundEvent> events;
    if (auto* proc = session_.active_process()) {
        for (const auto& w : proc->live_windows()) {
            detach_sessions_for_target_locked(w.target_id, "host_shutdown", events);
            retired_targets_.insert(w.target_id);
            const std::string payload = format_rpc_event(
                "Target.targetDestroyed", "{\"targetId\":" + json_quote(w.target_id) + "}");
            for (const auto& [cid, crec] : clients_) {
                if (crec.discover_targets) {
                    events.push_back(CdpOutboundEvent{cid, payload});
                }
            }
        }
    }
    target_controllers_.clear();
    sessions_.clear();
    session_.shutdown();
    return events;
}

void CdpRouter::register_domain_handler(std::string domain_prefix, DomainHandler handler) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    domain_handlers_[std::move(domain_prefix)].push_back(std::move(handler));
}

void CdpRouter::register_session_detach_listener(SessionDetachListener listener) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (listener) detach_listeners_.push_back(std::move(listener));
}

size_t CdpRouter::connected_client_count() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return clients_.size();
}

size_t CdpRouter::attached_session_count() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return sessions_.size();
}

std::string CdpRouter::controller_session_for_target(std::string_view target_id) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = target_controllers_.find(std::string(target_id));
    return (it != target_controllers_.end()) ? it->second : std::string{};
}

CdpWireBatch CdpRouter::handle_message(uint64_t client_id, std::string_view raw_json) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    CdpWireBatch batch;

    auto cit = clients_.find(client_id);
    if (cit == clients_.end()) {
        batch.reply = format_rpc_error("null", "", kCdpErrStaleTargetOrSession,
                                       "STALE_TARGET_OR_SESSION: disconnected client");
        return batch;
    }

    kova::common::Json doc;
    try {
        doc = kova::common::JsonReader(raw_json).read();
    } catch (const std::exception& ex) {
        batch.reply = format_rpc_error("null", "", kCdpErrParseError,
                                       std::string("PARSE_ERROR: ") + ex.what());
        return batch;
    }
    if (!doc.is_object()) {
        batch.reply = format_rpc_error("null", "", kCdpErrInvalidRequest,
                                       "INVALID_REQUEST: root must be a JSON object");
        return batch;
    }

    const auto id_node = doc.at("id");
    if (!id_node.is_number() || !id_node.number<int64_t>().has_value()) {
        batch.reply = format_rpc_error("null", "", kCdpErrInvalidRequest,
                                       "INVALID_REQUEST: integer 'id' is required");
        return batch;
    }
    const std::string id_raw(id_node.number_text());
    const std::string method = doc.at("method").text();
    if (method.empty()) {
        batch.reply = format_rpc_error(id_raw, "", kCdpErrInvalidRequest,
                                       "INVALID_REQUEST: string 'method' is required");
        return batch;
    }
    const auto params = doc.at("params");
    std::string session_id = doc.at("sessionId").text();
    if (session_id.empty() && !cit->second.default_session_id.empty() &&
        !method.starts_with("Target.") && !method.starts_with("Browser.")) {
        session_id = cit->second.default_session_id;
    }

    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        batch.reply = format_rpc_error(id_raw, session_id, kCdpErrStaleTargetOrSession,
                                       "STALE_TARGET_OR_SESSION: dev host process is not active");
        return batch;
    }

    // If top-level sessionId is supplied, strictly validate it belongs to the active generation.
    const SessionRecord* active_session = nullptr;
    if (!session_id.empty()) {
        auto sit = sessions_.find(session_id);
        if (sit == sessions_.end() ||
            sit->second.application_run_id != proc->config().application_run_id ||
            sit->second.process_generation != proc->process_generation() ||
            sit->second.owner_client_id != client_id) {
            batch.reply = format_rpc_error(
                id_raw, session_id, kCdpErrStaleTargetOrSession,
                "STALE_TARGET_OR_SESSION: sessionId is detached, retired, or unowned");
            return batch;
        }
        active_session = &sit->second;
    }

    // --- Browser.getVersion ---
    if (method == "Browser.getVersion") {
        std::string res = "{\"protocolVersion\":" + json_quote(proc->capabilities().protocol_version) +
                          ",\"product\":" + json_quote(proc->capabilities().product) +
                          ",\"revision\":" + json_quote(proc->config().source_revision) +
                          ",\"userAgent\":" + json_quote(proc->capabilities().product) +
                          ",\"jsVersion\":\"\"}";
        batch.reply = format_rpc_result(id_raw, session_id, res);
        return batch;
    }

    // --- Target.getTargets ---
    if (method == "Target.getTargets") {
        std::string res = "{\"targetInfos\":[";
        const auto wins = proc->live_windows();
        for (size_t i = 0; i < wins.size(); ++i) {
            if (i > 0) res += ",";
            res += format_target_info_json(*proc, wins[i]);
        }
        res += "]}";
        batch.reply = format_rpc_result(id_raw, session_id, res);
        return batch;
    }

    // --- Target.setDiscoverTargets ---
    if (method == "Target.setDiscoverTargets") {
        if (!params.is_object() || !params.at("discover").is_bool()) {
            batch.reply = format_rpc_error(id_raw, session_id, kCdpErrInvalidRequest,
                                           "INVALID_REQUEST: boolean params.discover required");
            return batch;
        }
        const bool discover = params.at("discover").flag();
        const bool was_discovering = cit->second.discover_targets;
        cit->second.discover_targets = discover;
        if (discover && !was_discovering) {
            for (const auto& w : proc->live_windows()) {
                const std::string info = format_target_info_json(*proc, w);
                batch.events.push_back(CdpOutboundEvent{
                    .client_id = client_id,
                    .json_payload = format_rpc_event("Target.targetCreated",
                                                     "{\"targetInfo\":" + info + "}"),
                });
            }
        }
        batch.reply = format_rpc_result(id_raw, session_id, "{}");
        return batch;
    }

    // --- Target.attachToTarget ---
    if (method == "Target.attachToTarget") {
        const std::string target_id = params.at("targetId").text();
        if (target_id.empty()) {
            batch.reply = format_rpc_error(id_raw, session_id, kCdpErrInvalidRequest,
                                           "INVALID_REQUEST: string params.targetId required");
            return batch;
        }
        if (retired_targets_.contains(target_id)) {
            batch.reply = format_rpc_error(id_raw, session_id, kCdpErrStaleTargetOrSession,
                                           "STALE_TARGET_OR_SESSION: targetId belongs to closed or restarted window");
            return batch;
        }
        const auto wins = proc->live_windows();
        auto wit = std::find_if(wins.begin(), wins.end(), [&](const WindowTarget& w) {
            return w.target_id == target_id && w.open;
        });
        if (wit == wins.end()) {
            batch.reply = format_rpc_error(id_raw, session_id, kCdpErrStaleTargetOrSession,
                                           "STALE_TARGET_OR_SESSION: unknown or closed targetId");
            return batch;
        }

        // Role negotiation: explicit params.role ("controller" | "observer");
        // if omitted, grants "controller" if target has no controller yet, else "observer".
        std::string requested_role = params.at("role").text();
        const bool explicit_controller = (requested_role == "controller");
        if (requested_role.empty()) {
            requested_role = target_controllers_.contains(target_id) ? "observer" : "controller";
        } else if (requested_role != "controller" && requested_role != "observer") {
            batch.reply = format_rpc_error(id_raw, session_id, kCdpErrInvalidRequest,
                                           "INVALID_REQUEST: role must be 'controller' or 'observer'");
            return batch;
        }

        if (explicit_controller && target_controllers_.contains(target_id)) {
            batch.reply = format_rpc_error(
                id_raw, session_id, kCdpErrCapabilityUnsupported,
                "CONTROLLER_ALREADY_ATTACHED: another session owns controller for target");
            return batch;
        }

        auto handle = proc->attach_cdp_session(target_id, requested_role);
        if (!handle.has_value()) {
            batch.reply = format_rpc_error(id_raw, session_id, kCdpErrStaleTargetOrSession,
                                           "STALE_TARGET_OR_SESSION: failed to attach session");
            return batch;
        }

        const bool flatten = !params.at("flatten").is_bool() || params.at("flatten").flag();
        SessionRecord srec{
            .cdp_session_id = handle->cdp_session_id,
            .owner_client_id = client_id,
            .application_run_id = proc->config().application_run_id,
            .target_id = target_id,
            .role = requested_role,
            .process_generation = proc->process_generation(),
            .flatten = flatten,
        };
        sessions_.emplace(handle->cdp_session_id, srec);
        cit->second.owned_sessions.insert(handle->cdp_session_id);
        if (requested_role == "controller") {
            target_controllers_[target_id] = handle->cdp_session_id;
        }

        const std::string info = format_target_info_json(*proc, *wit);
        const std::string ev_params = "{\"sessionId\":" + json_quote(handle->cdp_session_id) +
                                      ",\"targetInfo\":" + info +
                                      ",\"waitingForDebugger\":false}";
        batch.events.push_back(CdpOutboundEvent{
            .client_id = client_id,
            .json_payload = format_rpc_event("Target.attachedToTarget", ev_params),
        });
        batch.reply = format_rpc_result(
            id_raw, session_id, "{\"sessionId\":" + json_quote(handle->cdp_session_id) + "}");
        return batch;
    }

    // --- Target.detachFromTarget ---
    if (method == "Target.detachFromTarget") {
        const std::string target_sid = params.at("sessionId").text();
        if (target_sid.empty()) {
            batch.reply = format_rpc_error(id_raw, session_id, kCdpErrInvalidRequest,
                                           "INVALID_REQUEST: string params.sessionId required");
            return batch;
        }
        auto sit = sessions_.find(target_sid);
        if (sit == sessions_.end() || sit->second.owner_client_id != client_id) {
            batch.reply = format_rpc_error(
                id_raw, session_id, kCdpErrStaleTargetOrSession,
                "STALE_TARGET_OR_SESSION: sessionId already detached or unknown");
            return batch;
        }
        const std::string tid = sit->second.target_id;
        auto ctrl_it = target_controllers_.find(tid);
        if (ctrl_it != target_controllers_.end() && ctrl_it->second == target_sid) {
            target_controllers_.erase(ctrl_it);
        }
        proc->detach_cdp_session(target_sid);
        cit->second.owned_sessions.erase(target_sid);
        retired_sessions_.insert(target_sid);
        sessions_.erase(sit);
        notify_session_detached_locked(target_sid, tid);

        const std::string ev_params = "{\"sessionId\":" + json_quote(target_sid) +
                                      ",\"targetId\":" + json_quote(tid) + "}";
        batch.events.push_back(CdpOutboundEvent{
            .client_id = client_id,
            .json_payload = format_rpc_event("Target.detachedFromTarget", ev_params),
        });
        batch.reply = format_rpc_result(id_raw, session_id, "{}");
        return batch;
    }

    // --- Target.createTarget ---
    if (method == "Target.createTarget") {
        const std::string title = params.at("title").text("Kova Window");
        const WindowKind kind = parse_window_kind(params.at("type").text("native_window"));
        auto created = proc->open_window(title, kind);
        if (!created.has_value()) {
            batch.reply = format_rpc_error(id_raw, session_id, kCdpErrCapabilityUnsupported,
                                           "CAPABILITY_UNSUPPORTED: failed to create native target");
            return batch;
        }
        const std::string info = format_target_info_json(*proc, *created);
        const std::string ev =
            format_rpc_event("Target.targetCreated", "{\"targetInfo\":" + info + "}");
        for (const auto& [cid, crec] : clients_) {
            if (crec.discover_targets) {
                batch.events.push_back(CdpOutboundEvent{cid, ev});
            }
        }
        batch.reply = format_rpc_result(
            id_raw, session_id, "{\"targetId\":" + json_quote(created->target_id) + "}");
        return batch;
    }

    // --- Target.closeTarget ---
    if (method == "Target.closeTarget") {
        const std::string target_id = params.at("targetId").text();
        if (target_id.empty()) {
            batch.reply = format_rpc_error(id_raw, session_id, kCdpErrInvalidRequest,
                                           "INVALID_REQUEST: string params.targetId required");
            return batch;
        }
        const auto wins = proc->live_windows();
        const bool exists = std::any_of(wins.begin(), wins.end(), [&](const WindowTarget& w) {
            return w.target_id == target_id && w.open;
        });
        if (!exists) {
            batch.reply = format_rpc_error(
                id_raw, session_id, kCdpErrStaleTargetOrSession,
                "STALE_TARGET_OR_SESSION: targetId already closed or unknown");
            return batch;
        }

        detach_sessions_for_target_locked(target_id, "target_closed", batch.events);
        proc->close_window(target_id);
        retired_targets_.insert(target_id);

        const std::string ev = format_rpc_event(
            "Target.targetDestroyed", "{\"targetId\":" + json_quote(target_id) + "}");
        for (const auto& [cid, crec] : clients_) {
            if (crec.discover_targets) {
                batch.events.push_back(CdpOutboundEvent{cid, ev});
            }
        }
        batch.reply = format_rpc_result(id_raw, session_id, "{\"success\":true}");
        return batch;
    }

    // --- KovaDev.dispatch (serialized controller actions vs read-only observer queries) ---
    if (method == "KovaDev.dispatch") {
        if (!active_session) {
            batch.reply = format_rpc_error(
                id_raw, session_id, kCdpErrStaleTargetOrSession,
                "STALE_TARGET_OR_SESSION: attached sessionId required for KovaDev.dispatch");
            return batch;
        }
        const std::string action = params.at("action").text();
        const std::string payload = params.at("payload").text();
        if (action.empty()) {
            batch.reply = format_rpc_error(id_raw, session_id, kCdpErrInvalidRequest,
                                           "INVALID_REQUEST: params.action required");
            return batch;
        }
        const bool is_read_only = (action == "accessibility.tree");
        if (!is_read_only && active_session->role != "controller") {
            batch.reply = format_rpc_error(
                id_raw, session_id, kCdpErrCapabilityUnsupported,
                "OBSERVER_READ_ONLY: observer session cannot execute mutating control action");
            return batch;
        }

        const uint64_t seq = ++action_sequence_;
        HostMessageEnvelope env{
            .application_run_id = active_session->application_run_id,
            .target_id = active_session->target_id,
            .cdp_session_id = active_session->cdp_session_id,
            .process_generation = active_session->process_generation,
            .method = action,
            .payload = payload,
        };
        const auto res = session_.dispatch(env);
        if (!res.ok) {
            batch.reply = format_rpc_error(
                id_raw, session_id, res.cdp_error_code,
                res.error_code + ": " + res.message);
            return batch;
        }
        std::string out = "{\"actionSequence\":" + std::to_string(seq) +
                          ",\"stateRevision\":" + std::to_string(res.state_revision) +
                          ",\"frameId\":" + std::to_string(res.frame_id) +
                          ",\"detail\":" + json_quote(res.message) + "}";
        batch.reply = format_rpc_result(id_raw, session_id, out);
        return batch;
    }

    // --- Registered downstream domain handlers (e.g. DOM, Accessibility, Page, Input) ---
    const size_t dot = method.find('.');
    if (dot != std::string::npos) {
        const std::string domain = method.substr(0, dot);
        auto hit = domain_handlers_.find(domain);
        if (hit != domain_handlers_.end() && !hit->second.empty()) {
            if (!active_session) {
                batch.reply = format_rpc_error(
                    id_raw, session_id, kCdpErrStaleTargetOrSession,
                    "STALE_TARGET_OR_SESSION: attached sessionId required for " + method);
                return batch;
            }
            CdpDomainDispatchContext ctx{
                .client_id = client_id,
                .application_run_id = active_session->application_run_id,
                .process_generation = active_session->process_generation,
                .target_id = active_session->target_id,
                .cdp_session_id = active_session->cdp_session_id,
                .session_role = active_session->role,
                .method = method,
                .params = params,
            };
            for (auto it = hit->second.rbegin(); it != hit->second.rend(); ++it) {
                if (!(*it)) continue;
                auto dres = (*it)(session_, ctx);
                if (dres.handled) {
                    for (auto& ev : dres.events) {
                        batch.events.push_back(std::move(ev));
                    }
                    if (dres.ok) {
                        batch.reply = format_rpc_result(id_raw, session_id, dres.result_json);
                    } else {
                        batch.reply = format_rpc_error(id_raw, session_id, dres.error_code,
                                                       dres.error_message);
                    }
                    return batch;
                }
            }
        }
    }

    // --- All unsupported / browser-only commands (Runtime.evaluate, Network.*, CSS.*, etc.) ---
    batch.reply = format_rpc_error(
        id_raw, session_id, kCdpErrMethodNotSupported,
        "METHOD_NOT_SUPPORTED: " + method + " is not supported by KovaUI native host");
    return batch;
}

} // namespace kova::dev
